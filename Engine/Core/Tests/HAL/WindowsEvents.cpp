// This Core test fixture is the native message producer. No real desktop
// input, mouse capture, clipboard, foreground changes or visible windows.
#include <Core/HAL/Window.h>
#include <Core/HAL/Input.h>

#ifndef NOMINMAX
#  define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#  define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <imm.h>
#include <shellapi.h>
#include <shlobj.h>

#include <cmath>
#include <cstdio>
#include <cstring>
#include <future>
#include <thread>

namespace
{
using namespace Maho::HAL;
using namespace std::chrono_literals;

#define EXPECT(expr) do { if (!(expr)) { \
    std::fprintf(stderr, "Win32 events line %d: %s (%s)\n", __LINE__, #expr, ec.message().c_str()); \
    return false; } } while (false)

bool DeliverDrop(HWND hwnd) noexcept
{
    // A Unicode DROPFILES block ends with a second NUL. The receiving
    // window must finish the HDROP before the caller polls the copied paths.
    constexpr wchar_t paths[] = L"fixtures\\地图.txt\0fixtures\\two files.txt\0";
    const auto block = ::GlobalAlloc(GMEM_MOVEABLE | GMEM_ZEROINIT, sizeof(DROPFILES) + sizeof(paths));
    if (!block)
        return false;
    auto* data = static_cast<DROPFILES*>(::GlobalLock(block));
    if (!data)
    {
        ::GlobalFree(block);
        return false;
    }
    data->pFiles = sizeof(DROPFILES);
    data->fWide = TRUE;
    std::memcpy(data + 1, paths, sizeof(paths));
    ::GlobalUnlock(block);
    ::SendMessageW(hwnd, WM_DROPFILES, reinterpret_cast<WPARAM>(block), 0);
    return true;
}

// Hold the owner inside native dispatch, as a modal size loop would. The
// process-local timer never touches a window handle or any plugin code.
struct FDispatchProbe
{
    std::promise<void> Entered;
    std::promise<void> Read;
    std::future<void> Completed = Read.get_future();
    bool Invoked = false;
    bool ReadDuringDispatch = false;
};
thread_local FDispatchProbe* ActiveProbe = nullptr;

void CALLBACK DuringDispatch(HWND, UINT, UINT_PTR, DWORD) noexcept
{
    auto* probe = ActiveProbe;
    if (!probe || probe->Invoked)
        return;
    probe->Invoked = true;
    try
    {
        probe->Entered.set_value();
        probe->ReadDuringDispatch = probe->Completed.wait_for(2s) == std::future_status::ready;
    }
    catch (...) {}
}

bool CheckIndependentReader(FWindowSystem& system, FWindowId first, std::error_code& ec)
{
    FDispatchProbe probe;
    auto reader = std::async(std::launch::async, [&, enter = probe.Entered.get_future()] {
        if (enter.wait_for(3s) != std::future_status::ready)
            return false;
        FWindowEvent event;
        const bool ok = system.Poll(event) && event.Window == first &&
            event.Type == EWindowEvent::Resized && event.Metrics.Width == 510 && event.Metrics.Height == 360;
        probe.Read.set_value();
        return ok;
    });
    const auto timer = ::SetTimer(nullptr, 0, USER_TIMER_MINIMUM, DuringDispatch);
    EXPECT(timer);
    ActiveProbe = &probe;
    const auto deadline = std::chrono::steady_clock::now() + 2s;
    while (!probe.Invoked && std::chrono::steady_clock::now() < deadline)
    {
        if (!system.Pump(0ms, ec))
            break;
        if (!probe.Invoked)
            std::this_thread::sleep_for(1ms);
    }
    ActiveProbe = nullptr;
    EXPECT(::KillTimer(nullptr, timer));
    EXPECT(reader.get() && !ec && probe.ReadDuringDispatch);
    return true;
}

bool CheckDevices(DWORD apartment)
{
    std::error_code ec;
    const HRESULT hr = ::CoInitializeEx(nullptr, apartment);
    EXPECT(SUCCEEDED(hr));
    struct FRelease
    {
        ~FRelease() { ::CoUninitialize(); }
    } release;

    // The host may already use COM. A sensor probe must balance its own
    // WinRT initialization even on PCs where neither sensor is present.
    FInputDevices devices;
    EXPECT(devices.Open(ec));
    EXPECT(!devices.Vibrate(0, 0, 0, 0ms, ec) && ec == std::errc::not_supported);
    if (devices.SetMotionEnabled(true, ec))
    {
        FMotionSample sample;
        if (devices.ReadMotion(sample, ec))
            EXPECT(sample.TimestampNs && (sample.HasAcceleration || sample.HasAngularVelocity));
        else
            EXPECT(ec == std::errc::resource_unavailable_try_again || ec == std::errc::permission_denied);
        EXPECT(devices.SetMotionEnabled(false, ec));
    }
    else
        EXPECT(ec == std::errc::not_supported || ec == std::errc::permission_denied);
    devices.Close();
    APTTYPE type;
    APTTYPEQUALIFIER qualifier;
    EXPECT(SUCCEEDED(::CoGetApartmentType(&type, &qualifier)));
    EXPECT(apartment == COINIT_MULTITHREADED ? type == APTTYPE_MTA :
                                             type == APTTYPE_STA || type == APTTYPE_MAINSTA);
    return true;
}

bool CheckSurfaceLoss()
{
    FWindowSystem system;
    FWindowSurface surface, next;
    FNativeWindow target{};
    std::error_code ec;
    EXPECT(system.Open(ec));
    const auto id = system.Create({"Presentation", 180, 120, true, false}, ec);
    EXPECT(id && system.AcquireSurface(id, surface, ec));
    EXPECT(!surface.TryGetNative(target));
    EXPECT(system.SetVisible(id, true, ec) && surface.TryGetNative(target));
    EXPECT(target.Generation == id && target.Window && target.Instance);
    const auto hwnd = static_cast<HWND>(target.Window);
    ::ShowWindow(hwnd, SW_SHOWMINNOACTIVE);
    EXPECT(surface.GetState().Minimized && !surface.GetState().CanPresent());
    EXPECT(!surface.TryGetNative(target) && !target.Window);
    ::ShowWindow(hwnd, SW_SHOWNOACTIVATE);
    EXPECT(surface.TryGetNative(target) && !surface.GetState().Minimized);
    // Simulate OS teardown outside the normal HAL Destroy/retry protocol.
    // The lease must be invalidated even before polling Destroyed.
    EXPECT(::DestroyWindow(hwnd));
    EXPECT(surface.GetState().Lost && surface.GetState().Revoking);
    EXPECT(!surface.TryGetNative(target) && !target.Instance && !target.Window);
    EXPECT(!system.AcquireSurface(id, next, ec) && !next);
    EXPECT(!system.RequestSurfaceStop());
    surface.Reset();
    EXPECT(system.RequestSurfaceStop());
    system.Close();
    return true;
}

bool CheckDesktop()
{
    std::error_code ec;
    FWindowSystem system;
    EXPECT(system.Open(ec));
    std::vector<FDisplayInfo> displays;
    EXPECT(system.GetDisplays(displays, ec) && !displays.empty());
    const FDisplayInfo* primary = nullptr;
    for (const auto& display : displays)
    {
        EXPECT(!display.Name.empty() && display.Scale > 0);
        EXPECT(display.Bounds.Width > 0 && display.Bounds.Height > 0);
        if (display.Primary)
            primary = &display;
    }
    EXPECT(primary);
    const auto id = system.Create({"Hidden", 340, 220, true, false}, ec);
    EXPECT(id && system.SetVisible(id, false, ec));
    EXPECT(system.SetPosition(id, primary->WorkArea.X + 5, primary->WorkArea.Y + 5, ec));
    const auto inspect = [&](bool fullscreen, RECT& rect) {
        bool correct = false;
        return system.WithWindow(id, [&](const FNativeWindow& native) noexcept {
            const auto hwnd = static_cast<HWND>(native.Window);
            const auto style = ::GetWindowLongPtrW(hwnd, GWL_STYLE);
            correct = !::IsWindowVisible(hwnd) && ::GetWindowRect(hwnd, &rect) &&
                (fullscreen ? (style & WS_POPUP) && !(style & WS_CAPTION) : (style & WS_THICKFRAME) != 0);
        }, ec) && correct;
    };
    RECT before{}, full{}, after{};
    FWindowMetrics original, current;
    EXPECT(inspect(false, before) && system.GetMetrics(id, original, ec));
    EXPECT(system.SetFullscreen(id, true, ec) && system.SetFullscreen(id, true, ec));
    EXPECT(inspect(true, full) && system.GetMetrics(id, current, ec));
    EXPECT(current.PixelWidth == primary->Bounds.Width && current.PixelHeight == primary->Bounds.Height);
    EXPECT(!system.SetSize(id, 560, 300, ec) && ec == std::errc::device_or_resource_busy);
    EXPECT(!system.SetPosition(id, 0, 0, ec) && ec == std::errc::device_or_resource_busy);
    EXPECT(system.SetFullscreen(id, false, ec) && system.SetFullscreen(id, false, ec));
    EXPECT(inspect(false, after) && ::EqualRect(&before, &after));
    EXPECT(system.GetMetrics(id, current, ec) && current.Width == original.Width && current.Height == original.Height);
    FWindowEvent event;
    while (system.Poll(event))
        EXPECT(event.Type == EWindowEvent::Created || event.Type == EWindowEvent::Resized);
    EXPECT(system.WithWindow(id, [](const FNativeWindow& native) noexcept {
        ::SendMessageW(static_cast<HWND>(native.Window), WM_DISPLAYCHANGE, 0, 0);
    }, ec));
    EXPECT(system.Poll(event) && event.Window == id && event.Type == EWindowEvent::DisplaysChanged);
    EXPECT(!system.Poll(event));

    // Verify the system IME query and session boundaries without switching
    // languages, requiring a specific keyboard layout or generating real input.
    FTextInputState edit;
    edit.Session = 11;
    edit.Text = u"汉\U0001F680";
    edit.SelectionStart = edit.SelectionEnd = 3;
    edit.Caret = {24, 15, 1, 22};
    EXPECT(system.SetTextInput(id, &edit, ec));
    edit.Caret.Height = 90; // the window must use the previously copied snapshot
    IMECHARPOSITION position{};
    position.dwSize = sizeof(position);
    bool queried = false;
    EXPECT(system.WithWindow(id, [&](const FNativeWindow& native) noexcept {
        const auto hwnd = static_cast<HWND>(native.Window);
        ::SendMessageW(hwnd, WM_IME_STARTCOMPOSITION, 0, 0);
        queried = ::SendMessageW(hwnd, WM_IME_REQUEST, IMR_QUERYCHARPOSITION,
                                 reinterpret_cast<LPARAM>(&position)) != 0;
        ::SendMessageW(hwnd, WM_CHAR, 0xd83d, 1);
    }, ec));
    EXPECT(queried && std::abs(position.cLineHeight - 22.0 * current.Scale) <= 0.51);
    edit.Session = 12;
    EXPECT(system.SetTextInput(id, &edit, ec));
    EXPECT(system.Poll(event) && event.Type == EWindowEvent::Composition &&
           event.Edit.Session == 11 && event.Edit.Text.empty());
    EXPECT(system.WithWindow(id, [](const FNativeWindow& native) noexcept {
        const auto hwnd = static_cast<HWND>(native.Window);
        ::SendMessageW(hwnd, WM_CHAR, 0xde80, 1); // cannot complete a pair from the old field
        ::SendMessageW(hwnd, WM_IME_STARTCOMPOSITION, 0, 0);
        ::SendMessageW(hwnd, WM_IME_ENDCOMPOSITION, 0, 0);
        ::SendMessageW(hwnd, WM_CHAR, 0xd83d, 1);
        ::SendMessageW(hwnd, WM_CHAR, 0xde80, 1);
    }, ec));
    EXPECT(system.Poll(event) && event.Type == EWindowEvent::Composition &&
           event.Edit.Session == 12 && event.Edit.Text.empty());
    EXPECT(system.Poll(event) && event.Type == EWindowEvent::Text && event.Edit.Session == 12 &&
           event.Codepoint == U'\U0001F680' && event.TextSource == ETextSource::Committed);
    EXPECT(system.SetTextInput(id, nullptr, ec));
    EXPECT(!system.Poll(event));
    EXPECT(system.Destroy(id, ec));
    return true;
}

bool Exercise()
{
    std::error_code ec;
    FWindowSystem system;
    EXPECT(system.Open(ec));
    const auto first = system.Create({"HAL 视窗", 480, 320, true, false}, ec);
    EXPECT(first);
    const auto second = system.Create({"Secondary", 440, 260, false, false}, ec);
    EXPECT(second && first != second);
    FWindowEvent event;
    const auto next = [&](FWindowId id, EWindowEvent type) {
        return system.Poll(event) && event.Window == id && event.Type == type;
    };
    EXPECT(next(first, EWindowEvent::Created));
    const auto scale = event.Metrics.Scale;
    EXPECT(scale > 0 && next(second, EWindowEvent::Created));
    EXPECT(!system.Poll(event));

    bool delivered = false;
    EXPECT(system.WithWindow(first, [&](const FNativeWindow& native) noexcept {
        const auto hwnd = static_cast<HWND>(native.Window);
        if (!::IsWindow(hwnd) || ::IsWindowVisible(hwnd) || native.Platform != EWindowPlatform::Windows ||
            !native.Instance || native.Generation != first)
            return;
        ::SendMessageW(hwnd, WM_SETFOCUS, 0, 0);
        constexpr LPARAM key = (0x1e << 16) | 1;
        ::SendMessageW(hwnd, WM_KEYDOWN, 'A', key);
        ::SendMessageW(hwnd, WM_KEYDOWN, 'A', key | (1 << 30));
        ::SendMessageW(hwnd, WM_KEYUP, 'A', key | (3LL << 30));
        ::SendMessageW(hwnd, WM_CHAR, 0xd83d, 1);
        ::SendMessageW(hwnd, WM_CHAR, 0xde80, 1);
        ::SendMessageW(hwnd, WM_CHAR, 0xd83d, 1); // abandoned by the focus transition
        ::SendMessageW(hwnd, WM_KILLFOCUS, 0, 0);
        ::SendMessageW(hwnd, WM_CHAR, 0xde80, 1);
        ::SendMessageW(hwnd, WM_CHAR, L'文', 1);
        ::SendMessageW(hwnd, WM_MOUSEMOVE, 0, MAKELPARAM(-7, 12));
        ::SendMessageW(hwnd, WM_RBUTTONDOWN, MK_RBUTTON, MAKELPARAM(11, 5));
        ::SendMessageW(hwnd, WM_RBUTTONUP, 0, MAKELPARAM(11, 5));
        ::SendMessageW(hwnd, WM_XBUTTONDOWN, MAKEWPARAM(0, XBUTTON2), 0);
        ::SendMessageW(hwnd, WM_XBUTTONUP, MAKEWPARAM(0, XBUTTON2), 0);
        ::SendMessageW(hwnd, WM_MOUSEWHEEL, MAKEWPARAM(0, -60), 0);
        ::SendMessageW(hwnd, WM_MOUSEHWHEEL, MAKEWPARAM(0, 120), 0);
        delivered = DeliverDrop(hwnd);
    }, ec));
    EXPECT(delivered);
    EXPECT(next(first, EWindowEvent::FocusGained) && event.Metrics.Focused);
    EXPECT(next(first, EWindowEvent::KeyDown) && event.Key == EKey::A && !event.Repeat && event.NativeKey == 'A');
    EXPECT(next(first, EWindowEvent::KeyDown) && event.Key == EKey::A && event.Repeat);
    EXPECT(next(first, EWindowEvent::KeyUp) && event.Key == EKey::A && !event.Repeat);
    EXPECT(next(first, EWindowEvent::Text) && event.Codepoint == U'\U0001F680');
    EXPECT(next(first, EWindowEvent::FocusLost) && !event.Metrics.Focused);
    EXPECT(next(first, EWindowEvent::Text) && event.Codepoint == U'文');
    EXPECT(next(first, EWindowEvent::MouseMove) && std::abs(event.X * scale + 7) < 0.01 &&
           std::abs(event.Y * scale - 12) < 0.01);
    EXPECT(next(first, EWindowEvent::MouseDown) && event.Button == EMouseButton::Right);
    EXPECT(next(first, EWindowEvent::MouseUp) && event.Button == EMouseButton::Right);
    EXPECT(next(first, EWindowEvent::MouseDown) && event.Button == EMouseButton::Extra2);
    EXPECT(next(first, EWindowEvent::MouseUp) && event.Button == EMouseButton::Extra2);
    EXPECT(next(first, EWindowEvent::Wheel) && event.DeltaY == -0.5 && event.DeltaX == 0);
    EXPECT(next(first, EWindowEvent::Wheel) && event.DeltaX == 1 && event.DeltaY == 0);
    EXPECT(next(first, EWindowEvent::FilesDropped) && event.Paths.size() == 2);
    EXPECT(event.Paths[0] == L"fixtures\\地图.txt" && event.Paths[1] == L"fixtures\\two files.txt");
    EXPECT(!system.Poll(event));

    // Simulate the boundaries of a native size loop. An independent Core
    // test reader must see the update before the owner exits that loop.
    EXPECT(system.WithWindow(first, [](const FNativeWindow& native) noexcept {
        ::SendMessageW(static_cast<HWND>(native.Window), WM_ENTERSIZEMOVE, 0, 0);
    }, ec));
    EXPECT(system.SetSize(first, 510, 360, ec));
    EXPECT(CheckIndependentReader(system, first, ec));
    EXPECT(system.WithWindow(first, [](const FNativeWindow& native) noexcept {
        ::SendMessageW(static_cast<HWND>(native.Window), WM_EXITSIZEMOVE, 0, 0);
    }, ec));

    // Verify the real posted-message pump, including cross-window ordering.
    bool posted = false;
    EXPECT(system.WithWindow(second, [&](const FNativeWindow& native) noexcept {
        const auto hwnd = static_cast<HWND>(native.Window);
        posted = !(::GetWindowLongPtrW(hwnd, GWL_STYLE) & WS_THICKFRAME) &&
                 ::PostMessageW(hwnd, WM_CLOSE, 0, 0);
    }, ec));
    EXPECT(posted);
    EXPECT(system.WithWindow(first, [&](const FNativeWindow& native) noexcept {
        posted = ::PostMessageW(static_cast<HWND>(native.Window), WM_CLOSE, 0, 0) != FALSE;
    }, ec));
    EXPECT(posted && !system.Poll(event));
    EXPECT(system.Pump(0ms, ec));
    EXPECT(next(second, EWindowEvent::CloseRequested) && next(first, EWindowEvent::CloseRequested));
    FWindowMetrics metrics;
    EXPECT(system.GetMetrics(second, metrics, ec) && metrics.Generation == second);
    EXPECT(system.Destroy(second, ec) && next(second, EWindowEvent::Destroyed));
    EXPECT(system.Destroy(first, ec) && next(first, EWindowEvent::Destroyed));
    EXPECT(!system.Poll(event));
    ::PostQuitMessage(0);
    EXPECT(system.Pump(0ms, ec) && next(0, EWindowEvent::Quit) && !system.Poll(event));
    return true;
}
} // namespace

int main()
{
    return CheckDevices(COINIT_MULTITHREADED) && CheckDevices(COINIT_APARTMENTTHREADED) &&
           CheckSurfaceLoss() && CheckDesktop() && Exercise() ? 0 : 1;
}
