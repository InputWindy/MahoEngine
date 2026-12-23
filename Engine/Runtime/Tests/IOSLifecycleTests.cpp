#include "../Private/IOS/Lifecycle.h"

#include <cstdio>
#include <future>

namespace
{
using namespace Maho::IOS;
using Detail::FLifecycle;
using enum EEventType;
using namespace std::chrono_literals;
constexpr auto Forever = (std::chrono::milliseconds::max)();
constexpr FWindowMetrics Portrait{390, 844, 3, 47, 0, 34, 0};
constexpr FWindowMetrics Landscape{844, 390, 3, 0, 47, 21, 47};

#define REQUIRE(expr) do { if (!(expr)) { \
    std::fprintf(stderr, "Line %d: %s\n", __LINE__, #expr); return false; \
} } while (false)

bool CheckScene()
{
    FLifecycle app;
    FEvent event{};
    REQUIRE(app.Begin() && !app.Begin());
    REQUIRE(!app.Snapshot().HasWindow && !app.Wait(event, 1ms));
    app.Notify(Active);
    app.Resize(Portrait);
    app.Notify(LowMemory);
    REQUIRE(app.Wait(event, 0ms) && event.Type == LowMemory && !event.State.HasWindow);

    app.Connect(Portrait, {});
    app.Notify(Foreground);
    app.Notify(Active);
    app.Notify(Active);
    app.Resize(Portrait);
    app.Resize(Landscape);
    REQUIRE(app.Wait(event, 0ms) && event.Type == WindowCreated && event.State.HasWindow);
    REQUIRE(event.State.WindowGeneration == 1 && event.State.Metrics == Portrait);
    REQUIRE(app.Wait(event, 0ms) && event.Type == Foreground && !event.State.Active);
    REQUIRE(app.Wait(event, 0ms) && event.Type == Active && event.State.Foreground);
    REQUIRE(app.Wait(event, 0ms) && event.Type == WindowResized && event.State.Metrics == Landscape);
    auto changed = Landscape;
    changed.SafeTop = 10;
    app.Resize(changed);
    REQUIRE(app.Wait(event, 0ms) && event.State.Metrics.SafeTop == 10);
    changed.Scale = 2;
    app.Resize(changed);
    REQUIRE(app.Wait(event, 0ms) && event.State.Metrics.Scale == 2);

    for (int i = 0; i < 3; ++i)
    {
        app.Notify(Inactive);
        app.Notify(Background);
        app.Notify(Foreground);
        app.Notify(Active);
        REQUIRE(app.Wait(event, 0ms) && event.Type == Inactive && event.State.Foreground);
        REQUIRE(!event.State.Active);
        REQUIRE(app.Wait(event, 0ms) && event.Type == Background && !event.State.Foreground);
        REQUIRE(event.State.HasWindow && !event.State.ExitRequested);
        REQUIRE(app.Wait(event, 0ms) && event.Type == Foreground);
        REQUIRE(app.Wait(event, 0ms) && event.Type == Active && event.State.Active);
        REQUIRE(!app.Begin() && app.Snapshot().WindowGeneration == 1);
    }

    app.Notify(WindowDestroyed);
    app.Notify(WindowDestroyed);
    app.Resize(Portrait);
    REQUIRE(app.Wait(event, 0ms) && event.Type == WindowDestroyed);
    REQUIRE(!event.State.Active && !event.State.HasWindow && !event.State.Foreground);
    REQUIRE(!event.State.ExitRequested && event.State.Metrics == FWindowMetrics{});
    app.Connect(Portrait, {});
    REQUIRE(app.Wait(event, 0ms) && event.Type == WindowCreated && event.State.WindowGeneration == 2);
    REQUIRE(!app.Begin() && !app.Wait(event, 0ms));
    // Replacement can arrive before the old delegate disconnects.
    app.Connect(Landscape, {});
    REQUIRE(app.Wait(event, 0ms) && event.Type == WindowDestroyed);
    REQUIRE(app.Wait(event, 0ms) && event.Type == WindowCreated && event.State.WindowGeneration == 3);
    return true;
}

bool CheckRestoration()
{
    FLifecycle app;
    std::vector<std::byte> bytes(MaxSavedStateSize, std::byte{10});
    REQUIRE(app.Begin() && !app.RestoredBytes());
    app.Connect(Portrait, bytes);
    bytes.front() = std::byte{42};
    FEvent event{};
    REQUIRE(app.Wait(event, 0ms) && event.Type == WindowCreated);
    REQUIRE(app.RestoredBytes() && app.RestoredBytes()->front() == std::byte{10});
    REQUIRE(app.Wait(event, 0ms) && event.Type == StateRestored);
    const auto first = app.Capture();
    REQUIRE(first == app.RestoredBytes() && app.Wait(event, 0ms) && event.Type == SaveState);
    REQUIRE(app.Publish(bytes));
    bytes.push_back(std::byte{0});
    REQUIRE(!app.Publish(bytes));
    const auto saved = app.Capture();
    REQUIRE(saved && saved->size() == MaxSavedStateSize && saved->front() == std::byte{42});
    REQUIRE(first->front() == std::byte{10});
    app.Notify(WindowDestroyed);
    REQUIRE(!app.RestoredBytes());
    app.Connect(Landscape, *first);
    REQUIRE(app.RestoredBytes() == saved); // The process has newer data than UIKit.
    REQUIRE(app.Publish({}) && !app.Capture());
    app.Notify(WindowDestroyed);
    app.Connect(Portrait, *first);
    app.RestoreLater(*first);
    REQUIRE(!app.RestoredBytes() && !app.Capture());

    FLifecycle fresh;
    fresh.Connect(Portrait, *saved);
    REQUIRE(fresh.RestoredBytes() && *fresh.RestoredBytes() == *saved);
    FLifecycle delayed;
    delayed.Connect(Portrait, bytes); // Invalid size.
    REQUIRE(!delayed.RestoredBytes() && delayed.Wait(event, 0ms) && event.Type == WindowCreated);
    REQUIRE(delayed.Publish(*saved));
    delayed.RestoreLater(*first);
    delayed.RestoreLater(*first);
    REQUIRE(delayed.Wait(event, 0ms) && event.Type == StateRestored && !delayed.Wait(event, 0ms));
    REQUIRE(delayed.RestoredBytes() && *delayed.RestoredBytes() == *first);
    const auto next = delayed.Capture();
    REQUIRE(next && *next == *saved);
    return true;
}

bool CheckStop(EEventType stop)
{
    FLifecycle app;
    REQUIRE(app.Begin());
    app.Connect(Portrait, {});
    app.Notify(Foreground);
    app.Notify(Background);
    FEvent event{};
    while (app.Wait(event, 0ms)) {}
    std::promise<void> ready;
    auto worker = std::async(std::launch::async, [&] {
        ready.set_value();
        return app.Wait(event, Forever);
    });
    ready.get_future().wait();
    app.Notify(stop);
    REQUIRE(worker.get() && event.Type == stop && event.State.ExitRequested);
    REQUIRE(event.State.Terminating == (stop == Terminating));
    app.Notify(stop);
    app.Connect(Portrait, {});
    REQUIRE(!app.Begin() && !app.Publish({}) && !app.Wait(event, Forever));
    app.Notify(Terminating);
    REQUIRE(app.Snapshot().Terminating && !app.Snapshot().HasWindow);
    return true;
}

bool CheckOverflow()
{
    FLifecycle app;
    app.Connect(Portrait, {});
    for (int i = 0; i < 1024; ++i)
        app.Notify(LowMemory);
    app.Notify(ExitRequested);
    FEvent event{};
    REQUIRE(app.Wait(event, 0ms) && event.Type == Resync && event.State.HasWindow);
    while (app.Wait(event, 0ms)) {}
    REQUIRE(event.Type == ExitRequested && event.State.ExitRequested);
    return true;
}
} // namespace

int main()
{
    return CheckScene() && CheckRestoration() && CheckStop(ExitRequested) &&
           CheckStop(Terminating) && CheckOverflow() ? 0 : 1;
}
