#pragma once
#include <Core/HAL/Window.h>
#include "WindowSurface.h"
#include <algorithm>
#include <deque>
#include <memory>
#include <mutex>
#include <optional>
#include <utility>

namespace Maho::HAL::Detail
{
inline bool Fail(std::error_code& ec, std::errc reason) noexcept
{
    ec = std::make_error_code(reason);
    return false;
}

// Native data only. No callbacks, tasks or plugin-owned captures.
class FWindowEvents
{
public:
    FSurfaceRegistry Surfaces;
    void Push(FWindowEvent event) noexcept;
    void Resync() noexcept;
    bool Poll(FWindowEvent& out) noexcept;
    bool Pending() noexcept;
private:
    static constexpr std::size_t Capacity = 4096;
    std::mutex Mutex;
    std::deque<FWindowEvent> Events;
    std::optional<std::uint64_t> LostAt;
    std::optional<std::uint64_t> QuitAt;

    static std::uint64_t Now() noexcept
    {
        return std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
    }

    static bool Control(EWindowEvent type) noexcept
    {
        return type == EWindowEvent::CloseRequested || type == EWindowEvent::Created ||
               type == EWindowEvent::Destroyed;
    }

    void DiscardSamples() noexcept
    {
        // Sample loss invalidates input state, but must not swallow an
        // outstanding close request or the identity of a system window.
        std::erase_if(Events, [](const FWindowEvent& e) { return !Control(e.Type); });
        if (!LostAt)
            LostAt = Now();
    }
};

inline void FWindowEvents::Push(FWindowEvent event) noexcept
{
    if (event.Type == EWindowEvent::Destroyed)
        Surfaces.Lost(event.Window);
    std::lock_guard lock(Mutex);
    if (QuitAt)
        return;
    if (!event.TimestampNs)
        event.TimestampNs = Now();
    if (event.Type == EWindowEvent::MouseMove || event.Type == EWindowEvent::MouseDown ||
        event.Type == EWindowEvent::MouseUp || event.Type == EWindowEvent::Wheel ||
        event.Type == EWindowEvent::RawMotion)
        if (event.Pointer == EPointerType::Unknown) event.Pointer = EPointerType::Mouse;
    // Deliver Quit once after all preceding messages. A full buffer or a
    // subsequent platform teardown cannot displace the stop notification.
    if (event.Type == EWindowEvent::Quit)
    {
        QuitAt = event.TimestampNs;
        return;
    }
    // An unattended source must not accumulate an unlimited history. Signal
    // loss before newer samples, so consumers can discard held keys/contacts.
    if (Events.size() >= Capacity)
    {
        DiscardSamples();
        if (Events.size() >= Capacity)
        {
            // Only coalesce consecutive copies of the same notification.
            // Never merge requests across a window lifetime transition.
            const auto last = std::unique(Events.begin(), Events.end(), [](const auto& a, const auto& b) {
                return a.Type == b.Type && a.Window == b.Window;
            });
            Events.erase(last, Events.end());
        }
        if (Events.size() >= Capacity)
        {
            // Only another distinct control event can displace one here.
            if (!Control(event.Type) ||
                (Events.back().Type == event.Type && Events.back().Window == event.Window))
                return;
            Events.pop_front();
        }
    }
    try { Events.push_back(std::move(event)); }
    catch (...) { DiscardSamples(); }
}

inline void FWindowEvents::Resync() noexcept
{
    std::lock_guard lock(Mutex);
    DiscardSamples();
}

inline bool FWindowEvents::Pending() noexcept
{
    std::lock_guard lock(Mutex);
    return LostAt || QuitAt || !Events.empty();
}

inline bool FWindowEvents::Poll(FWindowEvent& out) noexcept
{
    std::lock_guard lock(Mutex);
    if (LostAt)
    {
        out = {};
        out.TimestampNs = *LostAt;
        LostAt.reset();
    }
    else if (!Events.empty())
    {
        out = std::move(Events.front());
        Events.pop_front();
    }
    else if (QuitAt)
    {
        out = {EWindowEvent::Quit};
        out.TimestampNs = *QuitAt;
        QuitAt.reset();
    }
    else
        return false;
    return true;
}

class FWindowDriver
{
public:
    virtual ~FWindowDriver() = default;
    virtual bool Create(FWindowId id, const FWindowDesc& desc, std::error_code& ec) = 0;
    virtual bool Destroy(FWindowId id, std::error_code& ec) = 0;
    virtual bool SetTitle(FWindowId id, std::string_view title, std::error_code& ec) = 0;
    virtual bool SetSize(FWindowId id, int width, int height, std::error_code& ec) = 0;
    virtual bool GetDisplays(std::vector<FDisplayInfo>& out, std::error_code& ec) = 0;
    virtual bool SetPosition(FWindowId id, int x, int y, std::error_code& ec) = 0;
    virtual bool SetVisible(FWindowId id, bool visible, std::error_code& ec) = 0;
    virtual bool SetFullscreen(FWindowId id, bool fullscreen, std::error_code& ec) = 0;
    virtual bool SetTextInput(FWindowId id, const FTextInputState* state, std::error_code& ec) = 0;
    virtual bool SetCursorOptions(FWindowId id, FCursorOptions options, std::error_code& ec) = 0;
    virtual bool GetMetrics(FWindowId id, FWindowMetrics& out, std::error_code& ec) = 0;
    virtual bool AcquireSurface(FWindowId id, FWindowSurface& out, std::error_code& ec) = 0;
    virtual bool WithWindow(FWindowId id, const FWindowVisitor& visitor, std::error_code& ec) = 0;
    virtual bool Pump(std::chrono::milliseconds timeout, std::error_code& ec) = 0;
    virtual bool Wake(std::error_code& ec) noexcept = 0;
};

std::unique_ptr<FWindowDriver> OpenWindowDriver(FWindowEvents& events, std::error_code& ec);
} // namespace Maho::HAL::Detail
