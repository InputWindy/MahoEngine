#include <Core/HAL/Input.h>

#include <cmath>
#include <cstdio>
#include <future>
#include <limits>
#include <set>

using namespace Maho::HAL;
using namespace std::chrono_literals;

#define REQUIRE(expr) do { if (!(expr)) { \
    std::fprintf(stderr, "HAL input %d: %s (%s)\n", __LINE__, #expr, ec.message().c_str()); \
    return 1; } } while(false)

int main()
{
    FInputDevices devices, second;
    std::error_code ec;
    FMotionSample sample;
    std::vector<FGamepadState> pads;
    REQUIRE(!devices.IsOpen());
    REQUIRE(!devices.PollGamepads(pads, ec) && ec == std::errc::bad_file_descriptor);
    REQUIRE(devices.Open(ec) && !ec);
    REQUIRE(!second.Open(ec) && ec == std::errc::device_or_resource_busy);
    REQUIRE(!devices.ReadMotion(sample, ec) && ec == std::errc::operation_not_permitted);
    REQUIRE(!devices.Vibrate(0, -1, 0, 10ms, ec) && ec == std::errc::invalid_argument);
    REQUIRE(!devices.Vibrate(0, 0, 2, 10ms, ec) && ec == std::errc::invalid_argument);
    REQUIRE(!devices.Vibrate(0, 0, 0, -1ms, ec) && ec == std::errc::invalid_argument);
    REQUIRE(!devices.Vibrate(0, 0, 0, 5001ms, ec) && ec == std::errc::invalid_argument);
    REQUIRE(!devices.Vibrate(0, std::numeric_limits<float>::quiet_NaN(), 0, 1ms, ec) &&
            ec == std::errc::invalid_argument);
    REQUIRE(!devices.Vibrate(UINT64_MAX, 0, 0, 0ms, ec) && ec);
    auto wrongThread = std::async(std::launch::async, [&] {
        std::error_code failure;
        return !devices.PollGamepads(pads, failure) && failure == std::errc::operation_not_permitted;
    });
    REQUIRE(wrongThread.get());
    for (int i = 0; i < 2; ++i)
    {
        if (!devices.PollGamepads(pads, ec))
        {
            REQUIRE(ec == std::errc::permission_denied || ec == std::errc::no_such_device ||
                    ec == std::errc::not_supported);
            continue;
        }
        REQUIRE(!ec);
        std::set<FGamepadId> ids;
        for (const auto& pad : pads)
        {
            REQUIRE(pad.Id != 0 && ids.insert(pad.Id).second);
            for (float axis : {pad.LeftX, pad.LeftY, pad.RightX, pad.RightY})
                REQUIRE(std::isfinite(axis) && axis >= -1 && axis <= 1);
            for (float trigger : {pad.LeftTrigger, pad.RightTrigger})
                REQUIRE(std::isfinite(trigger) && trigger >= 0 && trigger <= 1);
        }
    }
    if (devices.SetMotionEnabled(true, ec))
    {
        REQUIRE(devices.SetMotionEnabled(true, ec));
        if (devices.ReadMotion(sample, ec))
        {
            REQUIRE(sample.TimestampNs && (sample.HasAcceleration || sample.HasAngularVelocity));
            for (const auto& v : {sample.Acceleration, sample.AngularVelocity})
                REQUIRE(std::isfinite(v.X) && std::isfinite(v.Y) && std::isfinite(v.Z));
        }
        else REQUIRE(ec == std::errc::resource_unavailable_try_again || ec == std::errc::no_such_device ||
                     ec == std::errc::permission_denied);
    }
    else REQUIRE(ec == std::errc::not_supported || ec == std::errc::permission_denied ||
                 ec == std::errc::no_such_device || ec == std::errc::operation_not_supported);
    REQUIRE(devices.SetMotionEnabled(false, ec) && !ec);
    devices.Close();
    devices.Close();
    REQUIRE(!devices.IsOpen() && second.Open(ec));
    return 0;
}
