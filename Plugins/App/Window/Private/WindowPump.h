// Adapted from Maho2 Platform (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
#pragma once

#include <Core/HAL/Window.h>
#include <Runtime/Async/ThreadedServer.h>
#include <Runtime/Async/EventChannel.h>

#include <atomic>
#include <mutex>
#include <thread>

namespace Maho::WindowPrivate
{
inline bool Error(std::error_code& ec, std::errc reason)
{
    ec = std::make_error_code(reason);
    return false;
}

// The HAL owns the sole event buffer. No plugin-side task queue or native
// callbacks. On a dedicated owner only Poll crosses the pump thread boundary.
class FWindowPump
{
public:
    bool IsOpen() const noexcept { return Opened; }
    bool Failed() const noexcept { return Retired.load(); }
    bool Check(std::error_code& ec) const
    {
        if (!Failed()) return true;
        ec = Fault; // published before Retired, never modified again
        return false;
    }
    bool IsStopping() const noexcept { return Stopping.load(); }
    void Stop() noexcept
    {
        Stopping.store(true);
        // Seal immediately, even if the native owner is inside a modal
        // message loop. Retirement owns all subsequent calls once published.
        std::lock_guard lock(Gate);
        if (Opened && !Retired.load()) (void)System.RequestSurfaceStop();
    }

    bool Drained() noexcept
    {
        if (Dedicated) return Server.IsIdle();
        return !Opened || System.RequestSurfaceStop();
    }

    // Called by the module manager only after stop and all service returns.
    void Shutdown()
    {
        Server.Shutdown();
        if (!Dedicated) System.Close();
    }

    bool Open(bool useAsync, std::error_code& ec)
    {
        if (Opened) return Check(ec);
        if (useAsync)
        {
            bool attempted = false;
            try
            {
                if (Server.Initialize() && Server.Invoke([&] {
                    attempted = true;
                    if (!System.Open(ec)) return false;
                    if (Continue()) return true;
                    System.Close();
                    return Error(ec, std::errc::operation_canceled);
                }))
                {
                    Dedicated = Opened = true;
                    return true;
                }
            }
            catch (const std::system_error&)
            {
                if (attempted)
                {
                    Server.Shutdown();
                    throw;
                }
            }
            Server.Shutdown();
            // AppKit and the mobile hosts require the application thread.
            // Do not retry real display, resource or configuration errors.
            if (attempted && ec != std::errc::operation_not_permitted) return false;
        }
        Opened = System.Open(ec);
        return Opened;
    }

    template<class F>
    bool Call(std::error_code& ec, F&& operation)
    {
        if (!Opened) return Error(ec, std::errc::bad_file_descriptor);
        if (!Dedicated) return operation(System);
        return Server.Invoke([&] { return Check(ec) && operation(System); });
    }

    // Do not invoke synchronous commands behind a modal resize from a poll.
    // Send the result back as data, ahead of subsequent native notifications.
    bool Restore(HAL::FWindowId id, HAL::FCursorOptions options, std::error_code& ec)
    {
        if (!Dedicated) return System.SetCursorOptions(id, options, ec);
        PostUpdate(id, true, options);
        return false; // confirmation is consumed in the next batch
    }

    void Refresh(HAL::FWindowId id, HAL::FWindowMetrics& metrics)
    {
        if (Dedicated)
            PostUpdate(id, false, {});
        else
        {
            std::error_code ec;
            HAL::FWindowMetrics current{};
            if (System.GetMetrics(id, current, ec)) metrics = current;
        }
    }

    bool Drain(std::vector<HAL::FWindowEvent>& out, std::error_code& ec)
    {
        out.clear();
        if (!Opened) return true;
        if (!Dedicated && !System.Pump(std::chrono::milliseconds::zero(), ec)) return false;
        // Never hold Gate across native dispatch. Its only producer-side use
        // is retiring the source after admission closes or the pump fails.
        std::lock_guard lock(Gate);
        if (!Check(ec)) return false;
        if (Dedicated && !Updates.Empty()) Updates.Drain(out);
        // Reserve a destination before consuming each record, so even a
        // failed allocation cannot drop the only Created or Quit. Return
        // the complete prefix when memory for a larger batch is unavailable.
        while (out.size() < 4096)
        {
            try { out.emplace_back(); }
            catch (const std::bad_alloc&)
            {
                if (out.empty()) throw;
                break;
            }
            if (System.Poll(out.back())) continue;
            out.pop_back();
            break;
        }
        return true;
    }

private:
    HAL::FWindowSystem System;
    FThreadedServer Server{"Window"};
    std::atomic<bool> Stopping{false};
    bool Opened = false, Dedicated = false;
    std::mutex Gate;
    std::error_code Fault;
    std::atomic<bool> Retired{false};
    TMailbox<HAL::FWindowEvent> Updates;

    void PostUpdate(HAL::FWindowId id, bool capture, HAL::FCursorOptions options)
    {
        if (!Server.TryPost([this, id, capture, options] {
            if (Stopping.load() || Failed()) return;
            using E = HAL::EWindowEvent;
            std::error_code ec;
            HAL::FWindowEvent event{E::Resized, id};
            if (capture)
                event.Type = System.SetCursorOptions(id, options, ec) ? E::CaptureGained : E::CaptureLost;
            else if (!System.GetMetrics(id, event.Metrics, ec))
                return; // the window may have already been retired
            event.TimestampNs = std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now().time_since_epoch()).count();
            Updates.Push(std::move(event));
        })) throw std::logic_error("Window owner rejected a state update");
    }

    bool Continue() noexcept
    {
        if (Stopping.load()) return false;
        try { return Server.TryPost([this] { PumpOnce(); }); }
        catch (...) { return false; }
    }

    void PumpOnce() noexcept
    {
        using namespace std::chrono;
        std::error_code ec;
        try
        {
            // Post a single bounded pass so queued Invoke commands can run.
            // HAL deliberately skips its wait while copied events are unread.
            // Throttle that path even if a project temporarily stops polling.
            const auto start = steady_clock::now();
            if (!Stopping.load() && System.Pump(milliseconds(8), ec))
            {
                std::this_thread::sleep_until(start + milliseconds(1));
                if (Continue()) return;
            }
        }
        catch (...) { ec = std::make_error_code(std::errc::io_error); }
        // The runtime closes this module's post admission immediately after
        // RequestStop. Close here on the owner, never via a late cleanup post.
        {
            std::lock_guard lock(Gate);
            Fault = ec ? ec : std::make_error_code(std::errc::operation_canceled);
            Retired.store(true);
        }
        // Keep the native owner dispatching until the rendering owner
        // releases its last platform reference. In particular a Win32
        // swapchain teardown may itself send synchronous window messages.
        while (!System.RequestSurfaceStop())
        {
            try { (void)System.Pump(milliseconds(4), ec); }
            catch (...) {}
            std::this_thread::sleep_for(milliseconds(1));
        }
        System.Close();
    }
};
} // namespace Maho::WindowPrivate
