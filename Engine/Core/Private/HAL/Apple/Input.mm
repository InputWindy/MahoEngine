#include "../InputInternal.h"
#include <Core/Base/Platform.h>
#import <CoreHaptics/CoreHaptics.h>
#import <GameController/GameController.h>
#if MAHO_PLATFORM_IOS
#import <CoreMotion/CoreMotion.h>
#endif

#include <algorithm>
#include <unordered_map>
#include <utility>

namespace Maho::HAL::Detail
{
#if MAHO_PLATFORM_IOS
bool IsIOSEntryThread() noexcept;
#endif
namespace
{
bool Error(std::error_code& ec, std::errc reason)
{
    ec = std::make_error_code(reason);
    return false;
}

bool SupportsHaptics(GCController* device)
{
    return [device.haptics.supportedLocalities containsObject:GCHapticsLocalityDefault];
}

FGamepadState ReadPad(FGamepadId identity, GCController* controller)
{
    FGamepadState result;
    result.Id = identity;
    NSString* name = controller.vendorName;
    if (!name.length)
        name = controller.productCategory;
    if (const char* utf8 = name.UTF8String)
        result.Name = utf8;
    result.CanVibrate = SupportsHaptics(controller);
    auto button = [&](EGamepadButton bit, GCControllerButtonInput* input) {
        if (input.isPressed)
            result.Buttons |= static_cast<std::uint32_t>(bit);
    };
    GCExtendedGamepad* pad = controller.extendedGamepad;
    GCControllerDirectionPad* dpad = pad.dpad;
    if (pad)
    {
        button(EGamepadButton::South, pad.buttonA);
        button(EGamepadButton::East, pad.buttonB);
        button(EGamepadButton::West, pad.buttonX);
        button(EGamepadButton::North, pad.buttonY);
        button(EGamepadButton::LeftShoulder, pad.leftShoulder);
        button(EGamepadButton::RightShoulder, pad.rightShoulder);
        button(EGamepadButton::LeftStick, pad.leftThumbstickButton);
        button(EGamepadButton::RightStick, pad.rightThumbstickButton);
        button(EGamepadButton::Back, pad.buttonOptions);
        button(EGamepadButton::Start, pad.buttonMenu);
        button(EGamepadButton::Guide, pad.buttonHome);
        result.LeftX = pad.leftThumbstick.xAxis.value;
        result.LeftY = pad.leftThumbstick.yAxis.value;
        result.RightX = pad.rightThumbstick.xAxis.value;
        result.RightY = pad.rightThumbstick.yAxis.value;
        result.LeftTrigger = pad.leftTrigger.value;
        result.RightTrigger = pad.rightTrigger.value;
    }
    else
    {
        GCMicroGamepad* micro = controller.microGamepad;
        dpad = micro.dpad;
        button(EGamepadButton::South, micro.buttonA);
        button(EGamepadButton::West, micro.buttonX);
        button(EGamepadButton::Start, micro.buttonMenu);
    }
    button(EGamepadButton::Up, dpad.up);
    button(EGamepadButton::Down, dpad.down);
    button(EGamepadButton::Left, dpad.left);
    button(EGamepadButton::Right, dpad.right);
    return result;
}

// Core Haptics enforces the duration. No timer, completion block or audio
// resources are retained by a plugin. Leaving the connection stops the player.
struct FPad
{
    GCController* Controller = nil;
    CHHapticEngine* Engine = nil;
    id<CHHapticPatternPlayer> Player = nil;

    FPad() = default;
    FPad(const FPad&) = delete;
    FPad& operator=(const FPad&) = delete;
    ~FPad() { Stop(); }

    void Stop()
    {
        [Player stopAtTime:CHHapticTimeImmediate error:nullptr];
        [Engine stopWithCompletionHandler:nil];
        Player = nil;
        Engine = nil;
    }

    bool Pulse(float low, float high, std::chrono::milliseconds duration, std::error_code& ec)
    {
        Stop();
        if (duration == std::chrono::milliseconds::zero())
            return true;
        if (Controller)
        {
            if (!SupportsHaptics(Controller))
                return Error(ec, std::errc::not_supported);
            Engine = [Controller.haptics createEngineWithLocality:GCHapticsLocalityDefault];
        }
        else
        {
            if (![CHHapticEngine capabilitiesForHardware].supportsHaptics)
                return Error(ec, std::errc::not_supported);
            Engine = [[CHHapticEngine alloc] initAndReturnError:nullptr];
        }
        Engine.playsHapticsOnly = YES;
        // The default actuator accepts intensity and sharpness, not separate
        // motor amplitudes. Use the stronger request and the high-band ratio.
        auto* intensity = [[CHHapticEventParameter alloc]
            initWithParameterID:CHHapticEventParameterIDHapticIntensity value:std::max(low, high)];
        auto* sharpness = [[CHHapticEventParameter alloc]
            initWithParameterID:CHHapticEventParameterIDHapticSharpness value:high / (low + high)];
        auto* event = [[CHHapticEvent alloc] initWithEventType:CHHapticEventTypeHapticContinuous
            parameters:@[intensity, sharpness] relativeTime:0 duration:std::chrono::duration<double>(duration).count()];
        auto* pattern = [[CHHapticPattern alloc] initWithEvents:@[event] parameters:@[] error:nullptr];
        if (pattern && [Engine startAndReturnError:nullptr])
            Player = [Engine createPlayerWithPattern:pattern error:nullptr];
        if (Player && [Player startAtTime:CHHapticTimeImmediate error:nullptr])
            return true;
        Stop();
        return Error(ec, std::errc::io_error);
    }
};

class FAppleDevices final : public FInputDriver
{
public:
    ~FAppleDevices() override
    {
        @autoreleasepool {
            Pads.clear();
            Host.Stop();
#if MAHO_PLATFORM_IOS
            [Motion stopAccelerometerUpdates];
            [Motion stopGyroUpdates];
#endif
        }
    }

    bool PollGamepads(std::vector<FGamepadState>& out, std::error_code&) override
    {
        @autoreleasepool {
            NSArray<GCController*>* controllers = [GCController controllers];
            std::erase_if(Pads, [&](const auto& pair) {
                return ![controllers containsObject:pair.second.Controller];
            });
            for (GCController* device in controllers)
            {
                if (!device.extendedGamepad && !device.microGamepad)
                    continue;
                auto it = std::find_if(Pads.begin(), Pads.end(), [&](const auto& pair) {
                    return pair.second.Controller == device;
                });
                if (it == Pads.end())
                {
                    it = Pads.try_emplace(NextGamepadId()).first;
                    it->second.Controller = device;
                }
                out.push_back(ReadPad(it->first, device));
            }
            return true;
        }
    }

    bool Vibrate(FGamepadId identity, float low, float high, std::chrono::milliseconds duration,
                 std::error_code& ec) override
    {
        @autoreleasepool {
            if (identity == 0)
                return Host.Pulse(low, high, duration, ec);
            const auto it = Pads.find(identity);
            if (it == Pads.end())
                return Error(ec, std::errc::no_such_device);
            if (![[GCController controllers] containsObject:it->second.Controller])
            {
                Pads.erase(it);
                return Error(ec, std::errc::no_such_device);
            }
            return it->second.Pulse(low, high, duration, ec);
        }
    }

    bool SetMotionEnabled(bool enabled, std::error_code& ec) override
    {
#if MAHO_PLATFORM_IOS
        @autoreleasepool {
            if (!enabled)
            {
                [Motion stopAccelerometerUpdates];
                [Motion stopGyroUpdates];
                Motion = nil;
                return true;
            }
            NSString* reason = [NSBundle.mainBundle objectForInfoDictionaryKey:@"NSMotionUsageDescription"];
            if (![reason isKindOfClass:NSString.class] || reason.length == 0)
                return Error(ec, std::errc::permission_denied);
            Motion = [CMMotionManager new];
            if (!Motion.accelerometerAvailable && !Motion.gyroAvailable)
            {
                Motion = nil;
                return Error(ec, std::errc::not_supported);
            }
            if (Motion.accelerometerAvailable)
                [Motion startAccelerometerUpdates];
            if (Motion.gyroAvailable)
                [Motion startGyroUpdates];
            return true;
        }
#else
        return !enabled || Error(ec, std::errc::not_supported);
#endif
    }

    bool ReadMotion(FMotionSample& out, std::error_code& ec) override
    {
#if MAHO_PLATFORM_IOS
        @autoreleasepool {
            CMAccelerometerData* accel = Motion.accelerometerData;
            CMGyroData* gyro = Motion.gyroData;
            if (!accel && !gyro)
                return Error(ec, std::errc::resource_unavailable_try_again);
            if (accel)
            {
                constexpr double g = 9.80665;
                const CMAcceleration a = accel.acceleration;
                out.Acceleration = {a.x * g, a.y * g, a.z * g};
                out.HasAcceleration = true;
            }
            if (gyro)
            {
                const CMRotationRate w = gyro.rotationRate;
                out.AngularVelocity = {w.x, w.y, w.z};
                out.HasAngularVelocity = true;
            }
            out.TimestampNs = static_cast<std::uint64_t>(std::max(accel.timestamp, gyro.timestamp) * 1e9);
            return true;
        }
#else
        (void)out;
        return Error(ec, std::errc::not_supported);
#endif
    }
private:
    std::unordered_map<FGamepadId, FPad> Pads;
    FPad Host;
#if MAHO_PLATFORM_IOS
    CMMotionManager* Motion = nil;
#endif
};
} // namespace

std::unique_ptr<FInputDriver> OpenInputDriver(std::error_code& ec)
{
#if MAHO_PLATFORM_IOS
    if (!IsIOSEntryThread())
    {
        Error(ec, std::errc::operation_not_permitted);
        return {};
    }
#else
    (void)ec;
#endif
    return std::make_unique<FAppleDevices>();
}
} // namespace Maho::HAL::Detail
