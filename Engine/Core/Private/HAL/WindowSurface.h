#pragma once
#include <Core/HAL/Window.h>
#include <condition_variable>
#include <map>
#include <mutex>
#include <utility>

namespace Maho::HAL::Detail
{
// Owned by Core. No function or deleter from a plugin survives teardown.
// The registry lock precedes the per-target lock. Release takes only the
// latter, never the message-pump, host-source or platform lock.
struct FSurfaceControl
{
    std::mutex Mutex;
    std::condition_variable Changed;
    FWindowSurfaceState State;
    FNativeWindow Native;
    bool Held = false;
    bool Suspended = false;

    void Signal() noexcept
    {
        ++State.Revision;
        Changed.notify_all();
    }

    bool Revoke(bool lost = false, bool suspend = false) noexcept
    {
        std::lock_guard lock(Mutex);
        Suspended = suspend && !State.Lost;
        if (!State.Revoking || (lost && !State.Lost))
        {
            State.Revoking = true;
            State.Lost |= lost;
            Native = {};
            Signal();
        }
        return !Held;
    }

    void WaitForReturn() noexcept
    {
        std::unique_lock lock(Mutex);
        Changed.wait(lock, [&] { return !Held; });
    }
};

class FSurfaceRegistry
{
    using FControl = std::shared_ptr<FSurfaceControl>;
    mutable std::mutex Mutex;
    std::map<FWindowId, FControl> Targets;
    bool Stopping = false;

    static bool Deny(std::error_code& ec, std::errc reason) noexcept
    {
        ec = std::make_error_code(reason);
        return false;
    }

public:
    bool Has(FWindowId id) const noexcept
    {
        std::lock_guard lock(Mutex);
        return Targets.contains(id);
    }

    bool Acquire(FWindowId id, FNativeWindow native, const FWindowMetrics& metrics,
                 bool visible, bool minimized, bool background, FWindowSurface& out,
                 std::error_code& ec, bool active = true)
    {
        std::lock_guard lock(Mutex);
        if (Stopping)
            return Deny(ec, std::errc::operation_canceled);
        if (out)
            return Deny(ec, std::errc::device_or_resource_busy);
        if (!id || !metrics.Generation || native.Generation != metrics.Generation ||
            (!native.Window && !native.Layer))
            return Deny(ec, std::errc::invalid_argument);

        // Forced loss can precede the last return. Remove those tombstones
        // here without running anything on the thread that released a lease.
        std::erase_if(Targets, [](const auto& pair) {
            auto& target = *pair.second;
            std::lock_guard guard(target.Mutex);
            return target.State.Lost && !target.Held;
        });
        auto it = Targets.find(id);
        if (it == Targets.end())
            it = Targets.emplace(id, std::make_shared<FSurfaceControl>()).first;
        auto& target = *it->second;
        std::lock_guard guard(target.Mutex);
        if (target.State.Revoking && !target.Suspended)
            return Deny(ec, std::errc::operation_canceled);
        if (target.Held)
            return Deny(ec, std::errc::device_or_resource_busy);
        target.Suspended = false;
        target.State = {id, metrics, visible, minimized, background, active,
                        false, false, target.State.Revision + 1};
        target.Native = native;
        target.Held = true;
        out.Control = it->second;
        ec.clear();
        return true;
    }

    void Update(FWindowId id, const FWindowMetrics& metrics, bool visible, bool minimized,
                bool background, bool active = true) noexcept
    {
        std::lock_guard lock(Mutex);
        const auto it = Targets.find(id);
        if (it == Targets.end()) return;
        auto& target = *it->second;
        std::lock_guard guard(target.Mutex);
        auto& state = target.State;
        if (state.Revoking || state.Metrics.Generation != metrics.Generation) return;
        if (state.Metrics == metrics && state.Visible == visible && state.Minimized == minimized &&
            state.Background == background && state.Active == active) return;
        state.Metrics = metrics;
        state.Visible = visible;
        state.Minimized = minimized;
        state.Background = background;
        state.Active = active;
        target.Signal();
    }

    bool Retire(FWindowId id) noexcept
    {
        std::lock_guard lock(Mutex);
        const auto it = Targets.find(id);
        return it == Targets.end() || it->second->Revoke();
    }

    // Backgrounding on iOS retires presentation access, not the host
    // view. A new owner may attach after a return to the foreground.
    FControl Suspend(FWindowId id) noexcept
    {
        std::lock_guard lock(Mutex);
        const auto it = Targets.find(id);
        if (it == Targets.end()) return {};
        it->second->Revoke(false, true);
        return it->second;
    }

    // Native destruction may arrive before the driver can issue Destroy.
    // Mobile hosts must be able to wait even after detaching the event sink.
    FControl Lost(FWindowId id) noexcept
    {
        std::lock_guard lock(Mutex);
        const auto it = Targets.find(id);
        if (it == Targets.end()) return {};
        auto target = it->second;
        if (target->Revoke(true)) Targets.erase(it);
        return target;
    }

    bool Stop() noexcept
    {
        std::lock_guard lock(Mutex);
        Stopping = true;
        bool drained = true;
        for (auto& [id, target] : Targets)
            if (!target->Revoke()) drained = false;
        return drained;
    }
};
} // namespace Maho::HAL::Detail
