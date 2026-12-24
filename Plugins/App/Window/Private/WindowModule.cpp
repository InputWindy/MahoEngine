// Adapted from Maho2 Platform (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
#include <Core/Module/Module.h>
#include <Window/IWindow.h>
#include "WindowPump.h"

#include <algorithm>
#include <limits>
#include <map>
#include <utility>

namespace
{
using namespace Maho;
using namespace Maho::WindowPrivate;
using HAL::FWindowId;
using HAL::FWindowEvent;
using E = HAL::EWindowEvent;

constexpr HAL::FCursorOptions Locked{false, true, true, true};

class FWindowModule final : public IModule, public IWindow
{
public:
    bool Startup(FModuleContext& context) override
    {
        // A standalone module host has no engine scheduler. It dispatches
        // synchronously on the thread that installed the service.
        auto runtime = context.Services.Acquire<IAsyncRuntime>();
        if (runtime)
        {
            // FThreadedServer and TMailbox resolve through the default root.
            // Never post into another host's similarly named module.
            auto root = GetService<IAsyncRuntime>();
            UseAsync = root && &*root == &*runtime && runtime->ForModule(MAHO_LOGICAL_MODULE_NAME);
        }
        return context.Services.Register<IWindow>(this);
    }

    void RequestStop(FModuleContext&) noexcept override { Pump.Stop(); }

    EModuleStopStatus PollStop(FModuleContext&) noexcept override
    {
        return Pump.Drained() ? EModuleStopStatus::Ready : EModuleStopStatus::Pending;
    }

    void Shutdown(FModuleContext&) noexcept override { Pump.Shutdown(); }

    bool Open(std::error_code& ec) override
    {
        if (!Check(ec)) return false;
        if (Headless()) return Error(ec, std::errc::device_or_resource_busy);
        Windows.reserve(1); // allow a system-created surface without allocating during dispatch
        return Pump.Open(UseAsync, ec);
    }

    FWindowId CreateWindow(const FWindowDesc& desc, std::error_code& ec) override
    {
        if (!Check(ec)) return 0;
        if (!desc.Width || !desc.Height || desc.Width > 32767 || desc.Height > 32767)
        {
            Error(ec, std::errc::invalid_argument);
            return 0;
        }
        if (Headless() || (desc.bHeadless && Pump.IsOpen()))
        {
            Error(ec, std::errc::device_or_resource_busy);
            return 0;
        }
        // Reserve before creating native resources. Desktop IDs arrive
        // synchronously, while a system-hosted surface arrives via Created.
        Windows.reserve(Windows.size() + 1);
        FWindowState state;
        if (desc.bHeadless)
        {
            state.Id = HeadlessId--;
            state.bHeadless = true;
            auto& m = state.Metrics;
            m.Width = m.PixelWidth = static_cast<int>(desc.Width);
            m.Height = m.PixelHeight = static_cast<int>(desc.Height);
            m.Generation = state.Id;
        }
        else
        {
            if (!Open(ec)) return 0;
            HAL::FWindowDesc native{desc.Title, static_cast<int>(desc.Width), static_cast<int>(desc.Height),
                                    desc.bResizable, desc.bVisible};
            if (!Pump.Call(ec, [&](auto& system) {
                state.Id = system.Create(native, ec);
                if (!state.Id) return false;
                if (system.GetMetrics(state.Id, state.Metrics, ec)) return true;
                std::error_code cleanup;
                if (!system.Destroy(state.Id, cleanup)) ec = cleanup;
                return false;
            })) return 0;
            Desktop = true;
        }
        Add(state);
        Publish();
        return state.Id;
    }

    bool DestroyWindow(FWindowId id, std::error_code& ec) override
    {
        auto* state = Lookup(id, ec);
        if (!state) return false;
        if (state->bHosted) return Error(ec, std::errc::not_supported);
        if (!state->bHeadless && !Pump.Call(ec, [&](auto& system) { return system.Destroy(id, ec); }))
            return false;
        Remove(id);
        Publish();
        return true;
    }

    bool SetMainWindow(FWindowId id, std::error_code& ec) override
    {
        if (!Lookup(id, ec)) return false;
        MainId = id;
        Publish();
        return true;
    }

    FWindowState GetMainWindow() const noexcept override
    {
        if (Pump.Failed())
        {
            FWindowState closed;
            closed.bShouldClose = true;
            return closed;
        }
        std::lock_guard lock(CacheMutex);
        return Published;
    }

    bool GetWindows(std::vector<FWindowState>& out, std::error_code& ec) const override
    {
        if (!Check(ec)) return false;
        out = Windows;
        return true;
    }

    bool PollEvents(std::vector<FWindowEvent>& out, std::error_code& ec) override
    {
        if (!Check(ec)) return false;
        if (!Pump.Drain(out, ec)) return false;
        if (out.empty()) return true;
        // Commit all lifecycle transitions before copying paths or posting
        // focus work. Failure in either must not swallow a later Quit.
        for (const auto& event : out) Apply(event);
        Publish();

        std::map<FWindowId, std::size_t> lastResize;
        for (std::size_t index = 0; index < out.size(); ++index)
        {
            const auto& event = out[index];
            if (event.Type == E::Resized) lastResize[event.Window] = index;
            if (event.Type == E::FilesDropped)
                Dropped.insert(Dropped.end(), event.Paths.begin(), event.Paths.end());
        }
        if (!lastResize.empty())
        {
            std::size_t keep = 0;
            for (std::size_t i = 0; i < out.size(); ++i)
            {
                if (out[i].Type == E::Resized && lastResize.at(out[i].Window) != i) continue;
                if (keep != i) out[keep] = std::move(out[i]);
                ++keep;
            }
            out.resize(keep);
        }
        // A focus gain may already have been superseded by a loss or
        // destruction later in this batch. Only act on the final state.
        for (auto& state : Windows)
        {
            if (Quit || state.bHeadless) continue;
            const bool reset = std::any_of(out.begin(), out.end(), [&](const auto& e) {
                return e.Type == E::Resync && (!e.Window || e.Window == state.Id);
            });
            if (reset) Pump.Refresh(state.Id, state.Metrics);
            if (state.bCursorLocked && state.Metrics.Focused && !state.bCaptured &&
                (reset || std::any_of(out.begin(), out.end(), [&](const auto& e) {
                    return e.Type == E::FocusGained && e.Window == state.Id;
                })))
            {
                std::error_code error;
                state.bCaptured = Pump.Restore(state.Id, Locked, error) && !state.bHosted;
            }
        }
        Publish();
        return true;
    }

    bool SetCloseRequested(FWindowId id, bool close, std::error_code& ec) override
    {
        auto* state = Lookup(id, ec);
        if (!state) return false;
        if (Quit && !close) return Error(ec, std::errc::operation_canceled);
        state->bShouldClose = close;
        Publish();
        return true;
    }

    bool DrainDroppedFiles(std::vector<std::filesystem::path>& out, std::error_code& ec) override
    {
        if (!Check(ec)) return false;
        out.clear();
        out.swap(Dropped);
        return true;
    }

    bool GetDisplays(std::vector<HAL::FDisplayInfo>& out, std::error_code& ec) override
    {
        return Open(ec) && Pump.Call(ec, [&](auto& system) { return system.GetDisplays(out, ec); });
    }

    bool SetTitle(FWindowId id, std::string_view title, std::error_code& ec) override
    {
        return Native(id, ec, [&](auto& system) { return system.SetTitle(id, title, ec); });
    }

    bool SetSize(FWindowId id, int width, int height, std::error_code& ec) override
    {
        return Native(id, ec, [&](auto& system) { return system.SetSize(id, width, height, ec); });
    }

    bool SetPosition(FWindowId id, int x, int y, std::error_code& ec) override
    {
        return Native(id, ec, [&](auto& system) { return system.SetPosition(id, x, y, ec); });
    }

    bool SetVisible(FWindowId id, bool visible, std::error_code& ec) override
    {
        return Native(id, ec, [&](auto& system) { return system.SetVisible(id, visible, ec); });
    }

    bool SetFullscreen(FWindowId id, bool fullscreen, std::error_code& ec) override
    {
        return Native(id, ec, [&](auto& system) { return system.SetFullscreen(id, fullscreen, ec); });
    }

    bool SetCursorLocked(FWindowId id, bool locked, std::error_code& ec) override
    {
        auto* state = Lookup(id, ec);
        if (!state) return false;
        // A background window remembers the request, without taking the
        // foreground application's pointer. Loss of focus is handled by HAL.
        const bool apply = !state->bHeadless && (!locked || state->Metrics.Focused);
        if (apply && !Pump.Call(ec, [&](auto& system) {
            return system.SetCursorOptions(id, locked ? Locked : HAL::FCursorOptions{}, ec);
        })) return false;
        state->bCursorLocked = locked;
        state->bCaptured = locked && apply && !state->bHosted;
        Publish();
        return true;
    }

    bool SetTextInput(FWindowId id, const HAL::FTextInputState* edit, std::error_code& ec) override
    {
        return Native(id, ec, [&](auto& system) { return system.SetTextInput(id, edit, ec); });
    }

    bool AcquireSurface(FWindowId id, HAL::FWindowSurface& out, std::error_code& ec) override
    {
        return Native(id, ec, [&](auto& system) { return system.AcquireSurface(id, out, ec); });
    }

    bool WithWindow(FWindowId id, const HAL::FWindowVisitor& visitor, std::error_code& ec) override
    {
        if (!Check(ec)) return false;
        struct FVisitScope
        {
            bool& Flag;
            ~FVisitScope() { Flag = false; }
        };
        return Native(id, ec, [&](auto& system) {
            FVisitScope guard{Visiting};
            Visiting = true;
            return system.WithWindow(id, visitor, ec);
        });
    }

private:
    const std::thread::id Driver = std::this_thread::get_id();
    FWindowPump Pump;
    bool UseAsync = false, Desktop = false, Quit = false, Visiting = false;
    FWindowId MainId = 0;
    FWindowId HeadlessId = std::numeric_limits<FWindowId>::max();
    std::vector<FWindowState> Windows;
    std::vector<std::filesystem::path> Dropped;
    mutable std::mutex CacheMutex;
    FWindowState Published{};

    bool Check(std::error_code& ec) const
    {
        ec.clear();
        if (Driver != std::this_thread::get_id()) return Error(ec, std::errc::operation_not_permitted);
        if (Visiting) return Error(ec, std::errc::operation_in_progress);
        if (Pump.IsStopping()) return Error(ec, std::errc::operation_canceled);
        return Pump.Check(ec);
    }

    bool Headless() const { return !Windows.empty() && Windows.front().bHeadless; }

    FWindowState* Find(FWindowId id)
    {
        for (auto& window : Windows)
            if (window.Id == id) return &window;
        return nullptr;
    }

    FWindowState* Lookup(FWindowId id, std::error_code& ec)
    {
        if (!Check(ec)) return nullptr;
        auto* state = Find(id);
        if (!state) Error(ec, id ? std::errc::no_such_file_or_directory : std::errc::invalid_argument);
        return state;
    }

    template<class F>
    bool Native(FWindowId id, std::error_code& ec, F&& operation)
    {
        const auto* state = Lookup(id, ec);
        if (!state) return false;
        if (state->bHeadless) return Error(ec, std::errc::not_supported);
        return Pump.Call(ec, std::forward<F>(operation));
    }

    void Add(FWindowState state)
    {
        state.bShouldClose = Quit;
        Windows.push_back(state);
        if (!MainId) MainId = state.Id;
    }

    void Remove(FWindowId id)
    {
        std::erase_if(Windows, [id](const auto& state) { return state.Id == id; });
        if (id == MainId) MainId = Windows.empty() ? 0 : Windows.front().Id;
    }

    void Publish()
    {
        auto* state = Find(MainId);
        std::lock_guard lock(CacheMutex);
        Published = state ? *state : FWindowState{};
        Published.bShouldClose |= Quit;
    }

    void Apply(const FWindowEvent& e)
    {
        if (e.Type == E::Quit)
        {
            Quit = true;
            for (auto& state : Windows) state.bShouldClose = true;
            return;
        }
        if (e.Type == E::Resync)
        {
            for (auto& state : Windows)
                if (!e.Window || state.Id == e.Window) state.bCaptured = false;
            return;
        }
        if (e.Type == E::Destroyed) { Remove(e.Window); return; }
        auto* state = Find(e.Window);
        if (!state)
        {
            // A desktop window may have been destroyed before its first poll.
            // Never revive it from a late notification.
            if (e.Type == E::Created && !Desktop)
                Add({e.Window, e.Metrics, false, true});
            return;
        }
        switch (e.Type)
        {
        case E::Created:
        case E::Resized:
        case E::FocusLost:
        case E::FocusGained:
            state->Metrics = e.Metrics;
            if (!state->Metrics.Focused) state->bCaptured = false;
            break;
        case E::CloseRequested: state->bShouldClose = true; break;
        case E::CaptureGained: state->bCaptured = state->bCursorLocked && state->Metrics.Focused; break;
        case E::CaptureLost: state->bCaptured = false; break;
        default: break;
        }
    }
};
} // namespace

MAHO_IMPLEMENT_MODULE(FWindowModule, "Window", nullptr)
