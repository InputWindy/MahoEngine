#include "InputBridge.h"
#include "../InputInternal.h"
#include <Core/Diagnostics/Fatal.h>

#include <android/keycodes.h>
#include <algorithm>
#include <cmath>

namespace Maho::HAL::Detail
{
namespace
{
constexpr std::uint32_t Bit(EGamepadButton button) noexcept
{
    return static_cast<std::uint32_t>(button);
}

std::uint32_t KeyButton(int key) noexcept
{
    using enum EGamepadButton;
    switch (key)
    {
    case AKEYCODE_BUTTON_A: return Bit(South);
    case AKEYCODE_BUTTON_B: return Bit(East);
    case AKEYCODE_BUTTON_X: return Bit(West);
    case AKEYCODE_BUTTON_Y: return Bit(North);
    case AKEYCODE_BUTTON_L1: return Bit(LeftShoulder);
    case AKEYCODE_BUTTON_R1: return Bit(RightShoulder);
    case AKEYCODE_BUTTON_THUMBL: return Bit(LeftStick);
    case AKEYCODE_BUTTON_THUMBR: return Bit(RightStick);
    case AKEYCODE_BUTTON_SELECT: return Bit(Back);
    case AKEYCODE_BUTTON_START: return Bit(Start);
    case AKEYCODE_BUTTON_MODE: return Bit(Guide);
    case AKEYCODE_DPAD_UP: return Bit(Up);
    case AKEYCODE_DPAD_DOWN: return Bit(Down);
    case AKEYCODE_DPAD_LEFT: return Bit(Left);
    case AKEYCODE_DPAD_RIGHT: return Bit(Right);
    default: return 0;
    }
}

void Joystick(FAndroidWindowSource::FPadSample& sample, const AInputEvent* event) noexcept
{
    const auto axis = [event](int code) {
        const float value = AMotionEvent_getAxisValue(event, code, 0);
        return std::isfinite(value) ? std::clamp(value, -1.f, 1.f) : 0.f;
    };
    auto& state = sample.State;
    state.LeftX = axis(AMOTION_EVENT_AXIS_X);
    state.LeftY = -axis(AMOTION_EVENT_AXIS_Y);
    state.RightX = axis(AMOTION_EVENT_AXIS_Z);
    state.RightY = -axis(AMOTION_EVENT_AXIS_RZ);
    state.LeftTrigger = std::max({0.f, axis(AMOTION_EVENT_AXIS_LTRIGGER), axis(AMOTION_EVENT_AXIS_BRAKE)});
    state.RightTrigger = std::max({0.f, axis(AMOTION_EVENT_AXIS_RTRIGGER), axis(AMOTION_EVENT_AXIS_GAS)});
    const auto x = axis(AMOTION_EVENT_AXIS_HAT_X);
    const auto y = axis(AMOTION_EVENT_AXIS_HAT_Y);
    sample.Hat = 0;
    if (x < 0) sample.Hat |= Bit(EGamepadButton::Left);
    if (x > 0) sample.Hat |= Bit(EGamepadButton::Right);
    if (y < 0) sample.Hat |= Bit(EGamepadButton::Up);
    if (y > 0) sample.Hat |= Bit(EGamepadButton::Down);
}

struct FPadInfo
{
    std::string Name;
    bool CanVibrate = false;
};

bool Enumerate(FJavaInput& java, std::map<int, FPadInfo>& devices)
{
    const auto list = java.Method("gamepads", "()[I");
    const auto name = java.Method("gamepadName", "(I)[B");
    const auto canVibrate = java.Method("canVibrate", "(I)Z");
    if (!list || !name || !canVibrate)
        return false;
    auto* env = java.Env;
    const auto array = static_cast<jintArray>(env->CallObjectMethod(java.Object, list));
    if (!java.Good() || !array)
        return false;
    const auto count = env->GetArrayLength(array);
    if (!java.Good())
        return false;
    std::vector<jint> ids(count);
    if (count)
        env->GetIntArrayRegion(array, 0, count, ids.data());
    if (!java.Good())
        return false;
    for (jint id : ids)
    {
        if (id < 0)
            continue;
        const auto bytes = static_cast<jbyteArray>(env->CallObjectMethod(java.Object, name, id));
        if (!java.Good())
            return false;
        if (!bytes)
            continue; // removed between enumeration and name lookup
        auto& info = devices[id];
        const auto length = env->GetArrayLength(bytes);
        if (!java.Good())
            return false;
        info.Name.resize(length);
        if (length)
            env->GetByteArrayRegion(bytes, 0, length, reinterpret_cast<jbyte*>(info.Name.data()));
        env->DeleteLocalRef(bytes);
        if (!java.Good())
            return false;
        info.CanVibrate = env->CallBooleanMethod(java.Object, canVibrate, id) == JNI_TRUE;
        if (!java.Good())
            return false;
    }
    return true;
}

class FAndroidInput final : public FInputDriver
{
    FAndroidWindowSource& Source;

public:
    explicit FAndroidInput(FAndroidWindowSource& source) : Source(source)
    {
        std::lock_guard lock(Source.PadMutex);
        Source.ReadPads = true;
    }

    ~FAndroidInput() override
    {
        {
            std::lock_guard lock(Source.PadMutex);
            Source.ReadPads = false;
            Source.Pads.clear();
        }
        FJavaInput java(Source.Activity);
        if (const auto close = java.Method("closeDevices", "()V"))
            java.Env->CallVoidMethod(java.Object, close);
        if (!java.Good())
            ReportError("Android HAL could not close the Activity input devices");
    }

    bool PollGamepads(std::vector<FGamepadState>& out, std::error_code& ec) override
    {
        // The glue thread writes samples. Never hold its lock across JNI,
        // which can acquire the Activity's input or device manager locks.
        FJavaInput java(Source.Activity);
        std::map<int, FPadInfo> devices;
        if (!Enumerate(java, devices))
            return Fail(ec, std::errc::io_error);
        out.reserve(devices.size());
        std::lock_guard lock(Source.PadMutex);
        std::erase_if(Source.Pads, [&](const auto& entry) { return !devices.contains(entry.first); });
        for (auto& [native, info] : devices)
        {
            auto& sample = Source.Pads[native];
            if (!sample.State.Id)
                sample.State.Id = NextGamepadId();
            auto& state = out.emplace_back(sample.State);
            state.Name = std::move(info.Name);
            state.CanVibrate = info.CanVibrate;
            // Some controllers report both keys and axes for the same input.
            // Keep the analog resolution and use keys for digital-only triggers.
            state.Buttons |= sample.Hat;
            if (!state.LeftTrigger && sample.LeftTrigger) state.LeftTrigger = 1;
            if (!state.RightTrigger && sample.RightTrigger) state.RightTrigger = 1;
        }
        return true;
    }

    bool SetMotionEnabled(bool enabled, std::error_code& ec) override
    {
        FJavaInput java(Source.Activity);
        const auto set = java.Method("enableMotion", "(Z)Z");
        if (!set)
            return Fail(ec, std::errc::io_error);
        const bool ok = java.Env->CallBooleanMethod(java.Object, set, enabled ? JNI_TRUE : JNI_FALSE);
        if (!java.Good())
            return Fail(ec, std::errc::io_error);
        return ok || Fail(ec, std::errc::not_supported);
    }

    bool ReadMotion(FMotionSample& out, std::error_code& ec) override
    {
        FJavaInput java(Source.Activity);
        const auto read = java.Method("readMotion", "()[F");
        if (!read)
            return Fail(ec, std::errc::io_error);
        const auto data = static_cast<jfloatArray>(java.Env->CallObjectMethod(java.Object, read));
        if (!java.Good() || !data || java.Env->GetArrayLength(data) != 8 || !java.Good())
            return Fail(ec, std::errc::io_error);
        jfloat values[8]{};
        java.Env->GetFloatArrayRegion(data, 0, 8, values);
        if (!java.Good())
            return Fail(ec, std::errc::io_error);
        // Android reports m/s^2 and radians per second directly.
        out.HasAcceleration = values[3] != 0;
        out.HasAngularVelocity = values[7] != 0;
        out.Acceleration = {values[0], values[1], values[2]};
        out.AngularVelocity = {values[4], values[5], values[6]};
        return true;
    }

    bool Vibrate(FGamepadId id, float low, float high, std::chrono::milliseconds duration,
                 std::error_code& ec) override
    {
        jint native = -1; // host vibrator
        if (id)
        {
            std::lock_guard lock(Source.PadMutex);
            for (const auto& [device, sample] : Source.Pads)
                if (id == sample.State.Id)
                {
                    native = device;
                    break;
                }
            if (native < 0)
                return Fail(ec, std::errc::no_such_device);
        }
        FJavaInput java(Source.Activity);
        const auto vibrate = java.Method("vibrate", "(III)Z");
        if (!vibrate)
            return Fail(ec, std::errc::io_error);
        // VibrationEffect.createOneShot provides one amplitude, in [1,255].
        const jint strength = std::max(1, static_cast<int>(255.f * std::max(low, high) + 0.5f));
        const bool ok = java.Env->CallBooleanMethod(java.Object, vibrate, native, strength,
                                                    static_cast<jint>(duration.count()));
        if (!java.Good())
            return Fail(ec, std::errc::io_error);
        return ok || Fail(ec, std::errc::not_supported);
    }
};
} // namespace

bool PadEvent(FAndroidWindowSource& source, const AInputEvent* event) noexcept
{
    const int id = AInputEvent_getDeviceId(event);
    const int flags = AInputEvent_getSource(event);
    const int type = AInputEvent_getType(event);
    const bool gamepad = (flags & AINPUT_SOURCE_GAMEPAD) == AINPUT_SOURCE_GAMEPAD;
    const bool stick = (flags & AINPUT_SOURCE_JOYSTICK) == AINPUT_SOURCE_JOYSTICK;
    if (id < 0 || (type != AINPUT_EVENT_TYPE_KEY && !(type == AINPUT_EVENT_TYPE_MOTION && stick)))
        return false;
    try
    {
        std::lock_guard lock(source.PadMutex);
        // Some D-pads send separate keyboard-source keys. Accept those only
        // from a known controller, leaving other keyboards and remotes alone.
        if (!source.ReadPads || (!gamepad && !stick && !source.Pads.contains(id)))
            return false;
        if (type == AINPUT_EVENT_TYPE_KEY)
        {
            const int action = AKeyEvent_getAction(event);
            if (action != AKEY_EVENT_ACTION_DOWN && action != AKEY_EVENT_ACTION_UP)
                return false;
            const auto key = AKeyEvent_getKeyCode(event);
            const auto bit = KeyButton(key);
            if (!bit && key != AKEYCODE_BUTTON_L2 && key != AKEYCODE_BUTTON_R2)
                return false;
            auto& sample = source.Pads[id];
            const bool pressed = action == AKEY_EVENT_ACTION_DOWN;
            if (key == AKEYCODE_BUTTON_L2) sample.LeftTrigger = pressed;
            else if (key == AKEYCODE_BUTTON_R2) sample.RightTrigger = pressed;
            else if (pressed) sample.State.Buttons |= bit;
            else sample.State.Buttons &= ~bit;
            return true;
        }
        const int action = AMotionEvent_getAction(event) & AMOTION_EVENT_ACTION_MASK;
        if (action == AMOTION_EVENT_ACTION_CANCEL)
        {
            auto& sample = source.Pads[id];
            const auto connection = sample.State.Id;
            sample = {};
            sample.State.Id = connection;
            return true;
        }
        if (action != AMOTION_EVENT_ACTION_MOVE || !AMotionEvent_getPointerCount(event))
            return false;
        Joystick(source.Pads[id], event);
        return true;
    }
    catch (...) { return false; }
}

std::unique_ptr<FInputDriver> OpenInputDriver(std::error_code& ec)
{
    auto* source = AndroidSource();
    if (!source)
    {
        Fail(ec, std::errc::operation_not_permitted);
        return {};
    }
    FJavaInput java(source->Activity);
    if (!java.Good())
    {
        Fail(ec, std::errc::not_supported);
        return {};
    }
    return std::make_unique<FAndroidInput>(*source);
}
} // namespace Maho::HAL::Detail
