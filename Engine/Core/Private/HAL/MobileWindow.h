#pragma once
#include "WindowInternal.h"
#include <atomic>
#include <condition_variable>
#include <cmath>
#include <utility>

namespace Maho::HAL::Detail
{
// Lifetime is tied to one NativeActivity / UIKit application. The OS producer
// copies data only while a driver is attached. Lifecycle events still belong
// to the host. No plugin code runs on the input producer.
class FMobileWindowSource
{
public:
    void Attach(FWindowEvents& events) noexcept
    {
        std::lock_guard lock(Mutex);
        ++Session;
        Sink = &events;
        Woken = false;
        if (Id && !Stopped)
            Publish(EWindowEvent::Created);
        if (Stopped)
            Publish(EWindowEvent::Quit);
    }

    void Detach() noexcept
    {
        std::lock_guard lock(Mutex);
        Sink = nullptr;
    }

    // One platform producer; retire the old surface before handing control
    // back to the OS. A synchronous visitor may still hold its short borrow.
    void Update(void* window, void* view, FWindowMetrics metrics, bool replace = false,
                bool background = false, bool active = true, bool visible = true) noexcept
    {
        std::unique_lock lock(Mutex);
        if (Id && (replace || Window != window || View != view))
        {
            // Seal access before notifying consumers. The OS may be waiting
            // for this call, so drain independently of event delivery.
            const auto surface = Sink ? Sink->Surfaces.Lost(Id) : nullptr;
            if (!Stopped)
                Publish(EWindowEvent::Destroyed);
            ++Session;
            Id = 0;
            Window = View = nullptr;
            lock.unlock();
            { std::lock_guard drain(Borrow); }
            if (surface) surface->WaitForReturn();
            lock.lock();
        }
        if (!window) return;
        if (Stopped)
        {
            // RequestExit starts withdrawal on either thread. A later
            // iOS background notification still needs the owner's return.
            if (background && AppleLayer && Id && Sink)
            {
                const auto surface = Sink->Surfaces.Suspend(Id);
                lock.unlock();
                if (surface) surface->WaitForReturn();
            }
            return;
        }
        const auto previous = Metrics;
        Window = window;
        View = view;
        if (PixelInsets)
            ApplyInsets(metrics);
        Metrics = metrics;
        Background = background;
        Active = active;
        Visible = visible;
        if (!Id)
        {
            static std::atomic<FWindowId> next{0};
            Id = ++next;
            Metrics.Generation = ++Generation;
            Publish(EWindowEvent::Created);
            return;
        }
        Metrics.Generation = Generation;
        RefreshSurface();
        if (previous.SafeLeft != metrics.SafeLeft || previous.SafeTop != metrics.SafeTop ||
            previous.SafeRight != metrics.SafeRight || previous.SafeBottom != metrics.SafeBottom ||
            previous.Width != metrics.Width || previous.Height != metrics.Height ||
            previous.PixelWidth != metrics.PixelWidth || previous.PixelHeight != metrics.PixelHeight ||
            previous.Scale != metrics.Scale)
            Publish(EWindowEvent::Resized);
        if (previous.Focused != metrics.Focused)
            Publish(metrics.Focused ? EWindowEvent::FocusGained : EWindowEvent::FocusLost);
        if (Background && AppleLayer && Sink)
        {
            const auto surface = Sink->Surfaces.Suspend(Id);
            lock.unlock();
            if (surface) surface->WaitForReturn();
        }
    }

    // Android layout and surface notifications may arrive in either order.
    // Insets describe the host view and remain valid across surface replacement.
    void SetHostInsets(int left, int top, int right, int bottom) noexcept
    {
        std::lock_guard lock(Mutex);
        if (!Sink || Stopped) return;
        PixelInsets = FInsets{left, top, right, bottom};
        if (!Id) return;
        const auto previous = Metrics;
        ApplyInsets(Metrics);
        RefreshSurface();
        if (previous.SafeLeft != Metrics.SafeLeft || previous.SafeTop != Metrics.SafeTop ||
            previous.SafeRight != Metrics.SafeRight || previous.SafeBottom != Metrics.SafeBottom)
            Publish(EWindowEvent::Resized);
    }

    // All records from one native callback share this ticket, even when a
    // keyboard layout lookup spans a concurrent detach and reattach.
    std::uint64_t BeginInput(void* expected = nullptr) noexcept
    {
        std::lock_guard lock(Mutex);
        return Sink && !Stopped && Id && (!expected || Window == expected) ? Session : 0;
    }

    void Input(std::uint64_t session, FWindowEvent event) noexcept
    {
        std::lock_guard lock(Mutex);
        if (!Sink || !Id || Stopped || session != Session)
            return;
        event.Window = Id;
        Sink->Push(std::move(event));
        Ready.notify_one();
    }

    void Stop() noexcept
    {
        std::lock_guard lock(Mutex);
        if (!std::exchange(Stopped, true))
        {
            // RequestExit can run on the consumer. It only starts withdrawal.
            // The actual OS window removal still drains any outstanding use.
            if (Sink && Id) Sink->Surfaces.Retire(Id);
            Publish(EWindowEvent::Quit);
        }
        Ready.notify_one();
    }

    void Wait(std::chrono::milliseconds timeout) noexcept
    {
        std::unique_lock lock(Mutex);
        Ready.wait_for(lock, timeout, [&] { return Stopped || Woken || Sink->Pending(); });
        Woken = false;
    }

    void Wake() noexcept
    {
        std::lock_guard lock(Mutex);
        Woken = true;
        Ready.notify_one();
    }

    bool GetMetrics(FWindowId id, FWindowMetrics& out, std::error_code& ec) noexcept
    {
        std::lock_guard lock(Mutex);
        if (Stopped || !Id || Id != id)
            return Fail(ec, std::errc::no_such_file_or_directory);
        out = Metrics;
        return true;
    }

    bool CurrentDisplay(std::vector<FDisplayInfo>& out, std::error_code& ec)
    {
        std::lock_guard lock(Mutex);
        if (Stopped || !Id)
            return Fail(ec, std::errc::resource_unavailable_try_again);
        const FWindowRect bounds{0, 0, Metrics.Width, Metrics.Height};
        const int x = static_cast<int>(std::ceil(Metrics.SafeLeft)), y = static_cast<int>(std::ceil(Metrics.SafeTop));
        const FWindowRect work{x, y, std::max(0, Metrics.Width - x - static_cast<int>(std::ceil(Metrics.SafeRight))),
                                     std::max(0, Metrics.Height - y - static_cast<int>(std::ceil(Metrics.SafeBottom)))};
        out.push_back({"Host", bounds, work, Metrics.Scale, true});
        return true;
    }

    bool AcquireSurface(EWindowPlatform platform, FWindowId id, void* layer,
                        FWindowSurface& out, std::error_code& ec)
    {
        std::lock_guard lock(Mutex);
        if (!Sink || Stopped || !Id || Id != id)
            return Fail(ec, std::errc::no_such_file_or_directory);
        if (Background)
            return Fail(ec, std::errc::resource_unavailable_try_again);
        const bool apple = platform == EWindowPlatform::IOS;
        FNativeWindow native{platform, apple ? nullptr : Window, nullptr, nullptr, Generation, layer};
        if (!Sink->Surfaces.Acquire(id, native, Metrics, Visible, false, Background, out, ec, Active))
            return false;
        AppleLayer = apple;
        return true;
    }

    bool Visit(EWindowPlatform platform, FWindowId id, const FWindowVisitor& visitor, std::error_code& ec)
    {
        std::lock_guard borrow(Borrow);
        std::unique_lock lock(Mutex);
        if (Stopped || !Id || Id != id)
            return Fail(ec, std::errc::no_such_file_or_directory);
        FNativeWindow native{platform, Window, nullptr, View, Generation};
        lock.unlock();
        visitor(native);
        return true;
    }

private:
    bool Visible = true, Background = false, Active = true, AppleLayer = false;
    void RefreshSurface() noexcept
    {
        if (Sink && Id)
            Sink->Surfaces.Update(Id, Metrics, Visible, false, Background, Active);
    }

    struct FInsets { int Left, Top, Right, Bottom; };
    std::optional<FInsets> PixelInsets;

    void ApplyInsets(FWindowMetrics& m) const noexcept
    {
        const auto& px = *PixelInsets;
        const double scale = m.Scale > 0 ? m.Scale : 1;
        m.SafeLeft = std::clamp(px.Left / scale, 0., double(m.Width));
        m.SafeTop = std::clamp(px.Top / scale, 0., double(m.Height));
        m.SafeRight = std::clamp(px.Right / scale, 0., m.Width - m.SafeLeft);
        m.SafeBottom = std::clamp(px.Bottom / scale, 0., m.Height - m.SafeTop);
    }

    void Publish(EWindowEvent type) noexcept
    {
        if (Sink)
        {
            Sink->Push({type, Id, Metrics});
            Ready.notify_one();
        }
    }

    std::mutex Borrow;
    std::mutex Mutex;
    std::condition_variable Ready;
    bool Woken = false, Stopped = false;
    FWindowEvents* Sink = nullptr;
    FWindowId Id = 0;
    std::uint64_t Session = 0;
    std::uint64_t Generation = 0;
    void* Window = nullptr;
    void* View = nullptr;
    FWindowMetrics Metrics{};
};

class FMobileWindowDriver : public FWindowDriver
{
public:
    FMobileWindowDriver(FMobileWindowSource& source, FWindowEvents& events) : Source(source)
    {
        Source.Attach(events);
    }
    ~FMobileWindowDriver() override { Source.Detach(); }
    bool Create(FWindowId, const FWindowDesc&, std::error_code& ec) override
    { return Fail(ec, std::errc::not_supported); }
    bool Destroy(FWindowId, std::error_code& ec) override
    { return Fail(ec, std::errc::not_supported); }
    bool SetTitle(FWindowId, std::string_view, std::error_code& ec) override
    { return Fail(ec, std::errc::not_supported); }
    bool SetSize(FWindowId, int, int, std::error_code& ec) override
    { return Fail(ec, std::errc::not_supported); }
    bool SetPosition(FWindowId, int, int, std::error_code& ec) override
    { return Fail(ec, std::errc::not_supported); }
    bool SetVisible(FWindowId, bool, std::error_code& ec) override
    { return Fail(ec, std::errc::not_supported); }
    bool SetFullscreen(FWindowId, bool, std::error_code& ec) override
    { return Fail(ec, std::errc::not_supported); }
    bool GetDisplays(std::vector<FDisplayInfo>& out, std::error_code& ec) override
    { return Source.CurrentDisplay(out, ec); }
    bool SetCursorOptions(FWindowId, FCursorOptions, std::error_code& ec) override
    { return Fail(ec, std::errc::not_supported); }
    bool GetMetrics(FWindowId id, FWindowMetrics& out, std::error_code& ec) override
    { return Source.GetMetrics(id, out, ec); }
    bool Pump(std::chrono::milliseconds timeout, std::error_code&) override
    { Source.Wait(timeout); return true; }
    bool Wake(std::error_code&) noexcept override
    { Source.Wake(); return true; }
protected:
    FMobileWindowSource& Source;
};
} // namespace Maho::HAL::Detail
