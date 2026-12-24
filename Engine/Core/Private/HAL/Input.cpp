#include "InputInternal.h"
#include <Core/Diagnostics/Fatal.h>
#include <atomic>
#include <cmath>
#include <thread>
#include <utility>

namespace Maho::HAL
{
namespace
{
std::atomic_flag Opened = ATOMIC_FLAG_INIT;

bool Error(std::error_code& ec, std::errc code) noexcept
{
    ec = std::make_error_code(code);
    return false;
}

template<class F>
bool Checked(std::error_code& ec, F&& operation) noexcept
{
    ec.clear();
    try
    {
        if (operation())
        {
            ec.clear();
            return true;
        }
        if (!ec) return Error(ec, std::errc::io_error);
        return false;
    }
    catch (const std::bad_alloc&) { return Error(ec, std::errc::not_enough_memory); }
    catch (const std::system_error& e) { ec = e.code(); return false; }
    catch (...) { return Error(ec, std::errc::io_error); }
}
} // namespace

FGamepadId Detail::NextGamepadId() noexcept
{
    static std::atomic<FGamepadId> last{0};
    return last.fetch_add(1, std::memory_order_relaxed) + 1;
}

struct FInputDevices::FImpl
{
    std::thread::id Owner = std::this_thread::get_id();
    std::unique_ptr<Detail::FInputDriver> Driver;
    bool Motion = false;
    bool Busy = false;

    template<class F>
    static bool Call(FImpl* self, std::error_code& ec, F&& f)
    {
        if (!self) return Error(ec, std::errc::bad_file_descriptor);
        if (self->Owner != std::this_thread::get_id()) return Error(ec, std::errc::operation_not_permitted);
        if (self->Busy) return Error(ec, std::errc::operation_in_progress);
        self->Busy = true;
        const bool ok = Checked(ec, [&] { return f(*self->Driver); });
        self->Busy = false;
        return ok;
    }
};

FInputDevices::~FInputDevices() { Close(); }

bool FInputDevices::Open(std::error_code& ec)
{
    if (Impl || Opened.test_and_set())
        return Error(ec, std::errc::device_or_resource_busy);
    const bool ok = Checked(ec, [&] {
        auto impl = std::make_unique<FImpl>();
        impl->Driver = Detail::OpenInputDriver(ec);
        if (!impl->Driver) return false;
        Impl = impl.release();
        return true;
    });
    if (!ok) Opened.clear();
    return ok;
}

void FInputDevices::Close() noexcept
{
    if (!Impl) return;
    if (Impl->Owner != std::this_thread::get_id() || Impl->Busy)
        ReportFatal("FInputDevices must close on the owner outside device dispatch");
    delete std::exchange(Impl, nullptr);
    Opened.clear();
}

bool FInputDevices::PollGamepads(std::vector<FGamepadState>& out, std::error_code& ec)
{
    return FImpl::Call(Impl, ec, [&](auto& driver) {
        std::vector<FGamepadState> current;
        if (!driver.PollGamepads(current, ec)) return false;
        out.swap(current);
        return true;
    });
}

bool FInputDevices::SetMotionEnabled(bool enabled, std::error_code& ec)
{
    return FImpl::Call(Impl, ec, [&](auto& driver) {
        if (Impl->Motion == enabled) return true;
        if (!driver.SetMotionEnabled(enabled, ec)) return false;
        Impl->Motion = enabled;
        return true;
    });
}

bool FInputDevices::ReadMotion(FMotionSample& out, std::error_code& ec)
{
    return FImpl::Call(Impl, ec, [&](auto& driver) {
        if (!Impl->Motion) return Error(ec, std::errc::operation_not_permitted);
        FMotionSample sample{};
        if (!driver.ReadMotion(sample, ec)) return false;
        if (!sample.HasAcceleration && !sample.HasAngularVelocity)
            return Error(ec, std::errc::resource_unavailable_try_again);
        if (!sample.TimestampNs)
            sample.TimestampNs = std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now().time_since_epoch()).count();
        out = sample;
        return true;
    });
}

bool FInputDevices::Vibrate(FGamepadId id, float low, float high, std::chrono::milliseconds duration,
                            std::error_code& ec)
{
    using namespace std::chrono;
    return FImpl::Call(Impl, ec, [&](auto& driver) {
        if (!std::isfinite(low) || !std::isfinite(high) || low < 0 || low > 1 || high < 0 || high > 1 ||
            duration < milliseconds::zero() || duration > seconds(5))
            return Error(ec, std::errc::invalid_argument);
        if ((!low && !high) || duration == milliseconds::zero())
            return driver.Vibrate(id, 0, 0, milliseconds::zero(), ec);
        return driver.Vibrate(id, low, high, duration, ec);
    });
}
} // namespace Maho::HAL
