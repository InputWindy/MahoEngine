// Adapted from Maho2 Platform (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
#pragma once

#include <Core/HAL/Window.h>
#include <Core/Module/ServiceRegistry.h>

namespace Maho
{
struct FWindowDesc
{
    std::string Title = "Maho";
    std::uint32_t Width = 1280, Height = 720;
    bool bHeadless = false, bResizable = true, bVisible = true;
};

struct FWindowState
{
    HAL::FWindowId Id = 0;
    HAL::FWindowMetrics Metrics{};
    bool bHeadless = false;
    bool bHosted = false; // system-owned surface, replaced by Created/Destroyed
    bool bShouldClose = false;
    bool bCursorLocked = false; // request survives focus loss
    bool bCaptured = false; // on mobile requires OS confirmation
};

// All operations except the cached main-window queries are serialized on the
// module startup thread. Only this service drains the native source. It never
// retains a supplied visitor. Errors return false/zero and set ec. Standard
// allocation exceptions can propagate. Existing leases may read the cache
// during stop, but commands and new event reads fail with operation_canceled.
class IWindow
{
protected:
    virtual ~IWindow() = default;

public:
    // Explicitly open for system-hosted windows. Desktop CreateWindow opens
    // lazily. A single headless context excludes native windows and has an ID
    // and metrics but no native handle, pump thread, or synthetic events.
    virtual bool Open(std::error_code& ec) = 0;
    [[nodiscard]] virtual HAL::FWindowId CreateWindow(const FWindowDesc& desc, std::error_code& ec) = 0;
    // A surface still owned by an RHI consumer starts withdrawal and
    // returns operation_in_progress. Retry after release, continuing to pump.
    virtual bool DestroyWindow(HAL::FWindowId id, std::error_code& ec) = 0;
    virtual bool SetMainWindow(HAL::FWindowId id, std::error_code& ec) = 0;
    virtual bool GetWindows(std::vector<FWindowState>& out, std::error_code& ec) const = 0;

    // Value copy, safe on any thread. A zero ID means no current main window.
    [[nodiscard]] virtual FWindowState GetMainWindow() const noexcept = 0;
    [[nodiscard]] bool HasWindow() const noexcept
    {
        const auto state = GetMainWindow();
        return state.Id && !state.bHeadless;
    }
    [[nodiscard]] bool IsHeadless() const noexcept { return GetMainWindow().bHeadless; }
    [[nodiscard]] bool IsCursorLocked() const noexcept { return GetMainWindow().bCursorLocked; }
    [[nodiscard]] bool ShouldClose() const noexcept { return GetMainWindow().bShouldClose; }
    [[nodiscard]] int GetWidth() const noexcept { return GetMainWindow().Metrics.Width; }
    [[nodiscard]] int GetHeight() const noexcept { return GetMainWindow().Metrics.Height; }

    // One owned event batch per call. Forward it by value/span to Input if
    // installed. Resize is coalesced per window. A close request never destroys
    // a window. Quit is process-wide and cannot be vetoed.
    virtual bool PollEvents(std::vector<HAL::FWindowEvent>& out, std::error_code& ec) = 0;
    virtual bool SetCloseRequested(HAL::FWindowId id, bool close, std::error_code& ec) = 0;
    virtual bool DrainDroppedFiles(std::vector<std::filesystem::path>& out, std::error_code& ec) = 0;
    virtual bool GetDisplays(std::vector<HAL::FDisplayInfo>& out, std::error_code& ec) = 0;
    virtual bool SetTitle(HAL::FWindowId id, std::string_view title, std::error_code& ec) = 0;
    virtual bool SetSize(HAL::FWindowId id, int width, int height, std::error_code& ec) = 0;
    virtual bool SetPosition(HAL::FWindowId id, int x, int y, std::error_code& ec) = 0;
    virtual bool SetVisible(HAL::FWindowId id, bool visible, std::error_code& ec) = 0;
    virtual bool SetFullscreen(HAL::FWindowId id, bool fullscreen, std::error_code& ec) = 0;
    virtual bool SetCursorLocked(HAL::FWindowId id, bool locked, std::error_code& ec) = 0;
    virtual bool SetTextInput(HAL::FWindowId id, const HAL::FTextInputState* state, std::error_code& ec) = 0;

    // Synchronous on the native owner thread. No retention, waits, re-entry,
    // exceptions, mutation of the host view or direct platform calls.
    virtual bool WithWindow(HAL::FWindowId id, const HAL::FWindowVisitor& visitor, std::error_code& ec) = 0;

    // Acquire on the window driver thread into an empty output. One owner
    // per native window. The independent Core lease can move to a rendering
    // thread and survives return of the service. See HAL::FWindowSurface.
    virtual bool AcquireSurface(HAL::FWindowId id, HAL::FWindowSurface& out, std::error_code& ec) = 0;
};

[[nodiscard]] inline TServiceLease<IWindow> GetWindow(const FServiceRegistry& services = GetServiceRegistry())
{
    return services.Acquire<IWindow>();
}
} // namespace Maho
