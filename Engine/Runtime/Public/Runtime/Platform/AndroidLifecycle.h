#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <span>

struct ANativeWindow;

namespace Maho::Android
{
// Per NativeActivity. Consume events on the application entry thread.
enum class EEventType
{
    Start, Resume, Pause, Stop,
    WindowCreated, WindowDestroyed, WindowResized, RedrawNeeded,
    FocusGained, FocusLost, ConfigurationChanged, LowMemory,
    SaveState, ExitRequested, Destroy, Resync
};

struct FLifecycleState
{
    bool Started = false;
    bool Resumed = false;
    bool Focused = false;
    bool HasWindow = false;
    bool ExitRequested = false;
    bool Destroyed = false;
    std::uint64_t WindowGeneration = 0;
};

struct FEvent
{
    EEventType Type;
    FLifecycleState State; // At delivery to the glue thread. Use GetState for the latest values.
};

[[nodiscard]] FLifecycleState GetState();
[[nodiscard]] bool IsExitRequested();
void RequestExit();

// WaitEvent wakes on an event or shutdown. False means timeout or no more events.
// On Resync discard any cached state and use the supplied snapshot.
[[nodiscard]] bool PollEvent(FEvent& event);
[[nodiscard]] bool WaitEvent(FEvent& event, std::chrono::milliseconds timeout =
                             (std::chrono::milliseconds::max)());

// Synchronous short borrow of the current surface. Never retain the pointer,
// block for lifecycle events, or recursively borrow the window in this callback.
[[nodiscard]] bool WithWindow(const std::function<void(ANativeWindow*)>& visitor);

// The restored bytes remain valid until the application entry returns. Publish a new copy
// whenever the app state changes. SaveState is an acknowledgement, not a prompt.
inline constexpr std::size_t MaxSavedStateSize = 64 * 1024;
[[nodiscard]] std::span<const std::byte> GetRestoredState() noexcept;
[[nodiscard]] bool SetSavedState(std::span<const std::byte> bytes);
} // namespace Maho::Android
