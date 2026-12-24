#include "../../Private/HAL/MobileWindow.h"
#include <cstdio>
#include <future>
#include <thread>

using namespace Maho::HAL;
using namespace Maho::HAL::Detail;
using namespace std::chrono_literals;

#define EXPECT(test) do { if (!(test)) { \
    std::fprintf(stderr, "Mobile window test failed at %d: %s\n", __LINE__, #test); return 1; } } while (false)

int main()
{
    FMobileWindowSource source;
    FWindowEvents events;
    FWindowEvent event;
    FWindowMetrics size{320, 480, 640, 960, 2, true};
    int first = 1, second = 2;
    source.Update(&first, nullptr, size);
    EXPECT(!source.BeginInput());
    source.Attach(events);
    EXPECT(source.BeginInput(&first) && !source.BeginInput(&second));
    EXPECT(events.Poll(event) && event.Type == EWindowEvent::Created && event.Metrics.Generation == 1);
    const auto original = event.Window;
    size.Width = 480;
    size.PixelWidth = 960;
    size.Focused = false;
    source.Update(&first, nullptr, size);
    EXPECT(events.Poll(event) && event.Type == EWindowEvent::Resized && event.Metrics.Width == 480);
    EXPECT(events.Poll(event) && event.Type == EWindowEvent::FocusLost);
    size.Focused = true;
    source.Update(&first, nullptr, size);
    EXPECT(events.Poll(event) && event.Type == EWindowEvent::FocusGained);
    source.SetHostInsets(3, 6, 5, 8);
    EXPECT(events.Poll(event) && event.Type == EWindowEvent::Resized &&
           event.Metrics.SafeLeft == 1.5 && event.Metrics.SafeTop == 3 &&
           event.Metrics.SafeRight == 2.5 && event.Metrics.SafeBottom == 4);
    source.Update(&first, nullptr, size);
    source.SetHostInsets(3, 6, 5, 8);
    EXPECT(!events.Pending());
    std::vector<FDisplayInfo> displays;
    std::error_code displayError;
    EXPECT(source.CurrentDisplay(displays, displayError) && displays.size() == 1);
    const auto area = displays.front().WorkArea;
    EXPECT(area.X == 2 && area.Y == 3 && area.Width == 475 && area.Height == 473);
    const auto session = source.BeginInput();
    for (auto type : {EWindowEvent::TouchDown, EWindowEvent::TouchMove, EWindowEvent::TouchUp,
                      EWindowEvent::TouchCancel})
    {
        FWindowEvent touch{type};
        touch.TouchId = 42;
        source.Input(session, std::move(touch));
        EXPECT(events.Poll(event) && event.Window == original && event.TouchId == 42 && event.Type == type);
    }
    std::error_code ec;
    std::future<void> disconnect;
    bool protectedBorrow = false;
    EXPECT(source.Visit(EWindowPlatform::Android, original, [&](const FNativeWindow& native) {
        disconnect = std::async(std::launch::async, [&] { source.Update(nullptr, nullptr, {}); });
        source.Wait(2s);
        protectedBorrow = native.Window == &first && !source.BeginInput() &&
            disconnect.wait_for(10ms) == std::future_status::timeout;
    }, ec));
    disconnect.get();
    EXPECT(protectedBorrow && events.Poll(event) && event.Type == EWindowEvent::Destroyed);
    EXPECT(!source.Visit(EWindowPlatform::Android, original, [](auto&) {}, ec));
    source.Update(&second, &first, size);
    EXPECT(events.Poll(event) && event.Type == EWindowEvent::Created && event.Window != original);
    const auto current = event.Window;
    EXPECT(current && event.Metrics.Generation == 2);
    EXPECT(!source.GetMetrics(original, size, ec));
    EXPECT(source.GetMetrics(current, size, ec));
    const auto stale = source.BeginInput();
    source.Detach();
    source.Input(stale, {EWindowEvent::KeyDown});
    EXPECT(!events.Pending());
    source.Attach(events);
    EXPECT(events.Poll(event) && event.Window == current);
    source.Input(stale, {EWindowEvent::Text});
    EXPECT(!events.Pending());
    const auto fresh = source.BeginInput();
    EXPECT(fresh && fresh != stale);
    for (int i = 0; i < 4097; ++i) source.Input(fresh, {EWindowEvent::MouseMove});
    EXPECT(events.Poll(event) && event.Type == EWindowEvent::Resync && event.TimestampNs);
    EXPECT(events.Poll(event) && event.Type == EWindowEvent::MouseMove && event.TimestampNs);
    source.Wake();
    const auto start = std::chrono::steady_clock::now();
    source.Wait(4s);
    EXPECT(std::chrono::steady_clock::now() - start < 2s);
    auto stop = std::async(std::launch::async, [&] {
        std::this_thread::sleep_for(20ms);
        source.Stop();
        source.Stop();
    });
    source.Wait(4s);
    stop.get();
    EXPECT(std::chrono::steady_clock::now() - start < 2s);
    EXPECT(events.Poll(event) && event.Type == EWindowEvent::Quit && event.TimestampNs && !events.Pending());
    EXPECT(!source.BeginInput() && !source.GetMetrics(current, size, ec));
    source.Detach();
    source.Attach(events);
    EXPECT(events.Poll(event) && event.Type == EWindowEvent::Quit && event.TimestampNs && !events.Pending());
    source.Detach();

    FMobileWindowSource full;
    full.Attach(events);
    full.Update(&first, nullptr, size);
    const auto token = full.BeginInput();
    for (int i = 0; i < 4095; ++i) full.Input(token, {EWindowEvent::TouchMove});
    full.Stop();
    full.Update(nullptr, nullptr, {});
    bool quit = false;
    while (events.Poll(event)) quit |= event.Type == EWindowEvent::Quit;
    EXPECT(quit);
    full.Detach();

    events.Push({EWindowEvent::CloseRequested, 33});
    for (int i = 0; i < 4096; ++i) events.Push({EWindowEvent::MouseMove});
    EXPECT(events.Poll(event) && event.Type == EWindowEvent::Resync && event.TimestampNs);
    EXPECT(events.Poll(event) && event.Type == EWindowEvent::CloseRequested && event.Window == 33);
    EXPECT(events.Poll(event) && event.Type == EWindowEvent::MouseMove && !events.Pending());

    // Compression must preserve the order of distinct lifecycle records.
    events.Push({EWindowEvent::Created, 41});
    for (int i = 0; i < 4092; ++i) events.Push({EWindowEvent::CloseRequested, 41});
    events.Push({EWindowEvent::Created, 42});
    events.Push({EWindowEvent::CloseRequested, 41});
    events.Push({EWindowEvent::Destroyed, 42});
    events.Push({EWindowEvent::MouseMove, 41});
    EXPECT(events.Poll(event) && event.Type == EWindowEvent::Resync && event.TimestampNs);
    EXPECT(events.Poll(event) && event.Type == EWindowEvent::Created && event.Window == 41);
    EXPECT(events.Poll(event) && event.Type == EWindowEvent::CloseRequested && event.Window == 41);
    EXPECT(events.Poll(event) && event.Type == EWindowEvent::Created && event.Window == 42);
    EXPECT(events.Poll(event) && event.Type == EWindowEvent::CloseRequested && event.Window == 41);
    EXPECT(events.Poll(event) && event.Type == EWindowEvent::Destroyed && event.Window == 42);
    EXPECT(events.Poll(event) && event.Type == EWindowEvent::MouseMove && !events.Pending());

    // With no redundant control record, drop the new sample. The first
    // quit and its original delivery time survive independently of capacity.
    for (FWindowId id = 1; id <= 4096; ++id) events.Push({EWindowEvent::Created, id});
    events.Push({EWindowEvent::MouseMove, 1});
    FWindowEvent close{EWindowEvent::Quit};
    close.TimestampNs = 123456;
    events.Push(close);
    events.Push({EWindowEvent::Quit});
    EXPECT(events.Poll(event) && event.Type == EWindowEvent::Resync && event.TimestampNs);
    for (FWindowId id = 1; id <= 4096; ++id)
        EXPECT(events.Poll(event) && event.Type == EWindowEvent::Created && event.Window == id);
    EXPECT(events.Poll(event) && event.Type == EWindowEvent::Quit && event.TimestampNs == close.TimestampNs);
    EXPECT(!events.Pending());
    return 0;
}
