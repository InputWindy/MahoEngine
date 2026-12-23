#include "../Private/Android/Lifecycle.h"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <future>
#include <memory>
#include <thread>
#include <vector>

// Only pointer identity matters to the host-side test.
struct ANativeWindow {};

namespace
{
using namespace Maho::Android;
using Detail::FLifecycle;
using enum EEventType;
using namespace std::chrono_literals;
constexpr auto Forever = (std::chrono::milliseconds::max)();

#define REQUIRE(expr) do { if (!(expr)) { \
    std::fprintf(stderr, "Line %d: %s\n", __LINE__, #expr); return false; \
} } while (false)

bool CheckTransitions()
{
    FLifecycle app;
    FEvent event{};
    REQUIRE(!app.Snapshot().Started && app.Restored().empty());
    REQUIRE(!app.Wait(event, 0ms));
    REQUIRE(!app.Notify(Start));
    REQUIRE(app.Notify(Resume));
    REQUIRE(!app.Notify(Resume));
    REQUIRE(app.Wait(event, 0ms) && event.Type == Start && !event.State.Resumed);
    REQUIRE(app.Wait(event, 0ms) && event.Type == Resume && event.State.Resumed);
    REQUIRE(app.Wait(event, 0ms) && event.Type == Resume && !event.State.HasWindow);
    for (int cycle = 0; cycle < 3; ++cycle)
    {
        for (const auto type : {FocusGained, LowMemory, FocusLost, Pause, SaveState, Stop, Start, Resume})
            REQUIRE(!app.Notify(type));
        REQUIRE(app.Wait(event, 0ms) && event.Type == FocusGained && event.State.Focused);
        REQUIRE(app.Wait(event, 0ms) && event.Type == LowMemory && event.State.Focused);
        REQUIRE(app.Wait(event, 0ms) && event.Type == FocusLost && !event.State.Focused);
        REQUIRE(app.Wait(event, 0ms) && event.Type == Pause && !event.State.Resumed);
        REQUIRE(app.Wait(event, 0ms) && event.Type == SaveState && !event.State.ExitRequested);
        REQUIRE(app.Wait(event, 0ms) && event.Type == Stop && !event.State.Started);
        REQUIRE(app.Wait(event, 0ms) && event.Type == Start && event.State.Started);
        REQUIRE(app.Wait(event, 0ms) && event.Type == Resume && event.State.Resumed);
    }
    REQUIRE(!app.Wait(event, 1ms));
    return true;
}

bool CheckShutdown(EEventType shutdown)
{
    FLifecycle early;
    early.Notify(shutdown);
    REQUIRE(!early.Notify(Resume) && early.Snapshot().ExitRequested);

    FLifecycle app;
    REQUIRE(app.Notify(Resume));
    app.Notify(Pause);
    app.Notify(Stop);
    FEvent event{};
    while (app.Wait(event, 0ms)) {}
    std::promise<void> ready;
    auto waiter = std::async(std::launch::async, [&] {
        ready.set_value();
        return app.Wait(event, Forever);
    });
    ready.get_future().wait();
    app.Notify(shutdown);
    REQUIRE(waiter.get() && event.Type == shutdown && event.State.ExitRequested);
    REQUIRE(event.State.Destroyed == (shutdown == Destroy));
    app.Notify(shutdown);
    REQUIRE(!app.Wait(event, Forever)); // Terminal reads cannot go back to sleep.
    app.Notify(Destroy);
    REQUIRE(app.Snapshot().Destroyed && !app.Notify(Resume) && !app.Publish({}));
    return true;
}

bool CheckWindows()
{
    FLifecycle app;
    ANativeWindow first, second;
    const auto ignore = [](ANativeWindow*) {};
    REQUIRE(!app.VisitWindow(ignore));
    app.Notify(WindowCreated, &first);
    REQUIRE(app.Notify(Resume) && app.Snapshot().WindowGeneration == 1);
    std::atomic<bool> returned = false;
    std::promise<void> borrowed;
    std::thread glue([&] {
        borrowed.get_future().wait();
        app.Notify(WindowDestroyed);
        returned = true;
    });
    bool synchronized = false;
    const bool visited = app.VisitWindow([&](ANativeWindow* window) {
        borrowed.set_value();
        // The window must become unavailable before TERM_WINDOW can return.
        // Coordinate on the actual transition, independent of scheduler speed.
        while (app.Snapshot().HasWindow)
            std::this_thread::yield();
        synchronized = window == &first && !returned;
    });
    if (!visited)
        borrowed.set_value();
    glue.join();
    REQUIRE(visited && synchronized && returned && !app.VisitWindow(ignore));
    app.Notify(WindowCreated, &second);
    REQUIRE(app.Snapshot().WindowGeneration == 2 && !app.Notify(Resume));
    bool observed = false;
    REQUIRE(app.VisitWindow([&](ANativeWindow* window) { observed = window == &second; }));
    REQUIRE(observed);
    app.Notify(Destroy);
    REQUIRE(!app.Snapshot().HasWindow && !app.VisitWindow(ignore));
    return true;
}

bool CheckRecreation()
{
    FLifecycle original;
    REQUIRE(original.Notify(Resume));
    std::vector<std::byte> data(MaxSavedStateSize, std::byte{42});
    REQUIRE(original.Publish(data));
    data.front() = std::byte{7};
    data.push_back(std::byte{0});
    REQUIRE(!original.Publish(data));

    std::size_t size = 0;
    using FCopy = std::unique_ptr<void, decltype(&std::free)>;
    FCopy saved(original.CopyForAndroid(size), &std::free);
    REQUIRE(saved && size == MaxSavedStateSize);
    FCopy repeated(original.CopyForAndroid(size), &std::free);
    REQUIRE(repeated && saved != repeated && size == MaxSavedStateSize);
    original.Notify(Destroy);

    FLifecycle recreated;
    recreated.Restore({static_cast<const std::byte*>(saved.get()), size});
    saved.reset(); // Native glue releases this allocation on resume.
    REQUIRE(recreated.Notify(Resume) && !recreated.Snapshot().ExitRequested);
    REQUIRE(recreated.Restored().size() == MaxSavedStateSize);
    REQUIRE(recreated.Restored().front() == std::byte{42});
    FCopy inherited(recreated.CopyForAndroid(size), &std::free);
    REQUIRE(inherited && size == MaxSavedStateSize);
    REQUIRE(recreated.Publish({}));
    REQUIRE(!recreated.CopyForAndroid(size) && size == 0);
    REQUIRE(recreated.Restored().front() == std::byte{42});
    FLifecycle invalid;
    invalid.Restore(data);
    REQUIRE(invalid.Restored().empty());
    return true;
}

bool CheckOverflow()
{
    FLifecycle app;
    REQUIRE(app.Notify(Resume));
    for (int i = 0; i < 1024; ++i)
        app.Notify(WindowResized);
    app.Notify(ExitRequested);
    FEvent event{};
    REQUIRE(app.Wait(event, 0ms) && event.Type == Resync && event.State.Resumed);
    while (app.Wait(event, 0ms)) {}
    REQUIRE(event.Type == ExitRequested && event.State.ExitRequested);
    return true;
}
} // namespace

int main()
{
    return CheckTransitions() && CheckShutdown(ExitRequested) && CheckShutdown(Destroy) &&
           CheckWindows() && CheckRecreation() && CheckOverflow() ? 0 : 1;
}
