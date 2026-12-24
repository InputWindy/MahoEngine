#pragma once

#include <Core/Base/Export.h>
#include <chrono>
#include <cstdint>
#include <string>
#include <system_error>
#include <vector>

namespace Maho::HAL
{
using FGamepadId = std::uint64_t; // nonzero, valid for the current connection

enum class EGamepadButton : std::uint32_t
{
    South = 1u << 0, East = 1u << 1, West = 1u << 2, North = 1u << 3,
    LeftShoulder = 1u << 4, RightShoulder = 1u << 5,
    LeftStick = 1u << 6, RightStick = 1u << 7,
    Back = 1u << 8, Start = 1u << 9, Guide = 1u << 10,
    Up = 1u << 11, Down = 1u << 12, Left = 1u << 13, Right = 1u << 14
};

struct FGamepadState
{
    FGamepadId Id = 0;
    std::string Name{};
    std::uint32_t Buttons = 0;
    float LeftX = 0, LeftY = 0, RightX = 0, RightY = 0; // [-1,1], right/up positive
    float LeftTrigger = 0, RightTrigger = 0; // [0,1]
    bool CanVibrate = false;
    [[nodiscard]] bool Pressed(EGamepadButton button) const noexcept
    { return (Buttons & static_cast<std::uint32_t>(button)) != 0; }
};

struct FMotionVector { double X = 0, Y = 0, Z = 0; };
struct FMotionSample
{
    FMotionVector Acceleration{}; // m/s^2, including gravity
    FMotionVector AngularVelocity{}; // rad/s
    bool HasAcceleration = false, HasAngularVelocity = false;
    std::uint64_t TimestampNs = 0; // monotonic sensor time when available, otherwise HAL read time
};

// One optional device reader, serialized on the opening thread. No frame loop
// or window required on desktop. On mobile use the application entry thread.
// Close before returning from the host. No input history or action mapping.
class CORE_API FInputDevices final
{
public:
    FInputDevices() = default;
    ~FInputDevices();
    FInputDevices(const FInputDevices&) = delete;
    FInputDevices& operator=(const FInputDevices&) = delete;
    [[nodiscard]] bool Open(std::error_code& ec);
    void Close() noexcept;
    [[nodiscard]] bool IsOpen() const noexcept { return Impl != nullptr; }
    // Re-enumerate on every poll. Empty on success means no attached devices.
    [[nodiscard]] bool PollGamepads(std::vector<FGamepadState>& out, std::error_code& ec);
    // Opt in to sensors, then read the latest sample. No sample yet: try_again.
    [[nodiscard]] bool SetMotionEnabled(bool enabled, std::error_code& ec);
    [[nodiscard]] bool ReadMotion(FMotionSample& out, std::error_code& ec);
    // Id 0 addresses the host haptic device. Amplitudes in [0,1], 0..5000ms. Zero duration or two zero amplitudes stop.
    // Poll regularly during a pulse on devices with no native duration support.
    [[nodiscard]] bool Vibrate(FGamepadId id, float low, float high,
                               std::chrono::milliseconds duration, std::error_code& ec);
private:
    struct FImpl;
    FImpl* Impl = nullptr;
};
} // namespace Maho::HAL
