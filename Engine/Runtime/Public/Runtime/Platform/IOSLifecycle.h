#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <span>
#include <vector>

namespace Maho::IOS
{
enum class EEventType
{
    WindowCreated, WindowDestroyed, WindowResized,
    Foreground, Active, Inactive, Background, LowMemory,
    StateRestored, SaveState, ExitRequested, Terminating, Resync
};

// Bounds and safe area in UIKit points. Scale is pixels per point.
struct FWindowMetrics
{
    double Width = 0, Height = 0, Scale = 0;
    double SafeTop = 0, SafeLeft = 0, SafeBottom = 0, SafeRight = 0;
    bool operator==(const FWindowMetrics&) const = default;
};

struct FLifecycleState
{
    bool Foreground = false;
    bool Active = false;
    bool HasWindow = false;
    bool ExitRequested = false;
    bool Terminating = false;
    std::uint64_t WindowGeneration = 0;
    FWindowMetrics Metrics;
};

struct FEvent
{
    EEventType Type;
    FLifecycleState State; // Event-time snapshot. Resync replaces cached state on overflow.
};

[[nodiscard]] FLifecycleState GetState();
[[nodiscard]] bool IsExitRequested();
// Stop application work cooperatively. UIKit retains control of process lifetime.
void RequestExit();

// Only the application entry thread consumes events. A stop request wakes even an indefinite wait.
// Returns false on timeout, a drained stop, or a call outside the entry thread.
[[nodiscard]] bool PollEvent(FEvent& event);
[[nodiscard]] bool WaitEvent(FEvent& event, std::chrono::milliseconds timeout =
                             (std::chrono::milliseconds::max)());

// Synchronous. Keep callbacks short and never wait for the calling thread.
// Window and root view are borrowed UIWindow* and UIView* (__bridge in ObjC++).
// WithWindow returns false if no current window or it changed during dispatch.
[[nodiscard]] bool RunOnMainThread(const std::function<void()>& action);
[[nodiscard]] bool WithWindow(const std::function<void(void* window, void* view)>& visitor);

// Restoration can arrive after launch. Read after WindowCreated or StateRestored.
// Publish before backgrounding. SaveState reports an already sampled snapshot.
inline constexpr std::size_t MaxSavedStateSize = 64 * 1024;
[[nodiscard]] std::vector<std::byte> GetRestoredState();
[[nodiscard]] bool SetSavedState(std::span<const std::byte> bytes);
} // namespace Maho::IOS
