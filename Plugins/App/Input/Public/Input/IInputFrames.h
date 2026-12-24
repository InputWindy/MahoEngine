// Adapted from Maho2 Plugins/Platform (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
#pragma once

#include <Core/HAL/Input.h>
#include <Core/HAL/Window.h>
#include <Core/Module/ServiceRegistry.h>
#include <Input/IInput.h>

#include <bitset>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace Maho
{
inline constexpr std::size_t KInputFrameHistory = 16;

// Supplied by the host from HAL or a recording. The span is borrowed only
// during PollEvents. The frame service never opens or polls device hardware.
struct FInputDeviceSamples
{
    std::span<const HAL::FGamepadState> Gamepads{};
    HAL::FMotionSample Motion{};
};

// Owning snapshot. Keys and buttons are indexed by HAL::EKey (USB HID)
// and HAL::EMouseButton. Unknown values stay in Events only. Both edges
// may be set for a tap within one frame. Repeats do not add another edge.
struct FInputFrame
{
    std::uint64_t FrameNumber = 0;
    std::uint32_t WindowWidth = 0;
    std::uint32_t WindowHeight = 0;
    float MouseX = 0, MouseY = 0;
    float MouseDeltaX = 0, MouseDeltaY = 0;
    bool bCursorLocked = false;
    std::vector<HAL::FWindowEvent> Events;

    HAL::FWindowId Window = 0;
    HAL::FWindowMetrics Metrics{};
    bool bHasMousePosition = false;
    float WheelDeltaX = 0, WheelDeltaY = 0;
    std::bitset<256> KeysDown, KeysPressed, KeysReleased;
    std::bitset<static_cast<std::size_t>(HAL::EMouseButton::Unknown)> ButtonsDown, ButtonsPressed, ButtonsReleased;
    // Most recent sample for each active TouchId, including pen and touchpad.
    // An up/cancel removes just that contact. Original events remain in Events.
    std::vector<HAL::FWindowEvent> Touches;
    std::vector<HAL::FGamepadState> Gamepads;
    HAL::FMotionSample Motion{};
};

enum class EInputFrameRead { Complete, Overflow };

// One driver thread serializes PollEvents and GetKeySamples. Independent
// readers may read concurrently with each other and the driver. Existing
// leases remain usable during stop. Standard allocation and synchronization
// exceptions may propagate without publishing a partial frame or read.
class IInputFrames
{
protected:
    virtual ~IInputFrames() = default;

public:
    // Consume a host-supplied batch by value for one selected window (zero
    // for headless input), plus global quit, display and resync notifications.
    // Frame numbers are nonzero and strictly increasing. Invalid numbers
    // return false without changing history, held state or sample views.
    // Cursor-locked frames sum raw motion. Otherwise the first absolute
    // position after a reset or unlock establishes a new movement origin.
    // Devices is a complete sample for this frame. Omitting it produces an
    // empty gamepad list and no motion data, even after a connected frame.
    [[nodiscard]] virtual bool PollEvents(std::uint64_t FrameNumber,
        std::span<const HAL::FWindowEvent> Events, HAL::FWindowId Window,
        const HAL::FWindowMetrics& Metrics, bool bCursorLocked, FInputDeviceSamples Devices = {}) = 0;

    // Start a cursor at zero per reader and service instance. Replace Out
    // with retained frames newer than Cursor in publication order and advance
    // to the last returned number. Overflow means an unread frame was
    // overwritten. Gaps in the host's numbering alone never signal loss.
    [[nodiscard]] virtual EInputFrameRead ReadInputFrames(std::uint64_t& Cursor,
                                                         std::vector<FInputFrame>& Out) const = 0;

    // One sample per held or just-released key, in ascending USB order.
    // Feed directly to IInputService::Tick. Only valid on the driver thread
    // until the next successful PollEvents or lease release, whichever is first.
    [[nodiscard]] virtual std::span<const FRawKeySample> GetKeySamples() const noexcept = 0;
};

[[nodiscard]] inline TServiceLease<IInputFrames> GetInputFrames(const FServiceRegistry& Services = GetServiceRegistry())
{
    return Services.Acquire<IInputFrames>();
}
} // namespace Maho
