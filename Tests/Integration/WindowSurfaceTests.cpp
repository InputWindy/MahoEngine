#include <MahoPlugins.h>
#include <Window/IWindow.h>
#include <Runtime/Async/AsyncHost.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <stdexcept>
#include <system_error>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

namespace
{
using namespace Maho;
using namespace std::chrono_literals;
using HAL::FWindowSurface;
#define EXPECT(expr) do { if (!(expr)) throw std::runtime_error(#expr); } while (false)

static_assert(!std::is_copy_constructible_v<FWindowSurface> && !std::is_copy_assignable_v<FWindowSurface>);

// Even in a standalone Core host, mapping and resizing can arrive through
// later native events. Keep the installing thread driving the window source.
template<class Predicate>
bool PumpUntil(IWindow& window, Predicate ready)
{
    std::vector<HAL::FWindowEvent> events;
    std::error_code ec;
    const auto deadline = std::chrono::steady_clock::now() + 2s;
    do
    {
        EXPECT(window.PollEvents(events, ec) && !ec);
        if (ready()) return true;
        std::this_thread::sleep_for(1ms);
    } while (std::chrono::steady_clock::now() < deadline);
    return false;
}

void CheckFrames(IWindow& window, HAL::FWindowId id, const FWindowSurface& surface)
{
    const auto initial = surface.GetState();
    EXPECT(initial.Window == id && !initial.Visible && !initial.CanPresent());
    EXPECT(initial.Metrics.Generation && initial.Metrics.PixelWidth > 0 && initial.Metrics.PixelHeight > 0);
    EXPECT(!surface.WaitForChange(initial.Revision, 0ms));
    HAL::FNativeWindow native{};
    EXPECT(!surface.TryGetNative(native));

    std::error_code ec;
    EXPECT(window.SetSize(id, 320, 200, ec));
    EXPECT(PumpUntil(window, [&] {
        const auto metrics = surface.GetState().Metrics;
        const auto main = window.GetMainWindow();
        return main.Id == id && metrics.PixelWidth != initial.Metrics.PixelWidth &&
               metrics.PixelHeight != initial.Metrics.PixelHeight &&
               metrics.PixelWidth == main.Metrics.PixelWidth && metrics.PixelHeight == main.Metrics.PixelHeight;
    }));

    // Show only this test window briefly. No input injection or focus request.
    EXPECT(window.SetVisible(id, true, ec));
    EXPECT(PumpUntil(window, [&] { return surface.GetState().CanPresent(); }));
    const auto shown = surface.GetState();
    EXPECT(shown.Visible && shown.Active && !shown.Minimized && !shown.Background && !shown.Revoking && !shown.Lost);
    EXPECT(shown.Window == id && shown.Metrics.Generation == initial.Metrics.Generation);
    EXPECT(surface.WaitForChange(initial.Revision, 0ms));
    EXPECT(surface.TryGetNative(native) && native.Generation == shown.Metrics.Generation);
    if (native.Platform == HAL::EWindowPlatform::MacOS)
        EXPECT(native.Layer && !native.View && !native.Window && !native.Instance);
    else
        EXPECT(native.Window && native.Instance);
    native = {};
    EXPECT(window.SetVisible(id, false, ec));
    EXPECT(PumpUntil(window, [&] { return !surface.GetState().Visible; }));
    EXPECT(surface.WaitForChange(shown.Revision, 0ms));
    EXPECT(!surface.GetState().CanPresent() && !surface.TryGetNative(native));
}

void Check(FServiceRegistry& registry, FModuleManager& manager)
{
    EXPECT(manager.InstallBatch(Plugins, std::filesystem::current_path()));
    auto window = GetWindow(registry);
    EXPECT(window && !GetWindow());
    std::error_code ec;
    FWindowSurface extra;
    FWindowDesc desc;
    desc.Title = "Maho surface test";
    desc.Width = 240;
    desc.Height = 128;
    desc.bVisible = false;
    desc.bHeadless = true;
    const auto headless = window->CreateWindow(desc, ec);
    EXPECT(headless && !ec);
    EXPECT(!window->AcquireSurface(headless, extra, ec) && ec && !extra);
    EXPECT(window->DestroyWindow(headless, ec));

    desc.bHeadless = false;
    const auto first = window->CreateWindow(desc, ec);
    if (!first)
    {
        EXPECT(ec == std::errc::no_such_device && !window->HasWindow());
        std::puts("No display device. Verified headless surface rejection.");
        return;
    }
    FWindowSurface original;
    EXPECT(window->AcquireSurface(first, original, ec) && !ec && original);
    EXPECT(!window->AcquireSurface(first, extra, ec) && ec && !extra);
    const auto second = window->CreateWindow(desc, ec);
    EXPECT(second && second != first);
    EXPECT(!window->AcquireSurface(second, original, ec) && ec && original.GetState().Window == first);
    FWindowSurface owner;
    EXPECT(window->AcquireSurface(second, owner, ec) && owner);

    // Overwriting the second lease returns it, without releasing the first.
    FWindowSurface moved(std::move(original));
    EXPECT(!original && moved);
    owner = std::move(moved);
    EXPECT(!moved && owner && owner.GetState().Window == first);
    FWindowSurface remaining;
    EXPECT(window->AcquireSurface(second, remaining, ec) && remaining && remaining.GetState().Window == second);
    CheckFrames(*window, first, owner);
    EXPECT(!remaining.GetState().Visible && !remaining.GetState().Revoking && !remaining.GetState().Lost);

    EXPECT(!window->DestroyWindow(first, ec) && ec == std::errc::operation_in_progress);
    HAL::FNativeWindow native{};
    EXPECT(owner.GetState().Revoking && !owner.TryGetNative(native));
    EXPECT(owner.WaitForChange(owner.GetState().Revision, 0ms));
    EXPECT(!window->AcquireSurface(first, extra, ec) && ec && !extra);
    EXPECT(!remaining.GetState().Revoking && remaining.GetState().Window == second);
    owner.Reset();
    owner.Reset();
    EXPECT(!owner && !owner.WaitForChange(0, 0ms));
    EXPECT(!window->AcquireSurface(first, extra, ec) && ec && !extra);
    EXPECT(window->DestroyWindow(first, ec) && !ec);
    EXPECT(window->GetMainWindow().Id == second && !remaining.GetState().Revoking);

    // Stop must return to this thread so it can release the surface. Drop
    // the service first to isolate the surface from module-level borrowing.
    EXPECT(manager.BeginUninstall("Window").IsPending());
    EXPECT(!GetWindow(registry) && manager.Poll().IsPending());
    EXPECT(!window->AcquireSurface(second, extra, ec) && ec == std::errc::operation_canceled);
    window.Reset();
    EXPECT(manager.Poll().IsPending() && manager.GetModuleState("Window") == EModuleState::Stopping);
    EXPECT(remaining.GetState().Revoking && !remaining.TryGetNative(native));
    remaining.Reset();
    EXPECT(manager.WaitFor(2s) && manager.GetModuleState("Window") == EModuleState::NotInstalled);
    EXPECT(!registry.Count());
}
// Same host contract as FEngineBase. In particular RequestStop closes
// async admission: finishing on the owner cannot rely on a late TryPost.
bool CheckAsyncShutdown()
{
    auto host = CreateAsyncHost(1, Plugins);
    auto& registry = GetServiceRegistry();
    FModuleManager manager(registry);
    if (!manager.SetQuiescenceFence([&](std::string_view name) noexcept { return host->PollStop(name); }) ||
        !registry.Register<IAsyncRuntime>(host.get())) return false;
    bool passed = false;
    try
    {
        EXPECT(manager.InstallBatch(Plugins, std::filesystem::current_path()));
        auto window = GetWindow();
        EXPECT(window);
        std::error_code ec;
        FWindowDesc desc;
        desc.Title = "Maho surface shutdown test";
        desc.bVisible = false;
        const auto id = window->CreateWindow(desc, ec);
        if (id)
        {
            FWindowSurface held;
            EXPECT(window->AcquireSurface(id, held, ec));
            window.Reset();
            EXPECT(manager.BeginUninstallAll().IsPending());
            EXPECT(held.GetState().Revoking && !held.GetState().Lost);
            EXPECT(manager.WaitFor(25ms).IsPending());
            EXPECT(held.GetState().Revoking && !held.GetState().Lost);
            held.Reset();
            EXPECT(manager.WaitFor(3s));
        }
        else EXPECT(ec == std::errc::no_such_device);
        passed = true;
    }
    catch (const std::exception& error) { std::fprintf(stderr, "WindowSurface async: %s\n", error.what()); }
    catch (...) { std::fprintf(stderr, "Unexpected async shutdown error\n"); }
    if (manager.GetOperationStatus() == EModuleOperationStatus::Pending && !manager.WaitFor(3s))
        std::_Exit(EXIT_FAILURE);
    if (manager.GetOperationStatus() == EModuleOperationStatus::Blocked || !manager.UninstallAll() ||
        !registry.Unregister<IAsyncRuntime>(host.get())) std::_Exit(EXIT_FAILURE);
    return passed && !registry.Count();
}
} // namespace

int main()
{
    FServiceRegistry registry;
    FModuleManager manager(registry);
    bool passed = false;
    try { Check(registry, manager); passed = true; }
    catch (const std::exception& error) { std::fprintf(stderr, "WindowSurface: %s\n", error.what()); }
    catch (...) { std::fprintf(stderr, "Unexpected exception in WindowSurface test\n"); }
    if (manager.GetOperationStatus() == EModuleOperationStatus::Pending && !manager.WaitFor(2s))
        std::_Exit(EXIT_FAILURE);
    if (manager.GetOperationStatus() == EModuleOperationStatus::Blocked || !manager.UninstallAll())
        std::_Exit(EXIT_FAILURE);
    return passed && !registry.Count() && CheckAsyncShutdown() ? 0 : 1;
}
