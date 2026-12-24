#include "../WindowInternal.h"
#include "../NativeError.h"

#include <X11/Xatom.h>
#include <X11/XKBlib.h>
#include <X11/Xutil.h>
#include <X11/extensions/XInput2.h>
#include <X11/extensions/Xrandr.h>
#include <poll.h>
#include <sys/eventfd.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <bitset>
#include <charconv>
#include <climits>
#include <cstring>
#include <map>
#include <utility>

#include "XTextInput.h"
#include "XPointerInput.h"

namespace Maho::HAL::Detail
{
namespace
{
using namespace std::chrono;

// XKB key names identify positions independently of the active symbol layout.
// Text, including input method commits, travels through the XIC separately.
EKey PhysicalKey(std::string_view name) noexcept
{
    static constexpr std::pair<std::string_view, EKey> keys[] = {
        {"ESC", EKey::Escape}, {"TLDE", EKey::Grave}, {"BKSP", EKey::Backspace},
        {"TAB", EKey::Tab}, {"RTRN", EKey::Enter}, {"CAPS", EKey::CapsLock},
        {"BKSL", EKey::Backslash}, {"LSGT", EKey::NonUSBackslash}, {"SPCE", EKey::Space},
        {"LFSH", EKey::LeftShift}, {"RTSH", EKey::RightShift},
        {"LCTL", EKey::LeftControl}, {"RCTL", EKey::RightControl},
        {"LALT", EKey::LeftAlt}, {"RALT", EKey::RightAlt},
        {"LWIN", EKey::LeftMeta}, {"RWIN", EKey::RightMeta},
        {"MENU", EKey::Menu}, {"COMP", EKey::Menu}, {"PRSC", EKey::PrintScreen},
        {"SCLK", EKey::ScrollLock}, {"PAUS", EKey::Pause}, {"INS", EKey::Insert},
        {"HOME", EKey::Home}, {"PGUP", EKey::PageUp}, {"DELE", EKey::Delete},
        {"END", EKey::End}, {"PGDN", EKey::PageDown}, {"RGHT", EKey::Right},
        {"LEFT", EKey::Left}, {"DOWN", EKey::Down}, {"UP", EKey::Up},
        {"NMLK", EKey::NumLock}, {"KPDV", EKey::KeypadDivide}, {"KPMU", EKey::KeypadMultiply},
        {"KPSU", EKey::KeypadMinus}, {"KPAD", EKey::KeypadPlus}, {"KPEN", EKey::KeypadEnter},
        {"KP0", EKey::Keypad0}, {"KPDL", EKey::KeypadPeriod},
        {"AE11", EKey::Minus}, {"AE12", EKey::Equal}, {"AD11", EKey::LeftBracket},
        {"AD12", EKey::RightBracket}, {"AC10", EKey::Semicolon}, {"AC11", EKey::Apostrophe},
        {"AB08", EKey::Comma}, {"AB09", EKey::Period}, {"AB10", EKey::Slash},
    };
    for (const auto& [id, key] : keys)
        if (name == id)
            return key;
    if (name.size() == 3 && name.starts_with("KP") && name[2] >= '1' && name[2] <= '9')
        return static_cast<EKey>(static_cast<int>(EKey::Keypad1) + (name[2] - '1'));
    if (name.size() != 4)
        return EKey::Unknown;
    unsigned index = 0;
    const auto [end, status] = std::from_chars(name.data() + 2, name.data() + 4, index);
    if (status != std::errc{} || end != name.data() + 4 || !index)
        return EKey::Unknown;
    --index;
    if (name.starts_with("FK") && index < 12)
        return static_cast<EKey>(static_cast<unsigned>(EKey::F1) + index);
    if (name.starts_with("AE") && index < 10)
        return static_cast<EKey>(static_cast<unsigned>(EKey::Digit1) + index);
    std::string_view row;
    if (name.starts_with("AD")) row = "QWERTYUIOP";
    if (name.starts_with("AC")) row = "ASDFGHJKL";
    if (name.starts_with("AB")) row = "ZXCVBNM";
    return index < row.size() ? static_cast<EKey>(static_cast<int>(EKey::A) + (row[index] - 'A'))
                              : EKey::Unknown;
}

EMouseButton MouseButton(unsigned button) noexcept
{
    switch (button)
    {
    case Button1: return EMouseButton::Left;
    case Button2: return EMouseButton::Middle;
    case Button3: return EMouseButton::Right;
    case 8: return EMouseButton::Extra1;
    case 9: return EMouseButton::Extra2;
    default: return EMouseButton::Unknown;
    }
}

// Accept only local, absolute file URIs. Decode URI escapes after splitting
// lines, so a filename containing an escaped newline remains a single path.
void ReadUris(std::string_view text, std::vector<std::filesystem::path>& paths)
{
    while (!text.empty())
    {
        const auto end = text.find_first_of("\r\n");
        auto uri = text.substr(0, end);
        text = end == text.npos ? std::string_view{} : text.substr(end + 1);
        if (!uri.starts_with("file:"))
            continue;
        uri.remove_prefix(5);
        if (uri.starts_with("//"))
        {
            uri.remove_prefix(2);
            if (uri.starts_with("localhost/"))
                uri.remove_prefix(9);
        }
        if (!uri.starts_with('/') || uri.find_first_of("?#") != uri.npos)
            continue;
        std::string path;
        path.reserve(uri.size());
        while (!uri.empty())
        {
            char ch = uri.front();
            uri.remove_prefix(1);
            if (ch == '%')
            {
                unsigned byte = 0;
                if (uri.size() < 2 || std::from_chars(uri.data(), uri.data() + 2, byte, 16).ptr != uri.data() + 2)
                {
                    path.clear();
                    break;
                }
                ch = static_cast<char>(byte);
                uri.remove_prefix(2);
            }
            if (!ch)
            {
                path.clear();
                break;
            }
            path.push_back(ch);
        }
        if (!path.empty())
            paths.emplace_back(std::move(path));
    }
}

struct FAtoms
{
    Atom Protocols, Delete, Name, Utf8, Aware, Enter, Position, Leave, Drop,
         TypeList, StatusReply, Selection, Finished, Copy, Uris, Payload, Incremental,
         Supported, State, Fullscreen, Desktop, WorkArea, WmState, Hidden;
};

struct FTransfer
{
    ::Window Source = None;
    Time Timestamp = CurrentTime;
    int Version = 0;
    bool Accept = false, Requested = false, Incremental = false;
    std::string Bytes;
};

struct FXWindow
{
    FWindowId Id = 0;
    FWindowMetrics Metrics{};
    ::Window Handle = None;
    bool Resizable = true;
    FXTextInput TextInput;
    FXContacts Contacts;
    std::bitset<256> Pressed; // Detect autorepeat, reset on focus loss.
    FTransfer Transfer;
};

// Xlib otherwise terminates the process on a protocol error (e.g. the drop
// source disappearing before our reply). Scope trapping to checked requests,
// flush their replies before restoring the handler, and pass other displays
// through. Keep other users of this Display out of the trap while the owner
// issues and checks its requests. Release it before lending a native target.
class FXRequest
{
public:
    explicit FXRequest(Display* display) : Connection(display)
    {
        XLockDisplay(Connection);
        Active = this;
        Previous.store(XSetErrorHandler(&Handle));
    }
    FXRequest(Display* display, FSurfaceRegistry& surfaces, const FXWindow& window) : FXRequest(display)
    {
        Surfaces = &surfaces;
        Target = window.Handle;
        Id = window.Id;
    }
    ~FXRequest()
    {
        if (Active == this)
            Finish();
    }
    bool Finish()
    {
        XSync(Connection, False);
        // The handler is process-wide. A different Display may already be
        // entering Handle when we restore the previous callback. Keep its
        // forwarding address valid through the window source's lifetime.
        XSetErrorHandler(Previous.load());
        Active = nullptr;
        XUnlockDisplay(Connection);
        // DestroyNotify can still be pending. Only the watched window's
        // own protocol error is proof of loss, never a drag source's error.
        if (TargetLost)
            Surfaces->Lost(Id);
        return !Failed;
    }
    static void Detach() noexcept { Previous.store(nullptr); }
private:
    static int Handle(Display* display, XErrorEvent* error) noexcept
    {
        if (Active && display == Active->Connection)
        {
            Active->Failed = true;
            if (Active->Surfaces && error->resourceid == Active->Target &&
                (error->error_code == BadWindow || error->error_code == BadDrawable))
                Active->TargetLost = true;
            return 0;
        }
        auto previous = Previous.load();
        return previous ? previous(display, error) : 0;
    }
    inline static thread_local FXRequest* Active = nullptr;
    inline static std::atomic<XErrorHandler> Previous{};
    Display* Connection;
    FSurfaceRegistry* Surfaces = nullptr;
    ::Window Target = None;
    FWindowId Id = 0;
    bool Failed = false, TargetLost = false;
};

// Only the owner drives the window and consumes events. Graphics presentation
// may share the connection. Wake writes an eventfd without taking its lock.
class FXDriver final : public FWindowDriver
{
public:
    explicit FXDriver(FWindowEvents& events) : Events(events) {}
    ~FXDriver() override;
    bool Open(std::error_code& ec);
    bool Create(FWindowId id, const FWindowDesc& desc, std::error_code& ec) override;
    bool Destroy(FWindowId id, std::error_code& ec) override;
    bool SetTitle(FWindowId id, std::string_view title, std::error_code& ec) override;
    bool SetSize(FWindowId id, int width, int height, std::error_code& ec) override;
    bool GetDisplays(std::vector<FDisplayInfo>& out, std::error_code& ec) override;
    bool SetPosition(FWindowId id, int x, int y, std::error_code& ec) override;
    bool SetVisible(FWindowId id, bool visible, std::error_code& ec) override;
    bool SetFullscreen(FWindowId id, bool fullscreen, std::error_code& ec) override;
    bool SetTextInput(FWindowId id, const FTextInputState* state, std::error_code& ec) override;
    bool SetCursorOptions(FWindowId id, FCursorOptions options, std::error_code& ec) override;
    bool GetMetrics(FWindowId id, FWindowMetrics& out, std::error_code& ec) override;
    bool WithWindow(FWindowId id, const FWindowVisitor& visitor, std::error_code& ec) override;
    bool AcquireSurface(FWindowId id, FWindowSurface& out, std::error_code& ec) override;
    bool Pump(milliseconds timeout, std::error_code& ec) override;
    bool Wake(std::error_code& ec) noexcept override;

private:
    FXWindow* Find(FWindowId id, std::error_code& ec);
    bool ReadSurface(const FXWindow& window, FWindowSurface* out, std::error_code& ec);
    void RefreshSurface(const FXWindow& window);
    void UpdateKeys();
    void SetHints(::Window window, int width, int height);
    void ReleaseCursor(FXWindow& window, bool notify);
    bool SelectMotion(bool enable);
    void Remove(FXWindow& window, bool alreadyDestroyed);
    void Dispatch(XEvent& input);
    void Key(FXWindow& window, XKeyEvent& key, bool filtered);
    void Text(const FXWindow& window, std::string_view bytes, ETextSource source);
    void DispatchDevice(const XGenericEventCookie& cookie);
    std::vector<unsigned long> Property(::Window window, Atom atom, Atom type);
    void HandleDrop(FXWindow& window, const XClientMessageEvent& message);
    void ReadDrop(FXWindow& window);
    void EndDrop(FXWindow& window, bool success);
    void Reply(const FXWindow& window, Atom message, bool accept);

    FWindowEvents& Events;
    Display* Connection = nullptr;
    bool ThreadSupport = false;
    int WakeFd = -1, XiOpcode = 0;
    int RandrEvent = -1, RandrVersion = 0;
    FXPointerInput Pointers;
    XIM InputMethod = nullptr;
    Cursor Invisible = None;
    FAtoms Atoms{};
    std::map<::Window, FXWindow> Windows;
    std::array<EKey, 256> Keys{};
    bool DetectRepeat = false;
    ::Window CursorOwner = None;
    unsigned long CursorSerial = 0;
    FCursorOptions Options{};
};

FXDriver::~FXDriver()
{
    if (WakeFd >= 0)
        ::close(WakeFd);
    if (Connection)
    {
        while (!Windows.empty())
            Remove(Windows.begin()->second, false);
        if (InputMethod)
            XCloseIM(InputMethod);
        if (Invisible)
            XFreeCursor(Connection, Invisible);
        XCloseDisplay(Connection);
        FXRequest::Detach();
    }
}

bool FXDriver::Open(std::error_code& ec)
{
    // Must precede the first Xlib operation, including XOpenDisplay. A
    // single-threaded Xlib can still serve ordinary window and input calls.
    static const bool threaded = XInitThreads() != 0;
    ThreadSupport = threaded;
    Connection = XOpenDisplay(nullptr);
    if (!Connection)
        return Fail(ec, std::errc::no_such_device);
    WakeFd = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (WakeFd < 0)
    {
        ec = LastError();
        return false;
    }
    auto atom = [this](const char* name) { return XInternAtom(Connection, name, False); };
    Atoms = {atom("WM_PROTOCOLS"), atom("WM_DELETE_WINDOW"), atom("_NET_WM_NAME"), atom("UTF8_STRING"),
             atom("XdndAware"), atom("XdndEnter"), atom("XdndPosition"), atom("XdndLeave"),
             atom("XdndDrop"), atom("XdndTypeList"), atom("XdndStatus"), atom("XdndSelection"),
             atom("XdndFinished"), atom("XdndActionCopy"), atom("text/uri-list"), atom("_MAHO_DROP"),
             atom("INCR"), atom("_NET_SUPPORTED"), atom("_NET_WM_STATE"),
             atom("_NET_WM_STATE_FULLSCREEN"), atom("_NET_CURRENT_DESKTOP"), atom("_NET_WORKAREA"),
             atom("WM_STATE"), atom("_NET_WM_STATE_HIDDEN")};
    int event = 0, error = 0, major = 0, minor = 0;
    const auto root = DefaultRootWindow(Connection);
    if (XRRQueryExtension(Connection, &event, &error) && XRRQueryVersion(Connection, &major, &minor))
    {
        RandrVersion = major * 100 + minor;
        RandrEvent = event;
        int mask = RRScreenChangeNotifyMask;
        if (RandrVersion >= 102) mask |= RRCrtcChangeNotifyMask | RROutputChangeNotifyMask;
        if (RandrVersion >= 104) mask |= RRResourceChangeNotifyMask;
        XRRSelectInput(Connection, root, mask);
    }
    XSelectInput(Connection, root, PropertyChangeMask);
    major = 2;
    minor = 2;
    FXRequest probe(Connection);
    const bool xi2 = XQueryExtension(Connection, "XInputExtension", &XiOpcode, &event, &error) &&
                     XIQueryVersion(Connection, &major, &minor) == Success && major >= 2;
    if (!probe.Finish() || !xi2)
        XiOpcode = 0;
    if (XiOpcode)
    {
        FXRequest devices(Connection);
        const bool ready = Pointers.Open(Connection, minor);
        if (!devices.Finish() || !ready)
            XiOpcode = 0;
    }
    Bool supported = False;
    DetectRepeat = XkbSetDetectableAutoRepeat(Connection, True, &supported) && supported;
    UpdateKeys();
    if (XSupportsLocale() && (XSetLocaleModifiers(nullptr) || XSetLocaleModifiers("")))
        InputMethod = XOpenIM(Connection, nullptr, nullptr, nullptr);
    return true;
}

void FXDriver::UpdateKeys()
{
    XkbDescPtr map = XkbGetMap(Connection, XkbAllClientInfoMask, XkbUseCoreKbd);
    if (!map)
        return;
    if (XkbGetNames(Connection, XkbKeyNamesMask, map) == Success && map->names && map->names->keys)
    {
        Keys.fill(EKey::Unknown);
        for (int i = map->min_key_code; i <= map->max_key_code; ++i)
        {
            const char* name = map->names->keys[i].name;
            Keys[i] = PhysicalKey({name, ::strnlen(name, XkbKeyNameLength)});
        }
    }
    XkbFreeKeyboard(map, XkbAllComponentsMask, True);
}

FXWindow* FXDriver::Find(FWindowId id, std::error_code& ec)
{
    for (auto& entry : Windows)
        if (entry.second.Id == id)
            return &entry.second;
    Fail(ec, std::errc::no_such_file_or_directory);
    return nullptr;
}

void FXDriver::SetHints(::Window window, int width, int height)
{
    XSizeHints hints{};
    hints.flags = PMinSize | PMaxSize;
    hints.min_width = hints.max_width = width;
    hints.min_height = hints.max_height = height;
    XSetWMNormalHints(Connection, window, &hints);
}

bool FXDriver::Create(FWindowId id, const FWindowDesc& desc, std::error_code& ec)
{
    FXRequest create(Connection);
    const auto handle = XCreateSimpleWindow(Connection, DefaultRootWindow(Connection), 0, 0,
                                           desc.Width, desc.Height, 0, 0, 0);
    if (!create.Finish() || !handle)
        return Fail(ec, std::errc::io_error);

    FXWindow* window = nullptr;
    try
    {
        window = &Windows.try_emplace(handle).first->second;
    }
    catch (...)
    {
        XDestroyWindow(Connection, handle);
        throw;
    }
    window->Handle = handle;
    window->Id = id;
    window->Resizable = desc.Resizable;
    window->Metrics = {desc.Width, desc.Height, desc.Width, desc.Height, 1, false, id};

    FXRequest setup(Connection);
    const long filter = window->TextInput.Open(InputMethod, Events, id, handle);
    const bool pointers = !XiOpcode || Pointers.Select(Connection, handle);
    XSelectInput(Connection, handle, StructureNotifyMask | FocusChangeMask | KeyPressMask |
        KeyReleaseMask | PointerMotionMask | ButtonPressMask | ButtonReleaseMask |
        EnterWindowMask | LeaveWindowMask | PropertyChangeMask | filter);
    const bool protocols = XSetWMProtocols(Connection, handle, &Atoms.Delete, 1);
    const unsigned long version = 5;
    XChangeProperty(Connection, handle, Atoms.Aware, XA_ATOM, 32, PropModeReplace,
                    reinterpret_cast<const unsigned char*>(&version), 1);
    if (!desc.Resizable)
        SetHints(handle, desc.Width, desc.Height);
    if (!setup.Finish() || !pointers || !protocols || !SetTitle(id, desc.Title, ec))
    {
        window->TextInput.Close();
        XDestroyWindow(Connection, handle);
        Windows.erase(handle);
        return ec ? false : Fail(ec, std::errc::io_error);
    }
    if (desc.Visible)
        XMapWindow(Connection, handle);
    XFlush(Connection);
    FWindowEvent event{};
    event.Type = EWindowEvent::Created;
    event.Window = id;
    event.Metrics = window->Metrics;
    Events.Push(std::move(event));
    return true;
}

void FXDriver::Remove(FXWindow& window, bool alreadyDestroyed)
{
    EndDrop(window, false);
    ReleaseCursor(window, true);
    CancelContacts(Events, window.Id, window.Contacts);
    FXRequest remove(Connection);
    window.TextInput.Close();
    if (!alreadyDestroyed)
        XDestroyWindow(Connection, window.Handle);
    remove.Finish();
    const auto id = window.Id;
    const auto handle = window.Handle;
    Windows.erase(handle);
    FWindowEvent event{};
    event.Type = EWindowEvent::Destroyed;
    event.Window = id;
    Events.Push(std::move(event));
}

bool FXDriver::Destroy(FWindowId id, std::error_code& ec)
{
    auto* window = Find(id, ec);
    if (!window)
        return false;
    Remove(*window, false);
    return true;
}

bool FXDriver::SetTitle(FWindowId id, std::string_view title, std::error_code& ec)
{
    auto* window = Find(id, ec);
    if (!window)
        return false;
    // Both properties carry the exact UTF-8 bytes. No LC_CTYPE conversion.
    if (title.size() > static_cast<std::size_t>(XMaxRequestSize(Connection) - 6) * 4)
        return Fail(ec, std::errc::value_too_large);
    FXRequest request(Connection, Events.Surfaces, *window);
    for (Atom atom : {Atoms.Name, static_cast<Atom>(XA_WM_NAME)})
        XChangeProperty(Connection, window->Handle, atom, Atoms.Utf8, 8, PropModeReplace,
                        reinterpret_cast<const unsigned char*>(title.data()), static_cast<int>(title.size()));
    return request.Finish() || Fail(ec, std::errc::io_error);
}

bool FXDriver::SetSize(FWindowId id, int width, int height, std::error_code& ec)
{
    auto* window = Find(id, ec);
    if (!window)
        return false;
    FXRequest request(Connection, Events.Surfaces, *window);
    if (!window->Resizable)
        SetHints(window->Handle, width, height);
    XResizeWindow(Connection, window->Handle, width, height);
    if (!request.Finish()) return Fail(ec, std::errc::io_error);
    RefreshSurface(*window);
    return true;
}

std::vector<unsigned long> FXDriver::Property(::Window window, Atom atom, Atom type)
{
    Atom actual = None;
    int format = 0;
    unsigned long count = 0, more = 0;
    unsigned char* data = nullptr;
    const int status = XGetWindowProperty(Connection, window, atom, 0, 4096, False, type,
                                          &actual, &format, &count, &more, &data);
    std::unique_ptr<unsigned char, decltype(&XFree)> owner(data, XFree);
    if (status != Success || actual != type || format != 32 || more || !data)
        return {};
    const auto* values = reinterpret_cast<const unsigned long*>(data);
    return {values, values + count};
}

bool FXDriver::GetDisplays(std::vector<FDisplayInfo>& out, std::error_code& ec)
{
    FXRequest query(Connection);
    const auto root = DefaultRootWindow(Connection);
    std::vector<FDisplayInfo> displays;
    // The current desktop's EWMH work area is a single rectangle covering
    // all monitors. Clip it in root coordinates, not in millimetres or DPI.
    const auto desktop = Property(root, Atoms.Desktop, XA_CARDINAL);
    const auto areas = Property(root, Atoms.WorkArea, XA_CARDINAL);
    const auto index = desktop.empty() ? 0 : desktop.front();
    auto add = [&](std::string name, FWindowRect bounds, bool primary)
    {
        if (bounds.Width <= 0 || bounds.Height <= 0)
            return;
        FWindowRect work = bounds;
        if (index < areas.size() / 4)
        {
            const auto* a = areas.data() + index * 4;
            const long long left = static_cast<std::int32_t>(a[0]), top = static_cast<std::int32_t>(a[1]);
            const auto x = std::max<long long>(bounds.X, left), y = std::max<long long>(bounds.Y, top);
            const auto right = std::min<long long>(bounds.X + bounds.Width, left + static_cast<std::uint32_t>(a[2]));
            const auto bottom = std::min<long long>(bounds.Y + bounds.Height, top + static_cast<std::uint32_t>(a[3]));
            if (right > x && bottom > y)
                work = {int(x), int(y), int(right - x), int(bottom - y)};
        }
        // X11 client and root coordinates are both device pixels.
        displays.push_back({std::move(name), bounds, work, 1, primary});
    };
    if (RandrVersion >= 105)
    {
        int count = 0;
        std::unique_ptr<XRRMonitorInfo, decltype(&XRRFreeMonitors)> monitors(
            XRRGetMonitors(Connection, root, True, &count), XRRFreeMonitors);
        for (int i = 0; monitors && i < count; ++i)
        {
            const auto& m = monitors.get()[i];
            std::unique_ptr<char, decltype(&XFree)> name(m.name ? XGetAtomName(Connection, m.name) : nullptr, XFree);
            add(name ? name.get() : "X11", {m.x, m.y, m.width, m.height}, m.primary);
        }
    }
    if (displays.empty() && RandrVersion >= 102)
    {
        // Older servers expose connected outputs rather than logical monitors.
        const auto primary = RandrVersion >= 103 ? XRRGetOutputPrimary(Connection, root) : None;
        std::unique_ptr<XRRScreenResources, decltype(&XRRFreeScreenResources)> resources(
            XRRGetScreenResources(Connection, root), XRRFreeScreenResources);
        for (int i = 0; resources && i < resources->noutput; ++i)
        {
            const auto id = resources->outputs[i];
            std::unique_ptr<XRROutputInfo, decltype(&XRRFreeOutputInfo)> output(
                XRRGetOutputInfo(Connection, resources.get(), id), XRRFreeOutputInfo);
            if (!output || output->connection != RR_Connected || !output->crtc)
                continue;
            std::unique_ptr<XRRCrtcInfo, decltype(&XRRFreeCrtcInfo)> crtc(
                XRRGetCrtcInfo(Connection, resources.get(), output->crtc), XRRFreeCrtcInfo);
            if (crtc)
                add({output->name, static_cast<std::size_t>(output->nameLen)},
                    {crtc->x, crtc->y, int(crtc->width), int(crtc->height)}, id == primary);
        }
    }
    if (displays.empty())
    {
        XWindowAttributes attr{};
        if (XGetWindowAttributes(Connection, root, &attr))
            add(DisplayString(Connection), {0, 0, attr.width, attr.height}, true);
    }
    if (!query.Finish() || displays.empty())
        return Fail(ec, std::errc::resource_unavailable_try_again);
    if (std::none_of(displays.begin(), displays.end(), [](const auto& d) { return d.Primary; }))
        displays.front().Primary = true;
    out.swap(displays);
    return true;
}

bool FXDriver::SetPosition(FWindowId id, int x, int y, std::error_code& ec)
{
    auto* window = Find(id, ec);
    if (!window) return false;
    if (x < SHRT_MIN || x > SHRT_MAX || y < SHRT_MIN || y > SHRT_MAX)
        return Fail(ec, std::errc::result_out_of_range);
    FXRequest request(Connection, Events.Surfaces, *window);
    XMoveWindow(Connection, window->Handle, x, y);
    return request.Finish() || Fail(ec, std::errc::io_error);
}

bool FXDriver::SetVisible(FWindowId id, bool visible, std::error_code& ec)
{
    auto* window = Find(id, ec);
    if (!window) return false;
    FXRequest request(Connection, Events.Surfaces, *window);
    if (visible)
        XMapRaised(Connection, window->Handle);
    else
        XWithdrawWindow(Connection, window->Handle, DefaultScreen(Connection));
    if (!request.Finish()) return Fail(ec, std::errc::io_error);
    RefreshSurface(*window);
    return true;
}

bool FXDriver::SetFullscreen(FWindowId id, bool fullscreen, std::error_code& ec)
{
    auto* window = Find(id, ec);
    if (!window) return false;
    FXRequest request(Connection, Events.Surfaces, *window);
    const auto root = DefaultRootWindow(Connection);
    const auto supported = Property(root, Atoms.Supported, XA_ATOM);
    if (std::find(supported.begin(), supported.end(), Atoms.Fullscreen) == supported.end())
        return Fail(ec, std::errc::operation_not_supported);
    XWindowAttributes attr{};
    if (!XGetWindowAttributes(Connection, window->Handle, &attr))
        return Fail(ec, std::errc::resource_unavailable_try_again);
    if (attr.map_state == IsUnmapped)
    {
        // A withdrawn window declares its initial state before mapping.
        auto states = Property(window->Handle, Atoms.State, XA_ATOM);
        std::erase(states, Atoms.Fullscreen);
        if (fullscreen) states.push_back(Atoms.Fullscreen);
        XChangeProperty(Connection, window->Handle, Atoms.State, XA_ATOM, 32, PropModeReplace,
                        reinterpret_cast<const unsigned char*>(states.data()), static_cast<int>(states.size()));
    }
    else
    {
        XEvent event{};
        event.xclient.type = ClientMessage;
        event.xclient.window = window->Handle;
        event.xclient.message_type = Atoms.State;
        event.xclient.format = 32;
        event.xclient.data.l[0] = fullscreen ? 1 : 0;
        event.xclient.data.l[1] = static_cast<long>(Atoms.Fullscreen);
        event.xclient.data.l[3] = 1; // application, not a pager
        if (!XSendEvent(Connection, root, False, SubstructureRedirectMask | SubstructureNotifyMask, &event))
            return Fail(ec, std::errc::io_error);
    }
    return request.Finish() || Fail(ec, std::errc::io_error);
}

bool FXDriver::SetTextInput(FWindowId id, const FTextInputState* state, std::error_code& ec)
{
    auto* window = Find(id, ec);
    if (!window) return false;
    FXRequest request(Connection, Events.Surfaces, *window);
    const bool success = window->TextInput.Set(state, window->Metrics.Focused);
    if (!request.Finish()) return Fail(ec, std::errc::io_error);
    return success || Fail(ec, std::errc::operation_not_supported);
}

bool FXDriver::GetMetrics(FWindowId id, FWindowMetrics& out, std::error_code& ec)
{
    auto* window = Find(id, ec);
    if (!window)
        return false;
    FXRequest request(Connection, Events.Surfaces, *window);
    XWindowAttributes attr{};
    if (!XGetWindowAttributes(Connection, window->Handle, &attr) || !request.Finish())
        return Fail(ec, std::errc::resource_unavailable_try_again);
    out = window->Metrics;
    out.Width = out.PixelWidth = attr.width;
    out.Height = out.PixelHeight = attr.height;
    return true;
}

bool FXDriver::WithWindow(FWindowId id, const FWindowVisitor& visitor, std::error_code& ec)
{
    auto* window = Find(id, ec);
    if (!window)
        return false;
    // A native DestroyNotify can already be pending in the X queue, even
    // though the owner has not yet pumped it. Do not lend that stale XID.
    FXRequest request(Connection, Events.Surfaces, *window);
    XWindowAttributes attr{};
    if (!XGetWindowAttributes(Connection, window->Handle, &attr) || !request.Finish())
        return Fail(ec, std::errc::resource_unavailable_try_again);
    visitor({EWindowPlatform::Linux, reinterpret_cast<void*>(static_cast<std::uintptr_t>(window->Handle)),
             Connection, nullptr, window->Metrics.Generation});
    return true;
}

bool FXDriver::AcquireSurface(FWindowId id, FWindowSurface& out, std::error_code& ec)
{
    if (!ThreadSupport)
        return Fail(ec, std::errc::operation_not_supported);
    const auto* window = Find(id, ec);
    return window && ReadSurface(*window, &out, ec);
}

bool FXDriver::ReadSurface(const FXWindow& window, FWindowSurface* out, std::error_code& ec)
{
    // Query the server even if DestroyNotify or ConfigureNotify has not yet
    // reached the pump. Unmapped includes withdrawn and iconified windows.
    FXRequest request(Connection, Events.Surfaces, window);
    XWindowAttributes attr{};
    if (!XGetWindowAttributes(Connection, window.Handle, &attr))
        return Fail(ec, std::errc::resource_unavailable_try_again);
    const auto state = Property(window.Handle, Atoms.WmState, Atoms.WmState);
    bool minimized = !state.empty() && state.front() == IconicState;
    if (state.empty())
    {
        const auto flags = Property(window.Handle, Atoms.State, XA_ATOM);
        minimized = std::find(flags.begin(), flags.end(), Atoms.Hidden) != flags.end();
    }
    if (!request.Finish())
        return Fail(ec, std::errc::resource_unavailable_try_again);

    auto metrics = window.Metrics;
    metrics.Width = metrics.PixelWidth = attr.width;
    metrics.Height = metrics.PixelHeight = attr.height;
    const bool visible = attr.map_state == IsViewable;
    if (out)
    {
        const FNativeWindow native{EWindowPlatform::Linux,
            reinterpret_cast<void*>(static_cast<std::uintptr_t>(window.Handle)), Connection, nullptr, metrics.Generation};
        return Events.Surfaces.Acquire(window.Id, native, metrics, visible, minimized, false, *out, ec);
    }
    Events.Surfaces.Update(window.Id, metrics, visible, minimized, false);
    return true;
}

void FXDriver::RefreshSurface(const FXWindow& window)
{
    if (!Events.Surfaces.Has(window.Id)) return;
    std::error_code ec;
    if (!ReadSurface(window, nullptr, ec)) Events.Resync();
}

bool FXDriver::SelectMotion(bool enable)
{
    unsigned char bits[XIMaskLen(XI_RawMotion)]{};
    if (enable)
        XISetMask(bits, XI_RawMotion);
    XIEventMask mask{XIAllMasterDevices, static_cast<int>(sizeof(bits)), bits};
    return XISelectEvents(Connection, DefaultRootWindow(Connection), &mask, 1) == Success;
}

void FXDriver::ReleaseCursor(FXWindow& window, bool notify)
{
    if (CursorOwner != window.Handle)
        return;
    FXRequest release(Connection, Events.Surfaces, window);
    if (Options.RawMotion)
        SelectMotion(false);
    if (Options.Capture || Options.Confine)
        XUngrabPointer(Connection, CurrentTime);
    if (!Options.Visible)
        XUndefineCursor(Connection, window.Handle);
    if (notify && (Options.Capture || Options.Confine))
    {
        FWindowEvent event{};
        event.Type = EWindowEvent::CaptureLost;
        event.Window = window.Id;
        Events.Push(std::move(event));
    }
    CursorOwner = None;
    Options = {};
}

bool FXDriver::SetCursorOptions(FWindowId id, FCursorOptions options, std::error_code& ec)
{
    auto* window = Find(id, ec);
    if (!window)
        return false;
    const auto handle = window->Handle;
    const bool grab = options.Capture || options.Confine;
    if (!grab && !options.RawMotion && options.Visible)
    {
        ReleaseCursor(*window, false);
        return true;
    }
    if (options.RawMotion && !XiOpcode)
        return Fail(ec, std::errc::operation_not_supported);
    if (!window->Metrics.Focused)
        return Fail(ec, std::errc::resource_unavailable_try_again);
    if (CursorOwner && CursorOwner != handle)
        return Fail(ec, std::errc::device_or_resource_busy);
    if (!options.Visible && !Invisible)
    {
        FXRequest request(Connection, Events.Surfaces, *window);
        const auto bitmap = XCreateBitmapFromData(Connection, handle, "\0", 1, 1);
        XColor black{};
        const auto cursor = XCreatePixmapCursor(Connection, bitmap, bitmap, &black, &black, 0, 0);
        XFreePixmap(Connection, bitmap);
        if (!request.Finish() || !cursor)
            return Fail(ec, std::errc::io_error);
        Invisible = cursor;
    }
    FXRequest request(Connection, Events.Surfaces, *window);
    const auto serial = NextRequest(Connection);
    if (grab && XGrabPointer(Connection, handle, False, PointerMotionMask | ButtonPressMask |
            ButtonReleaseMask | EnterWindowMask | LeaveWindowMask, GrabModeAsync, GrabModeAsync,
            options.Confine ? handle : None, options.Visible ? None : Invisible, CurrentTime) != GrabSuccess)
        return Fail(ec, std::errc::resource_unavailable_try_again);
    if (!grab && (Options.Capture || Options.Confine))
        XUngrabPointer(Connection, CurrentTime);
    XDefineCursor(Connection, handle, options.Visible ? None : Invisible);
    const bool motion = options.RawMotion == Options.RawMotion || SelectMotion(options.RawMotion);
    CursorOwner = handle;
    CursorSerial = serial;
    Options = options;
    if (!request.Finish() || !motion)
    {
        ReleaseCursor(*window, true);
        return Fail(ec, std::errc::io_error);
    }
    return true;
}

void FXDriver::Reply(const FXWindow& window, Atom message, bool accept)
{
    XEvent reply{};
    reply.xclient.type = ClientMessage;
    reply.xclient.window = window.Transfer.Source;
    reply.xclient.message_type = message;
    reply.xclient.format = 32;
    auto* words = reply.xclient.data.l;
    words[0] = static_cast<long>(window.Handle);
    words[1] = (accept ? 1 : 0) | (message == Atoms.StatusReply ? 2 : 0);
    words[message == Atoms.StatusReply ? 4 : 2] = accept ? static_cast<long>(Atoms.Copy) : 0;
    FXRequest send(Connection);
    XSendEvent(Connection, window.Transfer.Source, False, NoEventMask, &reply);
}

void FXDriver::EndDrop(FXWindow& window, bool success)
{
    auto& transfer = window.Transfer;
    FWindowEvent event{};
    if (success)
    {
        ReadUris(transfer.Bytes, event.Paths);
        success = !event.Paths.empty();
    }
    if (transfer.Source && transfer.Requested && transfer.Version >= 2)
        Reply(window, Atoms.Finished, success);
    transfer = {};
    if (success)
    {
        event.Type = EWindowEvent::FilesDropped;
        event.Window = window.Id;
        Events.Push(std::move(event));
    }
}

void FXDriver::HandleDrop(FXWindow& window, const XClientMessageEvent& message)
{
    const auto* data = message.data.l;
    const auto source = static_cast<::Window>(data[0]);
    auto& transfer = window.Transfer;
    if (!source)
        return;
    if (message.message_type == Atoms.Enter)
    {
        EndDrop(window, false);
        transfer.Source = source;
        transfer.Version = static_cast<int>((static_cast<unsigned long>(data[1]) >> 24) & 0xff);
        if (transfer.Version < 1 || transfer.Version > 5)
            return;
        if (!(data[1] & 1))
        {
            transfer.Accept = std::find(data + 2, data + 5, static_cast<long>(Atoms.Uris)) != data + 5;
            return;
        }
        // More than three advertised types are listed on the source window.
        Atom actual = None;
        int format = 0;
        unsigned long count = 0, extra = 0;
        unsigned char* bytes = nullptr;
        FXRequest read(Connection);
        const int status = XGetWindowProperty(Connection, source, Atoms.TypeList, 0, 1024,
            False, XA_ATOM, &actual, &format, &count, &extra, &bytes);
        if (read.Finish() && status == Success && actual == XA_ATOM && format == 32 && bytes)
        {
            const auto* types = reinterpret_cast<Atom*>(bytes);
            transfer.Accept = std::find(types, types + count, Atoms.Uris) != types + count;
        }
        if (bytes)
            XFree(bytes);
        return;
    }
    if (source != transfer.Source)
        return;
    if (message.message_type == Atoms.Position)
        Reply(window, Atoms.StatusReply, transfer.Accept);
    else if (message.message_type == Atoms.Leave)
        EndDrop(window, false);
    else if (message.message_type == Atoms.Drop && !transfer.Requested)
    {
        transfer.Requested = true;
        if (!transfer.Accept || XGetSelectionOwner(Connection, Atoms.Selection) == None)
        {
            EndDrop(window, false);
            return;
        }
        transfer.Timestamp = static_cast<Time>(data[2]);
        XConvertSelection(Connection, Atoms.Selection, Atoms.Uris, Atoms.Payload, window.Handle,
                          transfer.Timestamp);
        XFlush(Connection);
    }
}

void FXDriver::ReadDrop(FXWindow& window)
{
    // Reading with delete=True also acknowledges each chunk of an INCR
    // transfer. Never wait on a drag source from inside the owner's pump.
    constexpr unsigned long maxBytes = 16 * 1024 * 1024;
    auto& transfer = window.Transfer;
    Atom actual = None;
    int format = 0;
    unsigned long count = 0, extra = 0;
    unsigned char* buffer = nullptr;
    FXRequest read(Connection, Events.Surfaces, window);
    const int status = XGetWindowProperty(Connection, window.Handle, Atoms.Payload, 0,
        maxBytes / 4, True, AnyPropertyType, &actual, &format, &count, &extra, &buffer);
    std::unique_ptr<unsigned char, decltype(&XFree)> owner(buffer, XFree);
    if (extra)
        XDeleteProperty(Connection, window.Handle, Atoms.Payload);
    if (!read.Finish() || status != Success || extra)
    {
        EndDrop(window, false);
        return;
    }
    if (actual == Atoms.Incremental && format == 32 && !transfer.Incremental)
    {
        transfer.Incremental = true;
        return;
    }
    if (actual != Atoms.Uris || format != 8 || (count && !buffer) || count > maxBytes - transfer.Bytes.size())
    {
        EndDrop(window, false);
        return;
    }
    if (count)
        transfer.Bytes.append(reinterpret_cast<const char*>(buffer), count);
    if (!transfer.Incremental || !count)
        EndDrop(window, true);
}

void FXDriver::Text(const FXWindow& window, std::string_view bytes, ETextSource source)
{
    // Xutf8LookupString returns an entire commit. The public interface
    // reports one Unicode scalar per event, including non-BMP characters.
    while (!bytes.empty())
    {
        const unsigned char first = bytes.front();
        bytes.remove_prefix(1);
        const unsigned count = first < 0x80 ? 0 : first < 0xe0 ? 1 : first < 0xf0 ? 2 : 3;
        if ((first >= 0x80 && first < 0xc2) || first > 0xf4 || bytes.size() < count)
            return;
        char32_t scalar = count ? first & (0x3f >> count) : first;
        for (unsigned i = 0; i < count; ++i)
        {
            const unsigned char byte = bytes[i];
            if ((byte & 0xc0) != 0x80)
                return;
            scalar = (scalar << 6) | (byte & 0x3f);
        }
        bytes.remove_prefix(count);
        if ((count == 2 && scalar < 0x800) || (count == 3 && scalar < 0x10000) ||
            (scalar >= 0xd800 && scalar <= 0xdfff) || scalar > 0x10ffff)
            return;
        if (scalar < 0x20 || scalar == 0x7f)
            continue;
        FWindowEvent event{};
        event.Type = EWindowEvent::Text;
        event.Window = window.Id;
        event.Edit.Session = window.TextInput.Session;
        event.TextSource = source;
        event.Codepoint = scalar;
        Events.Push(std::move(event));
    }
}

void FXDriver::Key(FXWindow& window, XKeyEvent& key, bool filtered)
{
    const bool down = key.type == KeyPress;
    const auto code = key.keycode;
    if (code >= Keys.size())
        return;
    // Older servers send a synthetic release/press pair for autorepeat.
    if (!down && !DetectRepeat && XPending(Connection))
    {
        XEvent next{};
        XPeekEvent(Connection, &next);
        if (next.type == KeyPress && next.xkey.window == window.Handle &&
            next.xkey.keycode == code && next.xkey.time == key.time)
            return;
    }
    if (code)
    {
        FWindowEvent event{};
        event.Type = down ? EWindowEvent::KeyDown : EWindowEvent::KeyUp;
        event.Window = window.Id;
        event.NativeKey = code;
        event.Key = Keys[code];
        event.Repeat = down && window.Pressed[code];
        window.Pressed[code] = down;
        Events.Push(std::move(event));
    }
    if (!down || filtered)
        return;
    KeySym symbol = NoSymbol;
    char buffer[64]{};
    if (const auto context = window.TextInput.Active())
    {
        Status status = 0;
        int size = Xutf8LookupString(context, &key, buffer, sizeof(buffer), &symbol, &status);
        std::vector<char> extended;
        if (status == XBufferOverflow && size > 0)
        {
            extended.resize(size);
            size = Xutf8LookupString(context, &key, extended.data(), size, &symbol, &status);
        }
        if (size > 0 && (status == XLookupChars || status == XLookupBoth))
        {
            Text(window, {extended.empty() ? buffer : extended.data(), static_cast<std::size_t>(size)},
                 ETextSource::Committed);
            return;
        }
    }
    else
    {
        const int size = XLookupString(&key, buffer, sizeof(buffer), &symbol, nullptr);
        if (size > 0 && static_cast<unsigned char>(buffer[0]) < 0x80)
        {
            Text(window, {buffer, static_cast<std::size_t>(size)}, ETextSource::KeyLayout);
            return;
        }
    }
    // A server without a local input method can still send Unicode keysyms.
    if (symbol >= 0x01000100 && symbol <= 0x0110ffff)
        symbol -= 0x01000000;
    else if (symbol < 0xa0 || symbol > 0xff)
        return;
    if (symbol >= 0xd800 && symbol <= 0xdfff)
        return;
    FWindowEvent event{};
    event.Type = EWindowEvent::Text;
    event.Window = window.Id;
    event.Edit.Session = window.TextInput.Session;
    event.TextSource = ETextSource::KeyLayout;
    event.Codepoint = static_cast<char32_t>(symbol);
    Events.Push(std::move(event));
}

bool ReadButton(FWindowEvent& event, unsigned button, bool down)
{
    if (button >= 4 && button <= 7)
    {
        if (!down) return false;
        event.Type = EWindowEvent::Wheel;
        event.DeltaX = button == 6 ? -1 : button == 7 ? 1 : 0;
        event.DeltaY = button == 4 ? 1 : button == 5 ? -1 : 0;
    }
    else
    {
        event.Type = down ? EWindowEvent::MouseDown : EWindowEvent::MouseUp;
        event.Button = MouseButton(button);
    }
    return true;
}

void FXDriver::DispatchDevice(const XGenericEventCookie& cookie)
{
    if (!cookie.data) return;
    if (cookie.evtype == XI_HierarchyChanged)
    {
        const auto& change = *static_cast<const XIHierarchyEvent*>(cookie.data);
        for (int i = 0; i < change.num_info; ++i)
            if (change.info[i].flags & (XISlaveRemoved | XISlaveDetached | XIDeviceDisabled))
                for (auto& [handle, window] : Windows)
                    CancelContacts(Events, window.Id, window.Contacts, change.info[i].deviceid);
        if (!Pointers.Refresh(Connection)) Events.Resync();
        return;
    }
    if (cookie.evtype == XI_RawMotion)
    {
        const auto it = Windows.find(CursorOwner);
        const auto* raw = static_cast<const XIRawEvent*>(cookie.data);
        if (Options.RawMotion && cookie.serial >= CursorSerial && it != Windows.end() &&
            it->second.Metrics.Focused && Pointers.IsRelative(raw->sourceid) && raw->valuators.mask_len > 0 &&
            raw->valuators.mask && raw->raw_values)
        {
            // Raw valuators are packed. When only Y changed it is at index 0.
            const auto* values = raw->raw_values;
            FWindowEvent event{};
            event.Window = it->second.Id;
            event.Type = EWindowEvent::RawMotion;
            if (XIMaskIsSet(raw->valuators.mask, 0)) event.DeltaX = *values++;
            if (XIMaskIsSet(raw->valuators.mask, 1)) event.DeltaY = *values;
            if (event.DeltaX || event.DeltaY)
                Events.Push(std::move(event));
        }
        return;
    }
    if (cookie.evtype != XI_ButtonPress && cookie.evtype != XI_ButtonRelease && cookie.evtype != XI_Motion &&
        cookie.evtype != XI_TouchBegin && cookie.evtype != XI_TouchUpdate && cookie.evtype != XI_TouchEnd)
        return;
    const auto& input = *static_cast<const XIDeviceEvent*>(cookie.data);
    const auto it = Windows.find(input.event);
    if (it == Windows.end()) return;
    FWindowEvent event{EWindowEvent::MouseMove, it->second.Id};
    if (!Pointers.Read(input, it->second.Contacts, event)) return;
    if (event.Type == EWindowEvent::MouseMove && cookie.evtype != XI_Motion &&
        !ReadButton(event, input.detail, cookie.evtype == XI_ButtonPress)) return;
    Events.Push(std::move(event));
}

void FXDriver::Dispatch(XEvent& input)
{
    if (input.type == GenericEvent)
    {
        auto& cookie = input.xcookie;
        if (!XiOpcode || cookie.extension != XiOpcode || !XGetEventData(Connection, &cookie))
            return;
        auto release = [this](XGenericEventCookie* c) { XFreeEventData(Connection, c); };
        std::unique_ptr<XGenericEventCookie, decltype(release)> guard(&cookie, release);
        DispatchDevice(cookie);
        return;
    }
    const bool screen = RandrEvent >= 0 && input.type == RandrEvent + RRScreenChangeNotify;
    if (screen || (RandrEvent >= 0 && input.type == RandrEvent + RRNotify) ||
        (input.type == PropertyNotify && input.xproperty.window == DefaultRootWindow(Connection) &&
         (input.xproperty.atom == Atoms.WorkArea || input.xproperty.atom == Atoms.Desktop)))
    {
        if (screen) XRRUpdateConfiguration(&input);
        Events.Push({EWindowEvent::DisplaysChanged});
        return;
    }
    if (input.type == MappingNotify)
    {
        XRefreshKeyboardMapping(&input.xmapping);
        UpdateKeys();
        return;
    }

    const bool filtered = XFilterEvent(&input, None);
    const auto it = Windows.find(input.xany.window);
    if (it == Windows.end())
        return;
    auto& window = it->second;
    if (input.type == KeyPress || input.type == KeyRelease)
    {
        Key(window, input.xkey, filtered);
        return;
    }
    if (filtered)
        return;
    FWindowEvent event{};
    event.Window = window.Id;
    switch (input.type)
    {
    case ClientMessage:
        if (input.xclient.format != 32)
            return;
        if (input.xclient.message_type != Atoms.Protocols)
        {
            HandleDrop(window, input.xclient);
            return;
        }
        if (static_cast<Atom>(input.xclient.data.l[0]) != Atoms.Delete)
            return;
        event.Type = EWindowEvent::CloseRequested;
        break;
    case SelectionNotify:
        if (window.Transfer.Requested && input.xselection.selection == Atoms.Selection &&
            (window.Transfer.Timestamp == CurrentTime || input.xselection.time == window.Transfer.Timestamp) &&
            input.xselection.target == Atoms.Uris)
        {
            if (input.xselection.property == Atoms.Payload)
                ReadDrop(window);
            else
                EndDrop(window, false);
        }
        return;
    case PropertyNotify:
        if (input.xproperty.atom == Atoms.WmState || input.xproperty.atom == Atoms.State)
            RefreshSurface(window);
        if (window.Transfer.Incremental && input.xproperty.atom == Atoms.Payload &&
            input.xproperty.state == PropertyNewValue)
            ReadDrop(window);
        return;
    case DestroyNotify:
        Events.Surfaces.Lost(window.Id);
        Remove(window, true);
        return;
    case MapNotify:
        RefreshSurface(window);
        return;
    case ConfigureNotify:
        if (window.Metrics.Width == input.xconfigure.width && window.Metrics.Height == input.xconfigure.height)
            return;
        window.Metrics.Width = window.Metrics.PixelWidth = input.xconfigure.width;
        window.Metrics.Height = window.Metrics.PixelHeight = input.xconfigure.height;
        RefreshSurface(window);
        event.Type = EWindowEvent::Resized;
        event.Metrics = window.Metrics;
        break;
    case FocusIn:
    case FocusOut:
    case UnmapNotify:
    {
        if (input.type != UnmapNotify && input.xfocus.detail == NotifyInferior)
            return;
        const bool focused = input.type == FocusIn;
        if (!focused)
        {
            window.Pressed.reset();
            CancelContacts(Events, window.Id, window.Contacts);
            ReleaseCursor(window, true);
        }
        if (window.Metrics.Focused == focused)
        {
            if (input.type == UnmapNotify) RefreshSurface(window);
            return;
        }
        window.TextInput.Focus(focused);
        window.Metrics.Focused = focused;
        RefreshSurface(window);
        event.Type = focused ? EWindowEvent::FocusGained : EWindowEvent::FocusLost;
        event.Metrics = window.Metrics;
        break;
    }
    case EnterNotify:
    case LeaveNotify:
        if (input.xcrossing.mode == NotifyUngrab && input.xcrossing.serial >= CursorSerial &&
            (Options.Capture || Options.Confine))
            ReleaseCursor(window, true);
        return;
    case MotionNotify:
        if (XiOpcode && !input.xmotion.send_event && !Options.Capture && !Options.Confine) return;
        event.Type = EWindowEvent::MouseMove;
        event.X = input.xmotion.x;
        event.Y = input.xmotion.y;
        break;
    case ButtonPress:
    case ButtonRelease:
    {
        // An active core grab and explicit XSendEvent use core events.
        // Normal hardware is handled once, through the source-aware XI2 path.
        if (XiOpcode && !input.xbutton.send_event && !Options.Capture && !Options.Confine) return;
        event.X = input.xbutton.x;
        event.Y = input.xbutton.y;
        if (!ReadButton(event, input.xbutton.button, input.type == ButtonPress)) return;
        break;
    }
    default:
        return;
    }
    Events.Push(std::move(event));
}

bool FXDriver::Wake(std::error_code& ec) noexcept
{
    for (;;)
    {
        // A saturated counter already guarantees a pending wake.
        if (::eventfd_write(WakeFd, 1) == 0 || errno == EAGAIN)
            return true;
        if (errno != EINTR)
        {
            ec = LastError();
            return false;
        }
    }
}

bool FXDriver::Pump(milliseconds timeout, std::error_code& ec)
{
    const auto deadline = steady_clock::now() + timeout;
    pollfd descriptors[] = {{ConnectionNumber(Connection), POLLIN, 0}, {WakeFd, POLLIN, 0}};
    for (;;)
    {
        const auto remaining = std::max(milliseconds::zero(), ceil<milliseconds>(deadline - steady_clock::now()));
        const int wait = XPending(Connection) ? 0 : static_cast<int>(remaining.count());
        if (::poll(descriptors, 2, wait) >= 0)
            break;
        if (errno != EINTR)
        {
            ec = LastError();
            return false;
        }
    }
    if ((descriptors[0].revents | descriptors[1].revents) & (POLLERR | POLLHUP | POLLNVAL))
        return Fail(ec, std::errc::io_error);
    if (descriptors[1].revents & POLLIN)
    {
        eventfd_t count = 0;
        while (::eventfd_read(WakeFd, &count) == -1)
        {
            if (errno == EAGAIN)
                break;
            if (errno != EINTR)
            {
                ec = LastError();
                return false;
            }
        }
    }

    // Drain one finite batch. Continuous device traffic must not prevent the
    // owner from returning to the application, including on an explicit wake.
    const int pending = XPending(Connection);
    for (int i = 0; i < pending && XPending(Connection); ++i)
    {
        XEvent input{};
        XNextEvent(Connection, &input);
        Dispatch(input);
    }
    return true;
}
} // namespace

std::unique_ptr<FWindowDriver> OpenWindowDriver(FWindowEvents& events, std::error_code& ec)
{
    auto result = std::make_unique<FXDriver>(events);
    if (!result->Open(ec))
        return {};
    return result;
}
} // namespace Maho::HAL::Detail
