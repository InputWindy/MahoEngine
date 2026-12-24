#include "../InputInternal.h"
#include "../NativeError.h"

#include <fcntl.h>
#include <linux/input.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <filesystem>
#include <fstream>
#include <map>
#include <numbers>
#include <utility>

namespace Maho::HAL::Detail
{
namespace
{
namespace fs = std::filesystem;
using namespace std::chrono;

bool Error(std::error_code& ec, std::errc reason)
{
    ec = std::make_error_code(reason);
    return false;
}

template<int Count>
struct TCapabilities
{
    std::array<unsigned char, (Count + 7) / 8> Bits{};
    bool Has(int bit) const { return (Bits[bit / 8] & (1u << (bit % 8))) != 0; }
};

// Do not turn an inaccessible keyboard into a "gamepad permission denied"
// error. The kernel exports evdev capabilities as high-word-first hex masks.
bool MayMatch(const fs::path& path, bool motion)
{
    const auto root = fs::path("/sys/class/input") / path.filename() / "device";
    std::ifstream file(root / (motion ? "properties" : "capabilities/key"));
    if (!file) return true; // sysfs may be hidden in a container
    const unsigned bit = motion ? INPUT_PROP_ACCELEROMETER : BTN_GAMEPAD;
    constexpr unsigned bits = sizeof(unsigned long) * 8;
    std::vector<unsigned long> words;
    unsigned long word = 0;
    while (file >> std::hex >> word)
        words.push_back(word);
    return words.empty() || (bit / bits < words.size() &&
        (words[words.size() - 1 - bit / bits] & (1UL << (bit % bits))));
}

// evdev exposes current state through ioctls. There is no read loop, no
// exclusive grab and no history to replay after SYN_DROPPED.
struct FDevice
{
    int File = -1, Effect = -1;
    FGamepadId Id = 0;
    std::string Name;
    TCapabilities<ABS_CNT> Axes;
    bool CanVibrate = false, DeniedWrite = false;

    ~FDevice()
    {
        if (File >= 0)
        {
            if (Effect >= 0) ::ioctl(File, EVIOCRMFF, Effect);
            ::close(File);
        }
    }

    bool Open(const fs::path& path, bool motion, bool& denied)
    {
        constexpr int flags = O_CLOEXEC | O_NONBLOCK | O_NOFOLLOW;
        File = ::open(path.c_str(), O_RDONLY | flags);
        if (File < 0)
        {
            if ((errno == EACCES || errno == EPERM) && MayMatch(path, motion))
                denied = true;
            return false;
        }
        TCapabilities<INPUT_PROP_CNT> properties;
        if (::ioctl(File, EVIOCGPROP(sizeof(properties.Bits)), properties.Bits.data()) < 0 ||
            motion != properties.Has(INPUT_PROP_ACCELEROMETER) ||
            ::ioctl(File, EVIOCGBIT(EV_ABS, sizeof(Axes.Bits)), Axes.Bits.data()) < 0)
            return false;

        if (motion)
        {
            FMotionSample sample{};
            return Motion(sample);
        }

        // Only query button state on standard gamepad devices. Never sample
        // keyboard or mouse key state, even when running as a privileged user.
        TCapabilities<KEY_CNT> keys;
        if (::ioctl(File, EVIOCGBIT(EV_KEY, sizeof(keys.Bits)), keys.Bits.data()) < 0 ||
            !keys.Has(BTN_GAMEPAD))
            return false;
        char name[256]{};
        if (::ioctl(File, EVIOCGNAME(sizeof(name) - 1), name) >= 0) Name = name;
        if (Name.empty()) Name = path.filename().string();
        TCapabilities<FF_CNT> effects;
        if (::ioctl(File, EVIOCGBIT(EV_FF, sizeof(effects.Bits)), effects.Bits.data()) >= 0 &&
            effects.Has(FF_RUMBLE))
        {
            // Only ask for write access on a device advertising rumble.
            const int writable = ::open(path.c_str(), O_RDWR | flags);
            if (writable >= 0)
            {
                int count = 0;
                struct stat original{}, other{};
                if (::ioctl(writable, EVIOCGEFFECTS, &count) >= 0 && count > 0 &&
                    !::fstat(File, &original) && !::fstat(writable, &other) &&
                    original.st_dev == other.st_dev && original.st_ino == other.st_ino)
                {
                    ::close(std::exchange(File, writable));
                    CanVibrate = true;
                }
                else ::close(writable);
            }
            else DeniedWrite = errno == EACCES || errno == EPERM;
        }
        Id = NextGamepadId();
        return true;
    }

    bool Gamepad(FGamepadState& out) const
    {
        TCapabilities<KEY_CNT> keys;
        if (::ioctl(File, EVIOCGKEY(sizeof(keys.Bits)), keys.Bits.data()) < 0) return false;
        out.Id = Id;
        out.Name = Name;
        out.CanVibrate = CanVibrate;
        using B = EGamepadButton;
        const auto press = [&](B button) { out.Buttons |= static_cast<std::uint32_t>(button); };
        static constexpr std::pair<int, B> buttons[] = {
            {BTN_SOUTH, B::South}, {BTN_EAST, B::East}, {BTN_WEST, B::West}, {BTN_NORTH, B::North},
            {BTN_TL, B::LeftShoulder}, {BTN_TR, B::RightShoulder},
            {BTN_THUMBL, B::LeftStick}, {BTN_THUMBR, B::RightStick},
            {BTN_SELECT, B::Back}, {BTN_START, B::Start}, {BTN_MODE, B::Guide},
            {BTN_DPAD_UP, B::Up}, {BTN_DPAD_DOWN, B::Down},
            {BTN_DPAD_LEFT, B::Left}, {BTN_DPAD_RIGHT, B::Right}
        };
        for (auto [code, button] : buttons)
            if (keys.Has(code)) press(button);

        bool ok = true;
        const auto axis = [&](int code, bool trigger = false) -> float
        {
            if (!Axes.Has(code)) return 0;
            input_absinfo info{};
            if (::ioctl(File, EVIOCGABS(code), &info) < 0)
            {
                ok = false;
                return 0;
            }
            if (info.maximum <= info.minimum) return 0;
            const double t = std::clamp((double(info.value) - info.minimum) /
                                        (double(info.maximum) - info.minimum), 0., 1.);
            return static_cast<float>(trigger ? t : 2 * t - 1);
        };
        out.LeftX = axis(ABS_X);
        out.LeftY = -axis(ABS_Y);
        out.RightX = axis(ABS_RX);
        out.RightY = -axis(ABS_RY);
        const int left = Axes.Has(ABS_Z) ? ABS_Z : ABS_BRAKE;
        const int right = Axes.Has(ABS_RZ) ? ABS_RZ : ABS_GAS;
        out.LeftTrigger = Axes.Has(left) ? axis(left, true) : float(keys.Has(BTN_TL2));
        out.RightTrigger = Axes.Has(right) ? axis(right, true) : float(keys.Has(BTN_TR2));
        const auto x = axis(ABS_HAT0X), y = axis(ABS_HAT0Y);
        if (x < 0) press(B::Left);
        if (x > 0) press(B::Right);
        if (y < 0) press(B::Up);
        if (y > 0) press(B::Down);
        return ok;
    }

    bool Motion(FMotionSample& out) const
    {
        // INPUT_PROP_ACCELEROMETER changes resolution to counts per g
        // and counts per degree/second. Unknown resolution is not SI data.
        auto read = [&](int base, double factor, FMotionVector& vector)
        {
            double result[3]{};
            for (int i = 0; i < 3; ++i)
            {
                input_absinfo info{};
                if (!Axes.Has(base + i) || ::ioctl(File, EVIOCGABS(base + i), &info) < 0 ||
                    info.resolution <= 0) return false;
                result[i] = info.value * factor / info.resolution;
            }
            vector = {result[0], result[1], result[2]};
            return true;
        };
        out.HasAcceleration = read(ABS_X, 9.80665, out.Acceleration);
        out.HasAngularVelocity = read(ABS_RX, std::numbers::pi / 180., out.AngularVelocity);
        return out.HasAcceleration || out.HasAngularVelocity;
    }

    bool Vibrate(float low, float high, milliseconds duration, std::error_code& ec)
    {
        if (DeniedWrite) return Error(ec, std::errc::permission_denied);
        if (!CanVibrate) return Error(ec, std::errc::operation_not_supported);
        const bool play = duration != milliseconds::zero();
        if (play)
        {
            ff_effect effect{};
            effect.type = FF_RUMBLE;
            effect.id = static_cast<short>(Effect);
            effect.u.rumble.strong_magnitude = static_cast<unsigned short>(65535 * low);
            effect.u.rumble.weak_magnitude = static_cast<unsigned short>(65535 * high);
            effect.replay.length = static_cast<unsigned short>(duration.count());
            if (::ioctl(File, EVIOCSFF, &effect) < 0)
            {
                ec = LastError();
                return false;
            }
            Effect = effect.id;
        }
        if (Effect < 0) return true;
        input_event command{};
        command.type = EV_FF;
        command.code = static_cast<unsigned short>(Effect);
        command.value = play;
        if (::write(File, &command, sizeof(command)) != sizeof(command))
        {
            ec = LastError();
            return false;
        }
        return true;
    }
};

template<class F>
bool Enumerate(F&& visit, std::error_code& ec)
{
    fs::directory_iterator entries("/dev/input", ec);
    if (ec == std::errc::no_such_file_or_directory)
    {
        ec.clear(); // e.g. a headless Linux host
        return true;
    }
    if (ec) return false;
    for (const auto& entry : entries)
    {
        const auto& path = entry.path();
        if (path.filename().native().starts_with("event") && visit(path))
            break;
    }
    return true;
}

class FLinuxInput final : public FInputDriver
{
public:
    bool PollGamepads(std::vector<FGamepadState>& out, std::error_code& ec) override
    {
        // Keep descriptors for connected devices. A re-used eventN path
        // cannot reuse an old connection ID: unplug revokes the old fd.
        decltype(Gamepads) current;
        bool denied = false;
        const bool ok = Enumerate([&](const fs::path& path)
        {
            FGamepadState pad{};
            auto previous = Gamepads.extract(path);
            if (previous && previous.mapped()->Gamepad(pad))
                current.insert(std::move(previous));
            else
            {
                pad = {};
                auto device = std::make_unique<FDevice>();
                if (!device->Open(path, false, denied) || !device->Gamepad(pad)) return false;
                current.emplace(path, std::move(device));
            }
            out.push_back(std::move(pad));
            return false;
        }, ec);
        if (!ok) return false;
        Gamepads.swap(current);
        if (denied && out.empty()) return Error(ec, std::errc::permission_denied);
        return true;
    }

    bool SetMotionEnabled(bool enabled, std::error_code& ec) override
    {
        if (!enabled)
        {
            Sensor.reset();
            return true;
        }
        bool denied = false;
        if (!Enumerate([&](const fs::path& path)
        {
            auto device = std::make_unique<FDevice>();
            if (!device->Open(path, true, denied)) return false;
            Sensor = std::move(device);
            return true;
        }, ec)) return false;
        return Sensor || Error(ec, denied ? std::errc::permission_denied : std::errc::no_such_device);
    }

    bool ReadMotion(FMotionSample& out, std::error_code& ec) override
    {
        if (Sensor && Sensor->Motion(out)) return true;
        Sensor.reset();
        if (!SetMotionEnabled(true, ec)) return false;
        return Sensor->Motion(out) || Error(ec, std::errc::resource_unavailable_try_again);
    }

    bool Vibrate(FGamepadId id, float low, float high, milliseconds duration, std::error_code& ec) override
    {
        if (!id) return Error(ec, std::errc::operation_not_supported);
        for (const auto& [path, device] : Gamepads)
            if (device->Id == id)
                return device->Vibrate(low, high, duration, ec);
        return Error(ec, std::errc::no_such_device);
    }

private:
    std::map<fs::path, std::unique_ptr<FDevice>> Gamepads;
    std::unique_ptr<FDevice> Sensor;
};
} // namespace

std::unique_ptr<FInputDriver> OpenInputDriver(std::error_code&)
{
    return std::make_unique<FLinuxInput>();
}
} // namespace Maho::HAL::Detail
