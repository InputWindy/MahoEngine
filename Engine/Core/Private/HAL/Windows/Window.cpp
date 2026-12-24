// Adapted from InputWindy/Maho2 (73e19235), Plugins/Platform/Private/PlatformModule.cpp.
// Copyright (c) 2026 InputWindy. MIT license, see LICENSE.Maho2.txt.
#include "../WindowInternal.h"
#include <Core/Diagnostics/Fatal.h>
#include "../NativeError.h"
#include "Utf8.h"

#include <imm.h>
#include <shellapi.h>
#include <shellscalingapi.h>

#include <algorithm>
#include <bit>
#include <climits>
#include <cstddef>
#include <iterator>
#include <map>
#include <type_traits>
#include <utility>

namespace Maho::HAL::Detail
{
namespace
{
constexpr wchar_t ClassName[] = L"Maho.Core.HAL.Window";

bool SystemFailure(std::error_code& ec) noexcept
{
    ec = LastError();
    return ec ? false : Fail(ec, std::errc::io_error);
}

// Keep optional exports out of Core's import table. Use the window's DPI
// context only while making native calls, never change the process default.
template<class Fn>
Fn UserFunction(const char* name) noexcept
{
    return std::bit_cast<Fn>(::GetProcAddress(::GetModuleHandleW(L"user32.dll"), name));
}

struct FDpiScope
{
    decltype(&::SetThreadDpiAwarenessContext) Set =
        UserFunction<decltype(Set)>("SetThreadDpiAwarenessContext");
    DPI_AWARENESS_CONTEXT Previous = nullptr;

    FDpiScope() noexcept
    {
        if (Set)
        {
            Previous = Set(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
            if (!Previous)
                Previous = Set(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE);
        }
    }
    ~FDpiScope() { if (Previous) Set(Previous); }
};

UINT WindowDpi(HWND hwnd) noexcept
{
    static const auto getDpi = UserFunction<decltype(&::GetDpiForWindow)>("GetDpiForWindow");
    const UINT dpi = getDpi ? getDpi(hwnd) : 0;
    return dpi ? dpi : USER_DEFAULT_SCREEN_DPI;
}

FWindowRect DesktopRect(RECT rect) noexcept
{
    return {rect.left, rect.top, rect.right - rect.left, rect.bottom - rect.top};
}

struct FMonitorList
{
    std::vector<FDisplayInfo>& Out;
    std::error_code& Error;
    decltype(&::GetDpiForMonitor) GetDpi = nullptr;

    static BOOL CALLBACK Collect(HMONITOR handle, HDC, RECT*, LPARAM param) noexcept
    {
        auto& list = *reinterpret_cast<FMonitorList*>(param);
        MONITORINFOEXW info{};
        info.cbSize = sizeof(info);
        if (!::GetMonitorInfoW(handle, &info))
            return SystemFailure(list.Error);
        try
        {
            FDisplayInfo display;
            display.Name = ToUtf8(info.szDevice, list.Error);
            if (list.Error)
                return FALSE;
            display.Primary = (info.dwFlags & MONITORINFOF_PRIMARY) != 0;
            display.Bounds = DesktopRect(info.rcMonitor);
            display.WorkArea = DesktopRect(info.rcWork);
            UINT x = 0, y = 0;
            if (list.GetDpi && SUCCEEDED(list.GetDpi(handle, MDT_EFFECTIVE_DPI, &x, &y)) && x)
                display.Scale = static_cast<double>(x) / USER_DEFAULT_SCREEN_DPI;
            list.Out.push_back(std::move(display));
            return TRUE;
        }
        catch (...) { return Fail(list.Error, std::errc::not_enough_memory); }
    }
};

bool MonitorBounds(HWND hwnd, RECT& bounds) noexcept
{
    MONITORINFO info{};
    info.cbSize = sizeof(info);
    if (!::GetMonitorInfoW(::MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST), &info))
        return false;
    bounds = info.rcMonitor;
    return true;
}

bool ApplyBounds(HWND hwnd, const RECT& rect, UINT flags = 0) noexcept
{
    return ::SetWindowPos(hwnd, nullptr, rect.left, rect.top, rect.right - rect.left,
                          rect.bottom - rect.top, SWP_NOZORDER | SWP_NOACTIVATE | flags) != FALSE;
}

bool OuterSize(int width, int height, DWORD style, DWORD extended, UINT dpi, SIZE& size)
{
    RECT rect{0, 0, ::MulDiv(width, dpi, USER_DEFAULT_SCREEN_DPI),
                    ::MulDiv(height, dpi, USER_DEFAULT_SCREEN_DPI)};
    static const auto adjust = UserFunction<decltype(&::AdjustWindowRectExForDpi)>("AdjustWindowRectExForDpi");
    if (!(adjust ? adjust(&rect, style, FALSE, extended, dpi) :
                   ::AdjustWindowRectEx(&rect, style, FALSE, extended)))
        return false;
    size = {rect.right - rect.left, rect.bottom - rect.top};
    return true;
}

EKey KeyFromMessage(WPARAM key, LPARAM data) noexcept
{
    // Map physical set-1 positions to HID usages. Text comes from WM_CHAR,
    // independently of the keyboard layout and the user's modifier state.
    if (key == VK_PAUSE) return EKey::Pause;
    if (key == VK_SNAPSHOT) return EKey::PrintScreen;
    if (key == VK_NUMLOCK) return EKey::NumLock;
    UINT scan = (static_cast<UINT_PTR>(data) >> 16) & 0xff;
    bool extended = (data & (1 << 24)) != 0;
    if (!scan)
    {
        const UINT mapped = ::MapVirtualKeyW(static_cast<UINT>(key), MAPVK_VK_TO_VSC_EX);
        scan = mapped & 0xff;
        extended = extended || (mapped & 0xff00) == 0xe000;
    }
    if (extended)
    {
        switch (scan)
        {
        case 0x1c: return EKey::KeypadEnter;
        case 0x1d: return EKey::RightControl;
        case 0x35: return EKey::KeypadDivide;
        case 0x38: return EKey::RightAlt;
        case 0x47: return EKey::Home;
        case 0x48: return EKey::Up;
        case 0x49: return EKey::PageUp;
        case 0x4b: return EKey::Left;
        case 0x4d: return EKey::Right;
        case 0x4f: return EKey::End;
        case 0x50: return EKey::Down;
        case 0x51: return EKey::PageDown;
        case 0x52: return EKey::Insert;
        case 0x53: return EKey::Delete;
        case 0x5b: return EKey::LeftMeta;
        case 0x5c: return EKey::RightMeta;
        case 0x5d: return EKey::Menu;
        default: return EKey::Unknown;
        }
    }
    using enum EKey;
    constexpr EKey codes[] = {
        Unknown, Escape, Digit1, Digit2, Digit3, Digit4, Digit5, Digit6,
        Digit7, Digit8, Digit9, Digit0, Minus, Equal, Backspace, Tab,
        Q, W, E, R, T, Y, U, I,
        O, P, LeftBracket, RightBracket, Enter, LeftControl, A, S,
        D, F, G, H, J, K, L, Semicolon,
        Apostrophe, Grave, LeftShift, Backslash, Z, X, C, V,
        B, N, M, Comma, Period, Slash, RightShift, KeypadMultiply,
        LeftAlt, Space, CapsLock, F1, F2, F3, F4, F5,
        F6, F7, F8, F9, F10, NumLock, ScrollLock, Keypad7,
        Keypad8, Keypad9, KeypadMinus, Keypad4, Keypad5, Keypad6, KeypadPlus, Keypad1,
        Keypad2, Keypad3, Keypad0, KeypadPeriod, Unknown, Unknown, NonUSBackslash, F11,
        F12
    };
    return scan < std::size(codes) ? codes[scan] : EKey::Unknown;
}

// Raw input is registered per usage for the entire process. Never replace
// another component's registration or remove it when our window is released.
bool RawMouse(HWND hwnd, bool enable, std::error_code& ec)
{
    RAWINPUTDEVICE local[16]{};
    RAWINPUTDEVICE* devices = local;
    std::vector<RAWINPUTDEVICE> extra;
    UINT capacity = static_cast<UINT>(std::size(local));
    UINT count = ::GetRegisteredRawInputDevices(devices, &capacity, sizeof(RAWINPUTDEVICE));
    if (count == UINT_MAX && ::GetLastError() == ERROR_INSUFFICIENT_BUFFER)
    {
        extra.resize(capacity);
        devices = extra.data();
        count = ::GetRegisteredRawInputDevices(devices, &capacity, sizeof(RAWINPUTDEVICE));
    }
    if (count == UINT_MAX)
        return SystemFailure(ec);
    bool ours = false;
    for (UINT i = 0; i < count; ++i)
    {
        const auto& device = devices[i];
        if (device.usUsagePage != 1 || (device.usUsage != 2 && device.usUsage != 0))
            continue;
        if (enable)
            return Fail(ec, std::errc::device_or_resource_busy);
        if (device.usUsage == 2 && device.hwndTarget == hwnd && !device.dwFlags)
            ours = true;
    }
    if (!enable && !ours)
        return true;
    RAWINPUTDEVICE mouse{1, 2, enable ? 0UL : RIDEV_REMOVE, enable ? hwnd : nullptr};
    return ::RegisterRawInputDevices(&mouse, 1, sizeof(mouse)) || SystemFailure(ec);
}

struct FWindow
{
    FWindowId Id;
    FWindowEvents& Events;
    HWND Hwnd = nullptr;
    bool Published = false;
    bool Focused = false;
    FCursorOptions Cursor;
    bool Fullscreen = false;
    DWORD WindowedStyle = 0;
    WINDOWPLACEMENT Placement{};
    FTextInputState Input{};
    bool Composing = false;
    RECT Clip{};
    char32_t High = 0;
    struct FContact
    {
        POINT Point;
        EPointerType Tool;
    };
    std::map<UINT, FContact> Contacts;

    FWindow(FWindowId id, FWindowEvents& events) : Id(id), Events(events) {}

    FWindowEvent Event(EWindowEvent type) const
    {
        FWindowEvent event;
        event.Type = type;
        event.Window = Id;
        return event;
    }

    bool Metrics(FWindowMetrics& out) const noexcept
    {
        RECT client{};
        if (!::GetClientRect(Hwnd, &client))
            return false;
        const UINT dpi = WindowDpi(Hwnd);
        out = {};
        out.Generation = Id;
        out.Focused = Focused;
        out.Scale = static_cast<double>(dpi) / USER_DEFAULT_SCREEN_DPI;
        if (!::IsIconic(Hwnd))
        {
            out.PixelWidth = client.right;
            out.PixelHeight = client.bottom;
            out.Width = ::MulDiv(client.right, USER_DEFAULT_SCREEN_DPI, dpi);
            out.Height = ::MulDiv(client.bottom, USER_DEFAULT_SCREEN_DPI, dpi);
        }
        return true;
    }

    void PublishMetrics(EWindowEvent type)
    {
        auto event = Event(type);
        if (Metrics(event.Metrics))
        {
            UpdateSurface(event.Metrics);
            Events.Push(std::move(event));
        }
        else
            Events.Resync();
    }

    void UpdateSurface(const FWindowMetrics& metrics) const noexcept
    {
        Events.Surfaces.Update(Id, metrics, ::IsWindowVisible(Hwnd) != FALSE, ::IsIconic(Hwnd) != FALSE, false);
    }

    void RefreshSurface() const noexcept
    {
        FWindowMetrics metrics;
        if (Metrics(metrics))
            UpdateSurface(metrics);
        else
            Events.Resync();
    }

    void Position(FWindowEvent& event, POINT client) const noexcept
    {
        const double scale = static_cast<double>(USER_DEFAULT_SCREEN_DPI) / WindowDpi(Hwnd);
        event.X = client.x * scale;
        event.Y = client.y * scale;
    }

    bool ChangeFullscreen(bool enabled, std::error_code& ec);
    void SetFocusState(bool focused);
    bool UpdateClip() noexcept;
    bool ReleasePointer(std::error_code& ec) noexcept;
    void LosePointer() noexcept;
    bool ApplyPointer(FCursorOptions options, std::error_code& ec);
    void Text(char32_t unit);
    bool UpdateInput(const FTextInputState* state, std::error_code& ec);
    void PositionCandidate(DWORD index = 0) const noexcept;
    void EndComposition(bool cancel);
    void Composition(LPARAM flags);
    bool PointerMessage(UINT message, UINT id);
    void CancelTouches();
    LRESULT Message(UINT message, WPARAM wp, LPARAM lp);
};

bool FWindow::ChangeFullscreen(bool enabled, std::error_code& ec)
{
    if (Fullscreen == enabled)
        return true;
    if (::IsIconic(Hwnd))
        return Fail(ec, std::errc::resource_unavailable_try_again);

    RECT bounds{};
    if (!MonitorBounds(Hwnd, bounds))
        return SystemFailure(ec);
    const auto style = static_cast<DWORD>(::GetWindowLongPtrW(Hwnd, GWL_STYLE));
    if (enabled)
    {
        Placement.length = sizeof(Placement);
        if (!::GetWindowPlacement(Hwnd, &Placement))
            return SystemFailure(ec);
        WindowedStyle = style;
    }
    // Borderless on the current monitor. Never change its mode, the global
    // taskbar policy or the window's visibility when switching presentation.
    const DWORD target = enabled ? (style & ~(WS_OVERLAPPEDWINDOW | WS_MAXIMIZE)) | WS_POPUP
                                 : (WindowedStyle & ~WS_VISIBLE) | (style & WS_VISIBLE);
    ::SetLastError(ERROR_SUCCESS);
    if (!::SetWindowLongPtrW(Hwnd, GWL_STYLE, target) && ::GetLastError())
        return SystemFailure(ec);
    Fullscreen = enabled;
    auto restore = Placement;
    if (!(style & WS_VISIBLE))
        restore.showCmd = SW_HIDE;
    else if (restore.showCmd == SW_HIDE)
        restore.showCmd = SW_SHOWNOACTIVATE;
    if (enabled ? ApplyBounds(Hwnd, bounds, SWP_FRAMECHANGED) :
        (::SetWindowPlacement(Hwnd, &restore) &&
         ::SetWindowPos(Hwnd, nullptr, 0, 0, 0, 0,
             SWP_FRAMECHANGED | SWP_NOSIZE | SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE)))
        return true;

    SystemFailure(ec);
    Fullscreen = !enabled;
    ::SetWindowLongPtrW(Hwnd, GWL_STYLE, style);
    if (enabled)
        ::SetWindowPlacement(Hwnd, &Placement);
    else
        ApplyBounds(Hwnd, bounds, SWP_FRAMECHANGED);
    Events.Resync();
    return false;
}

bool FWindow::UpdateClip() noexcept
{
    RECT client{};
    if (!::GetClientRect(Hwnd, &client) || ::IsRectEmpty(&client))
        return false;
    POINT tl{client.left, client.top}, br{client.right, client.bottom};
    if (!::ClientToScreen(Hwnd, &tl) || !::ClientToScreen(Hwnd, &br))
        return false;
    const RECT bounds{tl.x, tl.y, br.x, br.y};
    if (!::ClipCursor(&bounds))
        return false;
    Clip = bounds;
    ::GetClipCursor(&Clip);
    return true;
}

bool FWindow::ReleasePointer(std::error_code& ec) noexcept
{
    // ReleaseCapture itself sends WM_CAPTURECHANGED. Clear local ownership first.
    const auto previous = std::exchange(Cursor, FCursorOptions{});
    if (previous.Confine)
    {
        RECT actual{};
        if ((!::GetClipCursor(&actual) || ::EqualRect(&Clip, &actual)) && !::ClipCursor(nullptr))
        {
            Cursor.Confine = true; // retry on the next release or destruction
            SystemFailure(ec);
        }
    }
    if (!previous.Visible && !::GetCursor())
        ::SetCursor(::LoadCursorW(nullptr, MAKEINTRESOURCEW(32512)));
    if (previous.Capture && ::GetCapture() == Hwnd && !::ReleaseCapture())
    {
        Cursor.Capture = true;
        SystemFailure(ec);
    }
    if (previous.RawMotion)
    {
        try { Cursor.RawMotion = !RawMouse(Hwnd, false, ec); }
        catch (...)
        {
            Cursor.RawMotion = true;
            Fail(ec, std::errc::not_enough_memory);
        }
    }
    return !ec;
}

void FWindow::LosePointer() noexcept
{
    const bool notify = Cursor.Capture || Cursor.Confine || Cursor.RawMotion || !Cursor.Visible;
    std::error_code ec;
    if (!ReleasePointer(ec))
        Events.Resync();
    if (notify && Published)
        Events.Push(Event(EWindowEvent::CaptureLost));
}

bool FWindow::ApplyPointer(FCursorOptions options, std::error_code& ec)
{
    const bool active = !options.Visible || options.Capture || options.Confine || options.RawMotion;
    if (active && (!Focused || ::GetFocus() != Hwnd || ::GetForegroundWindow() != Hwnd || ::IsIconic(Hwnd)))
        return Fail(ec, std::errc::resource_unavailable_try_again);
    if (options.Capture && ::GetCapture() && ::GetCapture() != Hwnd)
        return Fail(ec, std::errc::device_or_resource_busy);
    if (!ReleasePointer(ec))
        return false;
    if (!active)
        return true;

    if (options.RawMotion && !RawMouse(Hwnd, true, ec))
        return false;
    Cursor.RawMotion = options.RawMotion;
    if (options.Capture)
    {
        ::SetCapture(Hwnd);
        Cursor.Capture = ::GetCapture() == Hwnd;
        if (!Cursor.Capture)
            Fail(ec, std::errc::resource_unavailable_try_again);
    }
    if (!ec && options.Confine)
    {
        Cursor.Confine = UpdateClip();
        if (!Cursor.Confine)
            SystemFailure(ec);
    }
    if (ec)
    {
        LosePointer();
        return false;
    }

    // WM_SETCURSOR handles subsequent movement. Leave the thread's ShowCursor
    // counter alone so a hidden cursor does not follow the user to another app.
    Cursor.Visible = options.Visible;
    POINT point{};
    if (!Cursor.Visible && ::GetCursorPos(&point) && ::WindowFromPoint(point) == Hwnd &&
        ::ScreenToClient(Hwnd, &point))
    {
        RECT client{};
        if (::GetClientRect(Hwnd, &client) && ::PtInRect(&client, point))
            ::SetCursor(nullptr);
    }
    return true;
}

void FWindow::SetFocusState(bool focused)
{
    const bool changed = Focused != focused;
    Focused = focused;
    if (focused)
        PositionCandidate();
    else
    {
        High = 0;
        EndComposition(true);
        LosePointer();
        CancelTouches();
    }
    if (changed && Published)
        PublishMetrics(focused ? EWindowEvent::FocusGained : EWindowEvent::FocusLost);
}

void FWindow::Text(char32_t unit)
{
    if (unit >= 0xd800 && unit <= 0xdbff)
    {
        High = unit;
        return;
    }
    const auto high = std::exchange(High, 0);
    if (unit >= 0xdc00 && unit <= 0xdfff)
    {
        if (!high)
            return;
        unit = 0x10000 + ((high - 0xd800) << 10) + (unit - 0xdc00);
    }
    if (unit && unit <= 0x10ffff)
    {
        auto event = Event(EWindowEvent::Text);
        event.Codepoint = unit;
        event.Edit.Session = Input.Session;
        Events.Push(std::move(event));
    }
}

// An IMM context can be shared by other windows on this thread. Keep native
// handles scoped to a message and only reposition an IME owned by this focus.
struct FInputContext
{
    HWND Hwnd;
    HIMC Handle = ::ImmGetContext(Hwnd);
    ~FInputContext() { if (Handle) ::ImmReleaseContext(Hwnd, Handle); }

    bool Read(DWORD field, std::u16string& text) const
    {
        const LONG bytes = ::ImmGetCompositionStringW(Handle, field, nullptr, 0);
        if (bytes < 0 || bytes % 2)
            return false;
        text.resize(bytes / 2);
        return !bytes || ::ImmGetCompositionStringW(Handle, field, text.data(), bytes) == bytes;
    }
};

RECT CandidateArea(HWND hwnd, const FWindowRect& caret) noexcept
{
    const UINT dpi = WindowDpi(hwnd);
    const LONG x = ::MulDiv(caret.X, dpi, USER_DEFAULT_SCREEN_DPI);
    const LONG y = ::MulDiv(caret.Y, dpi, USER_DEFAULT_SCREEN_DPI);
    const auto end = [dpi](LONG begin, int length) {
        const int pixels = std::max(::MulDiv(length, dpi, USER_DEFAULT_SCREEN_DPI), 1);
        return begin > LONG_MAX - pixels ? LONG_MAX : begin + pixels;
    };
    return {x, y, end(x, caret.Width), end(y, caret.Height)};
}

void FWindow::PositionCandidate(DWORD index) const noexcept
{
    if (!Input.Session || ::GetFocus() != Hwnd)
        return;
    const FInputContext context{Hwnd};
    if (!context.Handle)
        return;
    const auto rect = CandidateArea(Hwnd, Input.Caret);
    CANDIDATEFORM form{index, CFS_EXCLUDE, {rect.left, rect.bottom}, rect};
    ::ImmSetCandidateWindow(context.Handle, &form);
}

void FWindow::EndComposition(bool cancel)
{
    if (!std::exchange(Composing, false))
        return;
    if (cancel && ::GetFocus() == Hwnd)
    {
        const FInputContext context{Hwnd};
        if (context.Handle)
            ::ImmNotifyIME(context.Handle, NI_COMPOSITIONSTR, CPS_CANCEL, 0);
    }
    auto event = Event(EWindowEvent::Composition);
    event.Edit.Session = Input.Session;
    Events.Push(std::move(event)); // empty preedit removes the previous marked text
}

bool FWindow::UpdateInput(const FTextInputState* state, std::error_code& ec)
{
    FTextInputState next;
    if (state)
        next = *state;
    const bool attach = next.Session && !Input.Session;
    const bool detach = !next.Session && Input.Session;
    if (Input.Session != next.Session)
    {
        EndComposition(true);
        High = 0;
    }
    // Association can synchronously send WM_IME_SETCONTEXT. It must see
    // the new session so that the native preedit window stays suppressed.
    Input = std::move(next);
    if (attach && !::ImmAssociateContextEx(Hwnd, nullptr, IACE_DEFAULT))
    {
        Input = {};
        return Fail(ec, std::errc::not_supported);
    }
    if (detach)
        ::ImmAssociateContext(Hwnd, nullptr);
    PositionCandidate();
    return true;
}

void FWindow::Composition(LPARAM flags)
{
    if (!flags)
    {
        EndComposition(false);
        return;
    }
    const FInputContext context{Hwnd};
    if (!context.Handle)
    {
        EndComposition(false);
        Events.Resync();
        return;
    }
    // Consume the result ourselves. DefWindowProc would turn it into
    // WM_IME_CHAR and then WM_CHAR, submitting the same text twice.
    if (flags & GCS_RESULTSTR)
    {
        std::u16string result;
        if (!context.Read(GCS_RESULTSTR, result))
        {
            EndComposition(false);
            Events.Resync();
            return;
        }
        EndComposition(false);
        High = 0;
        for (char16_t unit : result)
            Text(unit);
        High = 0;
    }
    if (flags & (GCS_COMPSTR | GCS_COMPATTR | GCS_CURSORPOS))
    {
        auto event = Event(EWindowEvent::Composition);
        auto& edit = event.Edit;
        edit.Session = Input.Session;
        if (!context.Read(GCS_COMPSTR, edit.Text))
        {
            EndComposition(false);
            Events.Resync();
            return;
        }
        const auto length = static_cast<LONG>(edit.Text.size());
        const auto cursor = ::ImmGetCompositionStringW(context.Handle, GCS_CURSORPOS, nullptr, 0);
        LONG position = cursor < 0 ? length : std::min(cursor, length);
        if (position > 0 && position < length && edit.Text[position] >= 0xdc00 && edit.Text[position] <= 0xdfff)
            --position;
        edit.SelectionStart = edit.SelectionEnd = position;
        if (length)
        {
            edit.MarkedStart = 0;
            edit.MarkedEnd = length;
        }
        Composing = length != 0;
        Events.Push(std::move(event));
        PositionCandidate();
    }
}

void FWindow::CancelTouches()
{
    for (const auto& [id, contact] : Contacts)
    {
        auto event = Event(EWindowEvent::TouchCancel);
        event.TouchId = id;
        event.Pointer = contact.Tool;
        Position(event, contact.Point);
        Events.Push(std::move(event));
    }
    Contacts.clear();
}

bool FWindow::PointerMessage(UINT message, UINT id)
{
    static const auto infoFor = UserFunction<decltype(&::GetPointerInfo)>("GetPointerInfo");
    POINTER_INFO info{};
    auto contact = Contacts.find(id);
    FWindowEvent event = Event(EWindowEvent::TouchCancel);
    event.TouchId = id;
    if (message == WM_POINTERCAPTURECHANGED || !infoFor || !infoFor(id, &info))
    {
        if (contact == Contacts.end())
            return false;
        event.Pointer = contact->second.Tool;
        Position(event, contact->second.Point);
        Contacts.erase(contact);
    }
    else
    {
        if (info.pointerType != PT_TOUCH && info.pointerType != PT_PEN)
            return false;
        if (message == WM_POINTERENTER || message == WM_POINTERLEAVE)
            return true; // contact lifetime follows down, up and capture loss
        auto point = info.ptPixelLocation;
        if (!::ScreenToClient(Hwnd, &point))
        {
            CancelTouches();
            Events.Resync();
            return true;
        }
        Position(event, point);
        if (info.pointerType == PT_TOUCH)
        {
            event.Pointer = EPointerType::Finger;
            static const auto getTouch = UserFunction<decltype(&::GetPointerTouchInfo)>("GetPointerTouchInfo");
            POINTER_TOUCH_INFO touch{};
            if (getTouch && getTouch(id, &touch))
            {
                if (touch.touchMask & TOUCH_MASK_PRESSURE)
                    event.Pressure = std::min(touch.pressure, 1024u) / 1024.0;
                if (touch.touchMask & TOUCH_MASK_CONTACTAREA)
                {
                    const auto& rect = touch.rcContact;
                    const double ratio = static_cast<double>(USER_DEFAULT_SCREEN_DPI) / WindowDpi(Hwnd);
                    event.ContactWidth = (rect.right - rect.left) * ratio;
                    event.ContactHeight = (rect.bottom - rect.top) * ratio;
                }
            }
        }
        else
        {
            event.Pointer = contact != Contacts.end() ? contact->second.Tool : EPointerType::Pen;
            static const auto getPen = UserFunction<decltype(&::GetPointerPenInfo)>("GetPointerPenInfo");
            POINTER_PEN_INFO pen{};
            if (getPen && getPen(id, &pen))
            {
                event.Pointer = pen.penFlags & (PEN_FLAG_ERASER | PEN_FLAG_INVERTED)
                    ? EPointerType::Eraser : EPointerType::Pen;
                if (pen.penMask & PEN_MASK_PRESSURE)
                    event.Pressure = std::min(pen.pressure, 1024u) / 1024.0;
                if ((pen.penMask & PEN_MASK_TILT_X) && (pen.penMask & PEN_MASK_TILT_Y))
                {
                    event.HasTilt = true;
                    event.TiltX = pen.tiltX;
                    event.TiltY = pen.tiltY;
                }
            }
        }
        if ((info.pointerFlags & POINTER_FLAG_CANCELED) || message == WM_POINTERUP)
        {
            if (contact == Contacts.end())
                return true;
            if (!(info.pointerFlags & POINTER_FLAG_CANCELED))
                event.Type = EWindowEvent::TouchUp;
            Contacts.erase(contact);
        }
        else
        {
            if (message != WM_POINTERDOWN && contact == Contacts.end())
                return true;
            event.Type = message == WM_POINTERDOWN ? EWindowEvent::TouchDown : EWindowEvent::TouchMove;
            Contacts[id] = {point, event.Pointer};
        }
    }
    Events.Push(std::move(event));
    return true;
}

LRESULT FWindow::Message(UINT message, WPARAM wp, LPARAM lp)
{
    const HWND hwnd = Hwnd;
    if (message == WM_DESTROY)
    {
        Events.Surfaces.Lost(Id);
        ::DragAcceptFiles(hwnd, FALSE);
        EndComposition(true);
        LosePointer();
        CancelTouches();
        if (std::exchange(Published, false))
            Events.Push(Event(EWindowEvent::Destroyed));
        return 0;
    }
    if (!Published)
        return ::DefWindowProcW(hwnd, message, wp, lp);

    switch (message)
    {
    case WM_CLOSE:
        Events.Push(Event(EWindowEvent::CloseRequested));
        return 0;
    case WM_SETFOCUS:
        SetFocusState(true);
        return 0;
    case WM_KILLFOCUS:
        SetFocusState(false);
        return 0;
    case WM_ACTIVATE:
        if (LOWORD(wp) == WA_INACTIVE)
            SetFocusState(false);
        break;
    case WM_SIZE:
        if (wp == SIZE_MINIMIZED)
            SetFocusState(false);
        if (Cursor.Confine && !UpdateClip())
            LosePointer();
        PositionCandidate();
        PublishMetrics(EWindowEvent::Resized);
        return 0;
    case WM_WINDOWPOSCHANGED:
        // A show/hide without a size change need not send WM_SIZE. Let
        // DefWindowProc deliver any associated WM_MOVE and WM_SIZE too.
        if (const auto* position = reinterpret_cast<const WINDOWPOS*>(lp);
            position && (position->flags & (SWP_SHOWWINDOW | SWP_HIDEWINDOW)))
            RefreshSurface();
        break;
    case WM_MOVE:
        if (Cursor.Confine && !UpdateClip())
            LosePointer();
        return 0;
    case WM_DISPLAYCHANGE:
    {
        Events.Push(Event(EWindowEvent::DisplaysChanged));
        RECT rect{};
        if (Fullscreen && !::IsIconic(hwnd) &&
            (!MonitorBounds(hwnd, rect) || !ApplyBounds(hwnd, rect)))
            Events.Resync();
        return 0;
    }
    case WM_SETTINGCHANGE:
        if (wp == SPI_SETWORKAREA)
            Events.Push(Event(EWindowEvent::DisplaysChanged));
        break;
    case WM_DPICHANGED:
        if (const auto* bounds = reinterpret_cast<const RECT*>(lp))
        {
            RECT rect = *bounds;
            if ((Fullscreen && !MonitorBounds(hwnd, rect)) || !ApplyBounds(hwnd, rect))
                Events.Resync();
        }
        // A backing-scale change can preserve the same client pixel extent.
        RefreshSurface();
        return 0;
    case WM_CANCELMODE:
        LosePointer();
        CancelTouches();
        break;
    case WM_CAPTURECHANGED:
        if (Cursor.Capture)
            LosePointer();
        return 0;
    case WM_SETCURSOR:
        if (!Cursor.Visible && LOWORD(lp) == HTCLIENT)
        {
            ::SetCursor(nullptr);
            return TRUE;
        }
        break;

    case WM_KEYDOWN: case WM_SYSKEYDOWN:
    case WM_KEYUP: case WM_SYSKEYUP:
    {
        const bool down = message == WM_KEYDOWN || message == WM_SYSKEYDOWN;
        auto event = Event(down ? EWindowEvent::KeyDown : EWindowEvent::KeyUp);
        event.Key = KeyFromMessage(wp, lp);
        event.NativeKey = static_cast<std::uint32_t>(wp);
        event.Repeat = down && (lp & (1 << 30));
        Events.Push(std::move(event));
        if (message == WM_KEYDOWN || message == WM_KEYUP)
            return 0;
        break; // Keep system actions such as Alt+F4.
    }
    case WM_IME_SETCONTEXT:
        if (Input.Session)
            lp &= ~static_cast<LPARAM>(ISC_SHOWUICOMPOSITIONWINDOW);
        break; // keep the system candidate list and IME status UI
    case WM_IME_STARTCOMPOSITION:
        if (!Input.Session)
            break;
        High = 0;
        Composing = true;
        PositionCandidate();
        return 0;
    case WM_IME_COMPOSITION:
        if (!Input.Session)
            break;
        Composition(lp);
        return 0;
    case WM_IME_ENDCOMPOSITION:
        if (!Input.Session)
            break;
        EndComposition(false);
        return 0;
    case WM_IME_NOTIFY:
        if (wp == IMN_OPENCANDIDATE)
            for (DWORD index = 0; index < 32; ++index)
                if (static_cast<DWORD>(lp) & (1UL << index))
                    PositionCandidate(index);
        break;
    case WM_IME_REQUEST:
        if (wp == IMR_QUERYCHARPOSITION && lp && Input.Session)
        {
            auto& position = *reinterpret_cast<IMECHARPOSITION*>(lp);
            auto caret = CandidateArea(hwnd, Input.Caret);
            POINT point{caret.left, caret.top};
            if (position.dwSize < sizeof(position) || !::ClientToScreen(hwnd, &point) ||
                !::GetClientRect(hwnd, &position.rcDocument))
                return FALSE;
            ::MapWindowPoints(hwnd, nullptr, reinterpret_cast<POINT*>(&position.rcDocument), 2);
            position.pt = point;
            position.cLineHeight = caret.bottom - caret.top;
            return TRUE;
        }
        break;
    case WM_CHAR:
        Text(static_cast<char32_t>(wp));
        return 0;
    case WM_UNICHAR:
        if (wp == UNICODE_NOCHAR)
            return TRUE;
        High = 0;
        if (wp < 0xd800 || (wp > 0xdfff && wp <= 0x10ffff))
            Text(static_cast<char32_t>(wp));
        return 0;

    case WM_MOUSEMOVE:
    case WM_LBUTTONDOWN: case WM_LBUTTONUP:
    case WM_RBUTTONDOWN: case WM_RBUTTONUP:
    case WM_MBUTTONDOWN: case WM_MBUTTONUP:
    case WM_XBUTTONDOWN: case WM_XBUTTONUP:
    case WM_MOUSEWHEEL: case WM_MOUSEHWHEEL:
    {
        POINT point{static_cast<short>(LOWORD(lp)), static_cast<short>(HIWORD(lp))};
        auto event = Event(EWindowEvent::MouseMove);
        if (message == WM_MOUSEWHEEL || message == WM_MOUSEHWHEEL)
        {
            if (!::ScreenToClient(hwnd, &point))
            {
                Events.Resync();
                return 0;
            }
            event.Type = EWindowEvent::Wheel;
            const auto delta = static_cast<double>(GET_WHEEL_DELTA_WPARAM(wp)) / WHEEL_DELTA;
            (message == WM_MOUSEWHEEL ? event.DeltaY : event.DeltaX) = delta;
        }
        else if (message != WM_MOUSEMOVE)
        {
            const bool down = message == WM_LBUTTONDOWN || message == WM_RBUTTONDOWN ||
                              message == WM_MBUTTONDOWN || message == WM_XBUTTONDOWN;
            event.Type = down ? EWindowEvent::MouseDown : EWindowEvent::MouseUp;
            if (message == WM_LBUTTONDOWN || message == WM_LBUTTONUP)
                event.Button = EMouseButton::Left;
            else if (message == WM_RBUTTONDOWN || message == WM_RBUTTONUP)
                event.Button = EMouseButton::Right;
            else if (message == WM_MBUTTONDOWN || message == WM_MBUTTONUP)
                event.Button = EMouseButton::Middle;
            else
                event.Button = GET_XBUTTON_WPARAM(wp) == XBUTTON1 ? EMouseButton::Extra1 : EMouseButton::Extra2;
        }
        Position(event, point);
        Events.Push(std::move(event));
        return message == WM_XBUTTONDOWN || message == WM_XBUTTONUP;
    }
    case WM_INPUT:
    {
        RAWINPUT packet{};
        UINT size = sizeof(packet);
        if (!Focused || !Cursor.RawMotion || GET_RAWINPUT_CODE_WPARAM(wp) != RIM_INPUT)
            break;
        const UINT bytes = ::GetRawInputData(reinterpret_cast<HRAWINPUT>(lp), RID_INPUT,
            &packet, &size, sizeof(RAWINPUTHEADER));
        if (bytes == UINT_MAX || bytes < offsetof(RAWINPUT, data) + offsetof(RAWMOUSE, lLastY) + sizeof(LONG))
        {
            Events.Resync();
            break;
        }
        const auto& mouse = packet.data.mouse;
        if (packet.header.dwType == RIM_TYPEMOUSE && !(mouse.usFlags & MOUSE_MOVE_ABSOLUTE) &&
            (mouse.lLastX || mouse.lLastY))
        {
            auto event = Event(EWindowEvent::RawMotion);
            event.DeltaX = mouse.lLastX;
            event.DeltaY = mouse.lLastY;
            Events.Push(std::move(event));
        }
        break; // DefWindowProc must perform foreground raw input cleanup.
    }

    case WM_POINTERENTER: case WM_POINTERLEAVE:
    case WM_POINTERDOWN: case WM_POINTERUPDATE:
    case WM_POINTERUP: case WM_POINTERCAPTURECHANGED:
        if (PointerMessage(message, GET_POINTERID_WPARAM(wp)))
            return 0;
        break;
    case WM_DROPFILES:
    {
        const auto drop = reinterpret_cast<HDROP>(wp);
        const std::unique_ptr<std::remove_pointer_t<HDROP>, decltype(&::DragFinish)> finish(drop, ::DragFinish);
        const UINT count = ::DragQueryFileW(drop, UINT_MAX, nullptr, 0);
        auto event = Event(EWindowEvent::FilesDropped);
        for (UINT i = 0; i < count; ++i)
        {
            const UINT length = ::DragQueryFileW(drop, i, nullptr, 0);
            if (!length || length == UINT_MAX)
            {
                Events.Resync();
                return 0;
            }
            std::wstring path(static_cast<std::size_t>(length) + 1, L'\0');
            if (::DragQueryFileW(drop, i, path.data(), length + 1) != length)
            {
                Events.Resync();
                return 0;
            }
            path.resize(length);
            event.Paths.emplace_back(std::move(path));
        }
        if (count)
            Events.Push(std::move(event));
        return 0;
    }
    }
    return ::DefWindowProcW(hwnd, message, wp, lp);
}

LRESULT CALLBACK WindowProc(HWND hwnd, UINT message, WPARAM wp, LPARAM lp) noexcept
{
    auto* window = reinterpret_cast<FWindow*>(::GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (message == WM_NCCREATE)
    {
        auto* create = reinterpret_cast<CREATESTRUCTW*>(lp);
        window = static_cast<FWindow*>(create->lpCreateParams);
        if (!window)
            return FALSE;
        ::SetLastError(ERROR_SUCCESS);
        if (!::SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(window)) && ::GetLastError())
            return FALSE;
        window->Hwnd = hwnd;
    }
    if (message == WM_NCDESTROY && window)
    {
        ::SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
        window->Hwnd = nullptr;
        window = nullptr;
    }
    if (!window)
        return ::DefWindowProcW(hwnd, message, wp, lp);
    try { return window->Message(message, wp, lp); }
    catch (...)
    {
        window->Events.Resync();
        return message == WM_NCCREATE ? FALSE : 0;
    }
}

class FWindowsDriver final : public FWindowDriver
{
    FWindowEvents& Events;
    HANDLE WakeEvent = nullptr;
    HINSTANCE Instance = ::GetModuleHandleW(nullptr);
    ATOM WindowClass = 0;
    std::map<FWindowId, FWindow> Windows; // stable addresses through WM_NCDESTROY

    FWindow* Find(FWindowId id, std::error_code& ec)
    {
        const auto it = Windows.find(id);
        if (it != Windows.end() && it->second.Hwnd)
            return &it->second;
        Fail(ec, std::errc::no_such_file_or_directory);
        return nullptr;
    }

    bool Register(std::error_code& ec)
    {
        WNDCLASSEXW cls{};
        cls.cbSize = sizeof(cls);
        cls.style = CS_OWNDC;
        cls.lpfnWndProc = WindowProc;
        cls.hInstance = Instance;
        cls.hCursor = ::LoadCursorW(nullptr, MAKEINTRESOURCEW(32512));
        cls.lpszClassName = ClassName;
        WindowClass = ::RegisterClassExW(&cls);
        return WindowClass || SystemFailure(ec);
    }

public:
    explicit FWindowsDriver(FWindowEvents& events) : Events(events) {}

    ~FWindowsDriver() override
    {
        for (auto& [id, window] : Windows)
        {
            if (window.Hwnd && !::DestroyWindow(window.Hwnd))
            {
                window.LosePointer();
                ReportFatal("Failed to destroy a Windows HAL window on its owner thread");
            }
        }
        // A surviving class would keep a native callback into the Core image.
        if (WindowClass && !::UnregisterClassW(ClassName, Instance))
            ReportFatal("Windows HAL window procedure is still registered");
        if (WakeEvent)
            ::CloseHandle(WakeEvent);
    }

    bool Start(std::error_code& ec)
    {
        WakeEvent = ::CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (!WakeEvent)
            return SystemFailure(ec);
        // Ensure even a windowless source has a message queue before its first wait.
        MSG ignored{};
        ::PeekMessageW(&ignored, nullptr, WM_USER, WM_USER, PM_NOREMOVE);
        return true;
    }

    bool Create(FWindowId id, const FWindowDesc& desc, std::error_code& ec) override
    {
        const auto title = ToWide(desc.Title, ec);
        if (ec || (!WindowClass && !Register(ec)))
            return false;
        const FDpiScope dpi;
        const DWORD style = desc.Resizable ? WS_OVERLAPPEDWINDOW :
            (WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX);
        constexpr DWORD extended = WS_EX_APPWINDOW | WS_EX_ACCEPTFILES;
        SIZE outer{};
        if (!OuterSize(desc.Width, desc.Height, style, extended, USER_DEFAULT_SCREEN_DPI, outer))
            return SystemFailure(ec);

        auto& window = Windows.try_emplace(id, id, Events).first->second;
        const auto hwnd = ::CreateWindowExW(extended, ClassName, title.c_str(), style,
            CW_USEDEFAULT, CW_USEDEFAULT, outer.cx, outer.cy, nullptr, nullptr, Instance, &window);
        if (!hwnd)
        {
            SystemFailure(ec);
            Windows.erase(id);
            return false;
        }
        // The window manager chooses the initial monitor. Correct the client
        // size at its actual DPI before publishing the first event.
        auto created = window.Event(EWindowEvent::Created);
        if (!SetSize(id, desc.Width, desc.Height, ec) || !window.Metrics(created.Metrics))
        {
            if (!ec)
                SystemFailure(ec);
            if (::DestroyWindow(hwnd))
                Windows.erase(id);
            return false;
        }
        // Only explicit editing sessions attach this thread's default IME.
        ::ImmAssociateContext(hwnd, nullptr);
        window.Published = true;
        Events.Push(std::move(created));
        if (desc.Visible)
        {
            ::ShowWindow(hwnd, SW_SHOW);
            ::UpdateWindow(hwnd);
        }
        return true;
    }

    bool Destroy(FWindowId id, std::error_code& ec) override
    {
        const auto* window = Find(id, ec);
        if (!window)
            return false;
        if (!::DestroyWindow(window->Hwnd))
            return SystemFailure(ec);
        Windows.erase(id);
        return true;
    }

    bool SetTitle(FWindowId id, std::string_view title, std::error_code& ec) override
    {
        const auto* window = Find(id, ec);
        if (!window)
            return false;
        const auto wide = ToWide(title, ec);
        return !ec && (::SetWindowTextW(window->Hwnd, wide.c_str()) || SystemFailure(ec));
    }

    bool SetSize(FWindowId id, int width, int height, std::error_code& ec) override
    {
        const auto* window = Find(id, ec);
        if (!window)
            return false;
        if (window->Fullscreen)
            return Fail(ec, std::errc::device_or_resource_busy);
        const FDpiScope dpi;
        const auto hwnd = window->Hwnd;
        const auto style = static_cast<DWORD>(::GetWindowLongPtrW(hwnd, GWL_STYLE));
        const auto extended = static_cast<DWORD>(::GetWindowLongPtrW(hwnd, GWL_EXSTYLE));
        SIZE outer{};
        if (!OuterSize(width, height, style, extended, WindowDpi(hwnd), outer) ||
            !::SetWindowPos(hwnd, nullptr, 0, 0, outer.cx, outer.cy,
                            SWP_NOACTIVATE | SWP_NOMOVE | SWP_NOZORDER))
            return SystemFailure(ec);
        return true;
    }

    bool GetDisplays(std::vector<FDisplayInfo>& out, std::error_code& ec) override
    {
        const FDpiScope dpi;
        const auto shcore = ::LoadLibraryExW(L"shcore.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        FMonitorList list{out, ec};
        if (shcore)
            list.GetDpi = std::bit_cast<decltype(list.GetDpi)>(::GetProcAddress(shcore, "GetDpiForMonitor"));
        const bool ok = ::EnumDisplayMonitors(nullptr, nullptr, FMonitorList::Collect,
                                               reinterpret_cast<LPARAM>(&list)) != FALSE;
        if (!ok && !ec)
            SystemFailure(ec);
        if (shcore)
            ::FreeLibrary(shcore);
        return ok && !ec;
    }

    bool SetPosition(FWindowId id, int x, int y, std::error_code& ec) override
    {
        const auto* window = Find(id, ec);
        if (!window)
            return false;
        if (window->Fullscreen)
            return Fail(ec, std::errc::device_or_resource_busy);
        const FDpiScope dpi;
        return ::SetWindowPos(window->Hwnd, nullptr, x, y, 0, 0,
                              SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE) || SystemFailure(ec);
    }

    bool SetVisible(FWindowId id, bool visible, std::error_code& ec) override
    {
        auto* window = Find(id, ec);
        if (!window)
            return false;
        if (!::SetWindowPos(window->Hwnd, nullptr, 0, 0, 0, 0,
                SWP_NOACTIVATE | SWP_NOSIZE | SWP_NOMOVE | SWP_NOZORDER |
                (visible ? SWP_SHOWWINDOW : SWP_HIDEWINDOW)))
            return SystemFailure(ec);
        if (!visible)
            window->SetFocusState(false);
        return true;
    }

    bool SetFullscreen(FWindowId id, bool fullscreen, std::error_code& ec) override
    {
        auto* window = Find(id, ec);
        const FDpiScope dpi;
        return window && window->ChangeFullscreen(fullscreen, ec);
    }

    bool SetTextInput(FWindowId id, const FTextInputState* state, std::error_code& ec) override
    {
        auto* window = Find(id, ec);
        const FDpiScope dpi;
        return window && window->UpdateInput(state, ec);
    }

    bool SetCursorOptions(FWindowId id, FCursorOptions options, std::error_code& ec) override
    {
        auto* window = Find(id, ec);
        const FDpiScope dpi;
        return window && window->ApplyPointer(options, ec);
    }

    bool GetMetrics(FWindowId id, FWindowMetrics& out, std::error_code& ec) override
    {
        const auto* window = Find(id, ec);
        const FDpiScope dpi;
        return window && (window->Metrics(out) || SystemFailure(ec));
    }

    bool WithWindow(FWindowId id, const FWindowVisitor& visitor, std::error_code& ec) override
    {
        const auto* window = Find(id, ec);
        if (!window)
            return false;
        visitor({EWindowPlatform::Windows, window->Hwnd, Instance, nullptr, id});
        return true;
    }

    bool AcquireSurface(FWindowId id, FWindowSurface& out, std::error_code& ec) override
    {
        const auto* window = Find(id, ec);
        if (!window)
            return false;
        const FDpiScope dpi;
        FWindowMetrics metrics;
        if (!window->Metrics(metrics))
            return SystemFailure(ec);
        const FNativeWindow native{EWindowPlatform::Windows, window->Hwnd, Instance, nullptr, id};
        return Events.Surfaces.Acquire(id, native, metrics, ::IsWindowVisible(window->Hwnd) != FALSE,
                                      ::IsIconic(window->Hwnd) != FALSE, false, out, ec);
    }

    bool Pump(std::chrono::milliseconds timeout, std::error_code& ec) override
    {
        const auto result = ::MsgWaitForMultipleObjectsEx(1, &WakeEvent,
            static_cast<DWORD>(timeout.count()), QS_ALLINPUT, MWMO_INPUTAVAILABLE);
        if (result == WAIT_FAILED)
            return SystemFailure(ec);

        // Dispatch in the native thread's order, including other HWNDs on this
        // thread. Only our window procedure publishes HAL events. Bound each pass
        // so a steady stream of input cannot starve the owner.
        MSG message{};
        for (unsigned i = 0; i < 1024 && ::PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE); ++i)
        {
            if (message.message == WM_QUIT)
            {
                FWindowEvent event;
                event.Type = EWindowEvent::Quit;
                Events.Push(std::move(event));
                break;
            }
            ::TranslateMessage(&message);
            ::DispatchMessageW(&message);
        }
        return true;
    }

    bool Wake(std::error_code& ec) noexcept override
    {
        return ::SetEvent(WakeEvent) || SystemFailure(ec);
    }
};
} // namespace

std::unique_ptr<FWindowDriver> OpenWindowDriver(FWindowEvents& events, std::error_code& ec)
{
    auto driver = std::make_unique<FWindowsDriver>(events);
    if (!driver->Start(ec))
        return {};
    return driver;
}
} // namespace Maho::HAL::Detail
