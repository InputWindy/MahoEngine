#pragma once

#include <Core/Base/Export.h>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace Maho::HAL
{
using FWindowId = std::uint64_t; // zero means no window

struct FWindowDesc
{
    std::string Title = "Maho"; // UTF-8
    int Width = 1280, Height = 720;
    bool Resizable = true;
    bool Visible = true;
};

struct FWindowMetrics
{
    int Width = 0, Height = 0; // client units, origin at top left
    int PixelWidth = 0, PixelHeight = 0;
    double Scale = 1;
    bool Focused = false;
    std::uint64_t Generation = 0; // changes when a system-owned surface is replaced
    double SafeLeft = 0, SafeTop = 0, SafeRight = 0, SafeBottom = 0; // client units
    bool operator==(const FWindowMetrics&) const = default;
};

struct FWindowRect
{
    int X = 0, Y = 0, Width = 0, Height = 0;
};

struct FDisplayInfo
{
    std::string Name{};
    FWindowRect Bounds{}; // desktop positioning coordinates, top-left origin
    FWindowRect WorkArea{};
    double Scale = 1;
    bool Primary = false;
};

enum class EKeyboardType { Normal, Number, Email, Password, Multiline };

// Self-drawn editor. Offsets are UTF-16 boundaries, ranges are half-open.
// Keep Session stable during one edit, change it on every change of field.
struct FTextInputState
{
    std::uint64_t Session = 0;
    std::u16string Text{};
    int SelectionStart = 0, SelectionEnd = 0;
    int MarkedStart = -1, MarkedEnd = -1; // both -1 if no marked range
    FWindowRect Caret{}; // client units
    EKeyboardType Keyboard = EKeyboardType::Normal;
};

enum class EPointerType { Unknown, Mouse, Finger, Pen, Eraser, Touchpad };

// USB HID keyboard page usages. Unknown keys retain their platform code.
enum class EKey : std::uint16_t
{
    Unknown = 0,
    A = 4, B, C, D, E, F, G, H, I, J, K, L, M, N, O, P, Q, R, S, T, U, V, W, X, Y, Z,
    Digit1, Digit2, Digit3, Digit4, Digit5, Digit6, Digit7, Digit8, Digit9, Digit0,
    Enter, Escape, Backspace, Tab, Space, Minus, Equal, LeftBracket, RightBracket, Backslash,
    NonUSHash, Semicolon, Apostrophe, Grave, Comma, Period, Slash, CapsLock,
    F1, F2, F3, F4, F5, F6, F7, F8, F9, F10, F11, F12,
    PrintScreen, ScrollLock, Pause, Insert, Home, PageUp, Delete, End, PageDown,
    Right, Left, Down, Up, NumLock, KeypadDivide, KeypadMultiply, KeypadMinus, KeypadPlus,
    KeypadEnter, Keypad1, Keypad2, Keypad3, Keypad4, Keypad5, Keypad6, Keypad7, Keypad8,
    Keypad9, Keypad0, KeypadPeriod, NonUSBackslash, Menu,
    LeftControl = 224, LeftShift, LeftAlt, LeftMeta, RightControl, RightShift, RightAlt, RightMeta
};

enum class EWindowEvent
{
    Created, Destroyed, Resized, FocusGained, FocusLost, CloseRequested, Quit,
    KeyDown, KeyUp, Text, MouseMove, RawMotion, MouseDown, MouseUp, Wheel,
    CaptureLost, FilesDropped, TouchDown, TouchMove, TouchUp, TouchCancel, Resync,
    Composition, TextEdit, TextAction, TextCancelled, KeyboardChanged, DisplaysChanged, CaptureGained
};

enum class EMouseButton { Left, Right, Middle, Extra1, Extra2, Unknown };
enum class ETextSource { Committed, KeyLayout };

struct FWindowEvent
{
    EWindowEvent Type = EWindowEvent::Resync;
    FWindowId Window = 0;
    FWindowMetrics Metrics{}; // Created, Resized, FocusGained, FocusLost
    EKey Key = EKey::Unknown;
    std::uint32_t NativeKey = 0;
    bool Repeat = false;
    char32_t Codepoint = 0; // one Unicode scalar per Text event
    double X = 0, Y = 0; // client position
    double DeltaX = 0, DeltaY = 0; // RawMotion or Wheel (right/up positive for wheel)
    EMouseButton Button = EMouseButton::Unknown;
    std::uint64_t TouchId = 0;
    std::vector<std::filesystem::path> Paths{};
    ETextSource TextSource = ETextSource::Committed; // KeyLayout is not an IME commit
    EPointerType Pointer = EPointerType::Unknown;
    double Pressure = -1, ContactWidth = -1, ContactHeight = -1; // -1 unavailable
    double TiltX = 0, TiltY = 0; // degrees
    bool HasTilt = false;
    std::uint64_t TimestampNs = 0; // steady clock at HAL delivery
    FTextInputState Edit{}; // Composition: preedit only. TextEdit: full new snapshot.
    FWindowRect KeyboardFrame{}; // client units, empty when hidden
};

struct FCursorOptions
{
    bool Visible = true;
    bool Capture = false;
    bool Confine = false;
    bool RawMotion = false;
};

enum class EWindowPlatform { Windows, Linux, MacOS, Android, IOS };
struct FNativeWindow
{
    EWindowPlatform Platform{};
    void* Window = nullptr; // HWND, XID cast through uintptr_t, NSWindow, ANativeWindow, UIWindow
    void* Instance = nullptr; // HINSTANCE or Display*
    void* View = nullptr; // NSView or UIView
    std::uint64_t Generation = 0;
    void* Layer = nullptr; // CAMetalLayer only for a presentation lease
};
using FWindowVisitor = std::function<void(const FNativeWindow&)>;

struct FWindowSurfaceState
{
    FWindowId Window = 0;
    FWindowMetrics Metrics{};
    bool Visible = false;
    bool Minimized = false;
    bool Background = false;
    bool Active = false; // application lifecycle, independent of keyboard focus
    bool Revoking = false;
    bool Lost = false; // native withdrawal, including destruction outside HAL
    std::uint64_t Revision = 0;

    [[nodiscard]] bool CanPresent() const noexcept
    {
        return Window && Visible && !Minimized && !Background && Active && !Revoking && !Lost &&
               Metrics.PixelWidth > 0 && Metrics.PixelHeight > 0;
    }
};

namespace Detail { struct FSurfaceControl; class FSurfaceRegistry; }

// One presentation owner per native window. Unlike WithWindow, this Core
// lease can move to the RHI thread and span frames. Never operate on the OS
// window, view or event connection. Only use the target with an approved
// graphics API. Query before each use and handle native loss during a call.
// Keep the lease until all graphics references and in-flight uses are gone.
// Observe revocation even when idle. Release must not depend on the native
// pump, the UI thread, a future frame or another window-service call.
class FWindowSurface final
{
public:
    FWindowSurface() = default;
    CORE_API ~FWindowSurface();
    FWindowSurface(const FWindowSurface&) = delete;
    FWindowSurface& operator=(const FWindowSurface&) = delete;
    CORE_API FWindowSurface(FWindowSurface&& other) noexcept;
    CORE_API FWindowSurface& operator=(FWindowSurface&& other) noexcept;

    // Const operations may run concurrently. Serialize moves and Reset
    // against all uses. Presence alone never authorizes a new submission.
    [[nodiscard]] explicit operator bool() const noexcept { return bool(Control); }
    [[nodiscard]] CORE_API FWindowSurfaceState GetState() const noexcept;
    [[nodiscard]] CORE_API bool TryGetNative(FNativeWindow& out) const noexcept;
    // True on a different revision or withdrawal. False on timeout/empty
    // or a negative duration. Waits are capped at INT_MAX milliseconds.
    // A timeout is never permission to destroy the target.
    [[nodiscard]] CORE_API bool WaitForChange(std::uint64_t revision,
                                            std::chrono::milliseconds timeout) const noexcept;
    CORE_API void Reset() noexcept;
private:
    friend class Detail::FSurfaceRegistry;
    std::shared_ptr<Detail::FSurfaceControl> Control;
};

// One open source per process. Constructing it is inert. The thread that opens
// the source owns all calls (including Close) except Wake, Poll and RequestSurfaceStop. Use the
// AppKit main thread on macOS, the application entry thread on mobile.
// Stop concurrent callers before Close. Never reenter from a native visitor.
class CORE_API FWindowSystem final
{
public:
    FWindowSystem() = default;
    ~FWindowSystem();
    FWindowSystem(const FWindowSystem&) = delete;
    FWindowSystem& operator=(const FWindowSystem&) = delete;

    [[nodiscard]] bool Open(std::error_code& ec);
    // Any thread, while open. Permanently seal surface admission and
    // return false while an owner still needs to finish. Keep pumping.
    [[nodiscard]] bool RequestSurfaceStop() noexcept;
    // All surface owners must have returned before Close or destruction.
    void Close() noexcept;
    [[nodiscard]] bool IsOpen() const noexcept { return Impl != nullptr; }

    // Desktop only. Mobile windows arrive as Created/Destroyed events.
    [[nodiscard]] FWindowId Create(const FWindowDesc& desc, std::error_code& ec);
    // Desktop: if leased, starts irrevocable withdrawal and returns
    // operation_in_progress. Keep pumping and retry after the lease returns.
    [[nodiscard]] bool Destroy(FWindowId id, std::error_code& ec);
    // Owner thread. Output must be empty. Hidden windows may be leased
    // but TryGetNative succeeds only while the surface is presentable.
    [[nodiscard]] bool AcquireSurface(FWindowId id, FWindowSurface& out, std::error_code& ec);
    [[nodiscard]] bool SetTitle(FWindowId id, std::string_view title, std::error_code& ec);
    [[nodiscard]] bool SetSize(FWindowId id, int width, int height, std::error_code& ec);
    [[nodiscard]] bool GetDisplays(std::vector<FDisplayInfo>& out, std::error_code& ec);
    [[nodiscard]] bool SetPosition(FWindowId id, int x, int y, std::error_code& ec);
    [[nodiscard]] bool SetVisible(FWindowId id, bool visible, std::error_code& ec);
    [[nodiscard]] bool SetFullscreen(FWindowId id, bool fullscreen, std::error_code& ec);
    // Ignore late events from a different session. Composition is temporary.
    // Apply TextEdit as a complete snapshot, Text as a scalar commit or layout
    // character according to TextSource. Never append the preedit to a commit.
    // Null ends a session. The driver copies the state before returning.
    [[nodiscard]] bool SetTextInput(FWindowId id, const FTextInputState* state, std::error_code& ec);
    // Mobile capture is asynchronous. Wait for CaptureGained before relying on
    // relative motion. The OS can decline a request or revoke it at any time.
    [[nodiscard]] bool SetCursorOptions(FWindowId id, FCursorOptions options, std::error_code& ec);
    [[nodiscard]] bool GetMetrics(FWindowId id, FWindowMetrics& out, std::error_code& ec);
    // Synchronous short borrow. Never retain pointers, mutate the host view, wait or throw in the visitor.
    [[nodiscard]] bool WithWindow(FWindowId id, const FWindowVisitor& visitor, std::error_code& ec);

    // Pump dispatches native messages, zero timeout never waits for new input.
    // A timeout or explicit wake is a successful return. Poll only drains copied
    // events, even when the owner is inside a modal system loop. One consumer.
    [[nodiscard]] bool Pump(std::chrono::milliseconds timeout, std::error_code& ec);
    [[nodiscard]] bool Wake(std::error_code& ec) noexcept;
    [[nodiscard]] bool Poll(FWindowEvent& out) noexcept;
private:
    struct FImpl;
    FImpl* Impl = nullptr;
};
} // namespace Maho::HAL
