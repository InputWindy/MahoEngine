// Copyright (c) 2026 Maho Engine contributors.
// A deterministic headless backend. A visible view produces a single textured triangle.
#include <Core/Module/Module.h>
#include <UI/IUIBackend.h>

#include <algorithm>
#include <atomic>
#include <memory>
#include <thread>
#include <vector>

#if __has_include(<UI/UI.h>) || __has_include(<UIFeature/UIFeature.h>) || __has_include(<RHI/IRHI.h>)
#error A replacement backend must be usable with only the UI backend contract
#endif

namespace
{
using namespace Maho;

class FTestContext final : public IUIBackendContext
{
public:
    explicit FTestContext(const std::atomic<bool>& Stop) noexcept : Stopping(Stop) {}

    // This backend has no font support.
    bool SetFont(std::span<const std::byte>) noexcept override { return false; }

    bool Update(FUIBackendFrame& Frame) noexcept override try
    {
        if (Stopping.load() || Driver != std::this_thread::get_id() || Updating || !Frame.CreateAtlas) return false;
        struct FGuard
        {
            bool& Busy;
            ~FGuard() { Busy = false; }
        } Guard{Updating};
        Updating = true;
        auto& Packet = Frame.Packet;
        Packet.Width = Frame.Options.Width;
        Packet.Height = Frame.Options.Height;
        if (Frame.Options.RenderScope == "FailUpdate")
        {
            // Reject a partially populated result. Nothing from it should reach consumers.
            Frame.Capture.Mouse = true;
            Frame.Capture.LastInputFrame = 17;
            auto& Pending = Frame.Events.emplace_back();
            Pending.ViewId = "Pinned";
            Pending.Type = EUIEventType::Clicked;
            return false;
        }
        if (Frame.Options.RenderScope == "EventScope" || Frame.Options.RenderScope == "OtherScope")
        {
            // A stale provider keeps emitting the same pair even if its target
            // has left the submitted views. The host must reject the whole batch.
            Frame.Events.push_back({EUIEventType::Clicked, "EventSource", "First"});
            Frame.Events.push_back({EUIEventType::Clicked, "EventTarget", "Second"});
        }
        if (Frame.Views.empty()) return true;

        if (!Atlas)
        {
            auto Page = Frame.CreateAtlas();
            if (!Page) return false;
            Page->Revision = Page->Width = Page->Height = 1;
            Page->RGBA = {std::byte{0x41}, std::byte{0x57}, std::byte{0x73}, std::byte{0xff}};
            Atlas = std::move(Page);
        }
        Packet.Atlases.push_back(Atlas);
        Packet.Vertices = {{0, 0, 0, 0, 0xffffffffu}, {1, 0, 1, 0, 0xffffffffu}, {0, 1, 0, 1, 0xffffffffu}};
        Packet.Indices = {0, 1, 2};
        Packet.Commands.push_back({0, 3, 0, 0, Packet.Width, Packet.Height});
        return true;
    }
    catch (...) { return false; }

    bool IsUpdating() const noexcept { return Updating; }

private:
    bool Updating = false;
    const std::atomic<bool>& Stopping;
    const std::thread::id Driver = std::this_thread::get_id();
    std::shared_ptr<const FUIDrawAtlas> Atlas;
};

class FTestBackend final : public IModule, public IUIBackend
{
public:
    bool Startup(FModuleContext& Context) override
    {
        Driver = std::this_thread::get_id();
        return Context.Services.Register<IUIBackend>(this);
    }

    void RequestStop(FModuleContext&) noexcept override { Stopping.store(true); }
    void Shutdown(FModuleContext& Context) noexcept override
    {
        Contexts.clear();
        try { (void)Context.Services.Unregister<IUIBackend>(this); }
        catch (...) {}
    }
    bool IsStopping() const noexcept override { return Stopping.load(); }

    IUIBackendContext* CreateContext() noexcept override
    {
        if (IsStopping() || Driver != std::this_thread::get_id()) return nullptr;
        try { return Contexts.emplace_back(std::make_unique<FTestContext>(Stopping)).get(); }
        catch (...) { return nullptr; }
    }
    void DestroyContext(IUIBackendContext* Context) noexcept override
    {
        if (Driver != std::this_thread::get_id()) return;
        std::erase_if(Contexts, [Context](const auto& Entry) { return Entry.get() == Context && !Entry->IsUpdating(); });
    }

private:
    std::thread::id Driver;
    std::atomic<bool> Stopping{false};
    std::vector<std::unique_ptr<FTestContext>> Contexts;
};
} // namespace

MAHO_IMPLEMENT_MODULE(FTestBackend, "UI", nullptr)
