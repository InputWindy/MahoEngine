#include <MahoPlugins.h>
#include <Window/IWindow.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <stdexcept>

namespace
{
using namespace Maho;
#define EXPECT(expr) do { if (!(expr)) throw std::runtime_error(#expr); } while (false)

void Check(FServiceRegistry& registry, FModuleManager& manager)
{
    const auto directory = std::filesystem::current_path();
    EXPECT(!GetWindow(registry));
    EXPECT(manager.InstallBatch(Plugins, directory));
    auto window = GetWindow(registry);
    EXPECT(window && !GetWindow() && registry.Count() == 1);

    std::error_code ec;
    FWindowDesc desc;
    desc.bHeadless = true;
    desc.Width = 0;
    EXPECT(!window->CreateWindow(desc, ec) && ec == std::errc::invalid_argument);
    desc.Width = 320;
    const auto id = window->CreateWindow(desc, ec);
    EXPECT(id && !ec && window->GetWidth() == 320 && !window->HasWindow());
    EXPECT(!window->CreateWindow(desc, ec) && ec == std::errc::device_or_resource_busy);
    EXPECT(!window->Open(ec) && ec == std::errc::device_or_resource_busy);
    EXPECT(!window->SetVisible(id, true, ec) && ec == std::errc::not_supported);
    EXPECT(window->SetCloseRequested(id, true, ec) && window->ShouldClose());
    EXPECT(window->SetCursorLocked(id, true, ec) && window->IsCursorLocked());
    std::vector<std::filesystem::path> files{"old"};
    EXPECT(window->DrainDroppedFiles(files, ec) && !ec && files.empty());
    EXPECT(window->DestroyWindow(id, ec) && !window->ShouldClose() && !window->IsCursorLocked());
    EXPECT(!window->DestroyWindow(id, ec) && ec == std::errc::no_such_file_or_directory);
    const auto fresh = window->CreateWindow(desc, ec);
    EXPECT(fresh && fresh != id && !window->SetMainWindow(id, ec));
    EXPECT(manager.BeginUninstall("Window").IsPending());
    EXPECT(!GetWindow(registry) && window->GetMainWindow().Id == fresh);
    EXPECT(!window->DestroyWindow(fresh, ec) && ec == std::errc::operation_canceled);
    window.Reset();
    EXPECT(manager.Wait() && !registry.Count());

    // No Async service: the standalone owner drives HAL directly.
    EXPECT(manager.InstallBatch(Plugins, directory));
    window = GetWindow(registry);
    EXPECT(window && !window->GetMainWindow().Id);
    desc.bHeadless = false;
    desc.bVisible = false;
    const auto first = window->CreateWindow(desc, ec);
    if (!first)
    {
        EXPECT(ec == std::errc::no_such_device);
        return;
    }
    std::vector<HAL::FDisplayInfo> displays;
    EXPECT(window->GetDisplays(displays, ec) && !displays.empty());
    EXPECT(window->SetPosition(first, displays[0].WorkArea.X, displays[0].WorkArea.Y, ec));
    EXPECT(window->SetSize(first, 500, 250, ec) && window->SetSize(first, 510, 260, ec));
    std::vector<HAL::FWindowEvent> events;
    EXPECT(window->PollEvents(events, ec));
    EXPECT(std::count_if(events.begin(), events.end(), [](const auto& e) {
        return e.Type == HAL::EWindowEvent::Resized;
    }) <= 1);
    bool protectedVisit = false;
    EXPECT(window->WithWindow(first, [&](const auto&) noexcept {
        std::error_code nested;
        protectedVisit = !window->DestroyWindow(first, nested) && nested == std::errc::operation_in_progress;
    }, ec) && protectedVisit);
    const auto second = window->CreateWindow(desc, ec);
    EXPECT(second && window->DestroyWindow(first, ec) && window->GetMainWindow().Id == second);
    EXPECT(window->DestroyWindow(second, ec) && !window->HasWindow());
    EXPECT(window->PollEvents(events, ec) && !window->HasWindow());
    EXPECT(!window->SetCloseRequested(second, true, ec));
    EXPECT(window->CreateWindow(desc, ec));
}
} // namespace

int main()
{
    FServiceRegistry registry;
    FModuleManager manager(registry);
    bool passed = false;
    try { Check(registry, manager); passed = true; }
    catch (const std::exception& error) { std::fprintf(stderr, "Window: %s\n", error.what()); }
    catch (...) { std::fprintf(stderr, "Unexpected exception in Window test\n"); }
    if (manager.GetOperationStatus() == EModuleOperationStatus::Pending && !manager.Wait())
        passed = false;
    if (manager.GetOperationStatus() == EModuleOperationStatus::Blocked || !manager.UninstallAll())
        std::_Exit(EXIT_FAILURE);
    if (!passed || registry.Count() != 0) return 1;
    // The last native source must have been released during module shutdown.
    HAL::FWindowSystem probe;
    std::error_code ec;
    return probe.Open(ec) || ec == std::errc::no_such_device ? 0 : 1;
}
