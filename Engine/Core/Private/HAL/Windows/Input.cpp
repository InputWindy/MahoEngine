#include "../InputInternal.h"

#include <windows.h>
#include <roapi.h>
#include <windows.devices.sensors.h>
#include <wrl/client.h>
#include <xinput.h>

#include <bit>
#include <numbers>

namespace Maho::HAL::Detail
{
namespace
{
namespace Sensors = ABI::Windows::Devices::Sensors;
using Microsoft::WRL::ComPtr;
using FClock = std::chrono::steady_clock;

bool Error(std::error_code& ec, std::errc code) noexcept
{
    ec = std::make_error_code(code);
    return false;
}

bool SensorError(std::error_code& ec, HRESULT result) noexcept
{
    if (result == E_ACCESSDENIED)
        return Error(ec, std::errc::permission_denied);
    if (result == REGDB_E_CLASSNOTREG || result == E_NOINTERFACE || result == E_NOTIMPL)
        return Error(ec, std::errc::not_supported);
    ec = {static_cast<int>(result), std::system_category()};
    return false;
}

template<class Factory, class Sensor, std::size_t N>
HRESULT DefaultSensor(const wchar_t (&name)[N], ComPtr<Sensor>& out) noexcept
{
    HSTRING_HEADER header{};
    HSTRING type{};
    HRESULT hr = ::WindowsCreateStringReference(name, static_cast<UINT32>(N - 1), &header, &type);
    if (FAILED(hr))
        return hr;
    ComPtr<Factory> factory;
    hr = ::RoGetActivationFactory(type, IID_PPV_ARGS(factory.GetAddressOf()));
    if (FAILED(hr))
        return hr;
    return factory->GetDefault(out.GetAddressOf());
}

HRESULT Acceleration(Sensors::IAccelerometer& sensor, FMotionSample& out) noexcept
{
    ComPtr<Sensors::IAccelerometerReading> reading;
    HRESULT hr = sensor.GetCurrentReading(reading.GetAddressOf());
    if (FAILED(hr) || !reading)
        return hr;
    double x, y, z;
    if (FAILED(hr = reading->get_AccelerationX(&x)) ||
        FAILED(hr = reading->get_AccelerationY(&y)) ||
        FAILED(hr = reading->get_AccelerationZ(&z)))
        return hr;
    constexpr double gravity = 9.80665; // Windows reports g
    out.Acceleration = {x * gravity, y * gravity, z * gravity};
    out.HasAcceleration = true;
    return S_OK;
}

HRESULT AngularVelocity(Sensors::IGyrometer& sensor, FMotionSample& out) noexcept
{
    ComPtr<Sensors::IGyrometerReading> reading;
    HRESULT hr = sensor.GetCurrentReading(reading.GetAddressOf());
    if (FAILED(hr) || !reading)
        return hr;
    double x, y, z;
    if (FAILED(hr = reading->get_AngularVelocityX(&x)) ||
        FAILED(hr = reading->get_AngularVelocityY(&y)) ||
        FAILED(hr = reading->get_AngularVelocityZ(&z)))
        return hr;
    constexpr double radians = std::numbers::pi / 180.0;
    out.AngularVelocity = {x * radians, y * radians, z * radians};
    out.HasAngularVelocity = true;
    return S_OK;
}

std::uint32_t Buttons(WORD state) noexcept
{
    using enum EGamepadButton;
    constexpr struct { WORD Native; EGamepadButton Button; } map[] = {
        {XINPUT_GAMEPAD_A, South}, {XINPUT_GAMEPAD_B, East},
        {XINPUT_GAMEPAD_X, West}, {XINPUT_GAMEPAD_Y, North},
        {XINPUT_GAMEPAD_LEFT_SHOULDER, LeftShoulder}, {XINPUT_GAMEPAD_RIGHT_SHOULDER, RightShoulder},
        {XINPUT_GAMEPAD_LEFT_THUMB, LeftStick}, {XINPUT_GAMEPAD_RIGHT_THUMB, RightStick},
        {XINPUT_GAMEPAD_BACK, Back}, {XINPUT_GAMEPAD_START, Start},
        {XINPUT_GAMEPAD_DPAD_UP, Up}, {XINPUT_GAMEPAD_DPAD_DOWN, Down},
        {XINPUT_GAMEPAD_DPAD_LEFT, Left}, {XINPUT_GAMEPAD_DPAD_RIGHT, Right}
    };
    std::uint32_t mask = 0;
    for (const auto& entry : map)
        if (state & entry.Native)
            mask |= static_cast<std::uint32_t>(entry.Button);
    return mask;
}

float Axis(SHORT value) noexcept
{
    return value / (value < 0 ? 32768.f : 32767.f);
}

class FWindowsInput final : public FInputDriver
{
    struct FSlot
    {
        FGamepadId Id = 0;
        bool CanVibrate = false;
        FClock::time_point Stop{};
    };
    FSlot Slots[XUSER_MAX_COUNT]{};
    HMODULE Library = nullptr;
    decltype(&::XInputGetState) GetState = nullptr;
    decltype(&::XInputGetCapabilities) GetCapabilities = nullptr;
    decltype(&::XInputSetState) SetState = nullptr;

    ComPtr<Sensors::IAccelerometer> Accelerometer;
    ComPtr<Sensors::IGyrometer> Gyrometer;
    bool Runtime = false;

    void DisableMotion() noexcept
    {
        Accelerometer.Reset();
        Gyrometer.Reset();
        if (Runtime)
        {
            ::RoUninitialize();
            Runtime = false;
        }
    }

    // XInput has no duration field. Stop our own pulses on the first poll
    // after expiry and before releasing the library, never other clients' motors.
    DWORD StopPulses(bool all) noexcept
    {
        const auto now = FClock::now();
        DWORD error = ERROR_SUCCESS;
        for (DWORD index = 0; index < XUSER_MAX_COUNT; ++index)
        {
            auto& slot = Slots[index];
            if (slot.Stop == FClock::time_point{} || (!all && slot.Stop > now))
                continue;
            XINPUT_VIBRATION off{};
            const DWORD result = SetState(index, &off);
            if (result == ERROR_SUCCESS)
                slot.Stop = {};
            else if (result == ERROR_DEVICE_NOT_CONNECTED)
                slot = {};
            else
                error = result; // retain the deadline for a later retry
        }
        return error;
    }

public:
    FWindowsInput() noexcept
    {
        Library = ::LoadLibraryExW(L"xinput1_4.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!Library)
            Library = ::LoadLibraryExW(L"xinput9_1_0.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!Library)
            return;
        GetState = std::bit_cast<decltype(GetState)>(::GetProcAddress(Library, "XInputGetState"));
        GetCapabilities = std::bit_cast<decltype(GetCapabilities)>(::GetProcAddress(Library, "XInputGetCapabilities"));
        SetState = std::bit_cast<decltype(SetState)>(::GetProcAddress(Library, "XInputSetState"));
    }

    ~FWindowsInput() override
    {
        StopPulses(true);
        DisableMotion();
        if (Library)
            ::FreeLibrary(Library);
    }

    bool PollGamepads(std::vector<FGamepadState>& out, std::error_code& ec) override
    {
        if (!GetState)
            return Error(ec, std::errc::not_supported);
        DWORD error = StopPulses(false);
        for (DWORD index = 0; index < XUSER_MAX_COUNT; ++index)
        {
            auto& slot = Slots[index];
            XINPUT_STATE native{};
            const DWORD status = GetState(index, &native);
            if (status == ERROR_DEVICE_NOT_CONNECTED)
            {
                slot = {};
                continue;
            }
            if (status != ERROR_SUCCESS)
            {
                error = status;
                continue;
            }
            if (!slot.Id)
            {
                slot.Id = NextGamepadId();
                XINPUT_CAPABILITIES caps{};
                slot.CanVibrate = SetState && GetCapabilities &&
                    GetCapabilities(index, 0, &caps) == ERROR_SUCCESS &&
                    (caps.Vibration.wLeftMotorSpeed || caps.Vibration.wRightMotorSpeed);
            }

            const auto& pad = native.Gamepad;
            auto& state = out.emplace_back();
            state.Id = slot.Id;
            state.Name = "XInput " + std::to_string(index + 1);
            state.Buttons = Buttons(pad.wButtons);
            state.LeftX = Axis(pad.sThumbLX);
            state.LeftY = Axis(pad.sThumbLY);
            state.RightX = Axis(pad.sThumbRX);
            state.RightY = Axis(pad.sThumbRY);
            state.LeftTrigger = pad.bLeftTrigger / 255.f;
            state.RightTrigger = pad.bRightTrigger / 255.f;
            state.CanVibrate = slot.CanVibrate;
        }
        if (error == ERROR_SUCCESS)
            return true;
        ec = {static_cast<int>(error), std::system_category()};
        return false;
    }

    bool Vibrate(FGamepadId id, float low, float high, std::chrono::milliseconds duration,
                 std::error_code& ec) override
    {
        if (!id || !SetState)
            return Error(ec, std::errc::not_supported);
        for (DWORD index = 0; index < XUSER_MAX_COUNT; ++index)
        {
            auto& slot = Slots[index];
            if (slot.Id != id)
                continue;
            if (!slot.CanVibrate)
                return Error(ec, std::errc::not_supported);
            XINPUT_VIBRATION pulse{static_cast<WORD>(low * 65535.f + 0.5f),
                                   static_cast<WORD>(high * 65535.f + 0.5f)};
            const DWORD status = SetState(index, &pulse);
            if (status == ERROR_DEVICE_NOT_CONNECTED)
            {
                slot = {};
                break;
            }
            if (status != ERROR_SUCCESS)
            {
                ec = {static_cast<int>(status), std::system_category()};
                return false;
            }
            slot.Stop = duration.count() ? FClock::now() + duration : FClock::time_point{};
            return true;
        }
        return Error(ec, std::errc::no_such_device);
    }

    bool SetMotionEnabled(bool enabled, std::error_code& ec) override
    {
        if (!enabled)
        {
            DisableMotion();
            return true;
        }
        // Match the owner's apartment when already initialized. No subscription,
        // background thread or change to the system-wide sampling interval.
        HRESULT hr = ::RoInitialize(RO_INIT_SINGLETHREADED);
        if (hr == RPC_E_CHANGED_MODE)
            hr = ::RoInitialize(RO_INIT_MULTITHREADED);
        if (FAILED(hr))
            return SensorError(ec, hr);
        Runtime = true;
        const HRESULT accel = DefaultSensor<Sensors::IAccelerometerStatics>(
            RuntimeClass_Windows_Devices_Sensors_Accelerometer, Accelerometer);
        const HRESULT gyro = DefaultSensor<Sensors::IGyrometerStatics>(
            RuntimeClass_Windows_Devices_Sensors_Gyrometer, Gyrometer);
        if (Accelerometer || Gyrometer)
            return true;
        DisableMotion();
        if (FAILED(accel) || FAILED(gyro))
            return SensorError(ec, FAILED(accel) ? accel : gyro);
        return Error(ec, std::errc::not_supported);
    }

    bool ReadMotion(FMotionSample& out, std::error_code& ec) override
    {
        const HRESULT accel = Accelerometer ? Acceleration(*Accelerometer.Get(), out) : S_OK;
        const HRESULT gyro = Gyrometer ? AngularVelocity(*Gyrometer.Get(), out) : S_OK;
        if (!out.HasAcceleration && !out.HasAngularVelocity && (FAILED(accel) || FAILED(gyro)))
            return SensorError(ec, FAILED(accel) ? accel : gyro);
        return true; // common code supplies the sample timestamp and handles an empty read
    }
};
} // namespace

std::unique_ptr<FInputDriver> OpenInputDriver(std::error_code&)
{
    return std::make_unique<FWindowsInput>();
}
} // namespace Maho::HAL::Detail
