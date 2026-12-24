#pragma once

#include <Core/HAL/Input.h>
#include <memory>

namespace Maho::HAL::Detail
{
class FInputDriver
{
public:
    virtual ~FInputDriver() = default;
    virtual bool PollGamepads(std::vector<FGamepadState>& out, std::error_code& ec) = 0;
    virtual bool SetMotionEnabled(bool enabled, std::error_code& ec) = 0;
    virtual bool ReadMotion(FMotionSample& out, std::error_code& ec) = 0;
    virtual bool Vibrate(FGamepadId id, float low, float high,
                         std::chrono::milliseconds duration, std::error_code& ec) = 0;
};

// Unique across readers and reconnects, including multiple windows.
FGamepadId NextGamepadId() noexcept;
std::unique_ptr<FInputDriver> OpenInputDriver(std::error_code& ec);
} // namespace Maho::HAL::Detail
