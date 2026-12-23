#import <UIKit/UIKit.h>
#include <EntryPoint.h>
#include <array>
#include <atomic>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>

namespace
{
using namespace Maho::IOS;
std::atomic<bool> Entered = false;

const char* Name(EEventType type)
{
    using enum EEventType;
    switch (type)
    {
    case WindowCreated: return "WindowCreated";
    case WindowDestroyed: return "WindowDestroyed";
    case WindowResized: return "WindowResized";
    case Foreground: return "Foreground";
    case Active: return "Active";
    case Inactive: return "Inactive";
    case Background: return "Background";
    case LowMemory: return "LowMemory";
    case StateRestored: return "StateRestored";
    case SaveState: return "SaveState";
    case ExitRequested: return "ExitRequested";
    case Terminating: return "Terminating";
    case Resync: return "Resync";
    }
    return "Unknown";
}

bool CheckWindow(const FLifecycleState& state)
{
    const auto& metrics = state.Metrics;
    for (double value : {metrics.Width, metrics.Height, metrics.Scale,
                         metrics.SafeTop, metrics.SafeLeft, metrics.SafeBottom, metrics.SafeRight})
        if (!std::isfinite(value) || value < 0)
            return false;
    if (metrics.Width == 0 || metrics.Height == 0 || metrics.Scale == 0)
        return false;
    bool valid = false;
    const bool borrowed = WithWindow([&](void* rawWindow, void* rawView) {
        UIWindow* window = (__bridge UIWindow*)rawWindow;
        UIView* view = (__bridge UIView*)rawView;
        if (![NSThread isMainThread] || !window || view.window != window ||
            GetState().WindowGeneration != state.WindowGeneration)
            return;

        valid = true;
        constexpr NSInteger ButtonTag = 22015;
        if ([view viewWithTag:ButtonTag])
            return;
        UIButton* button = [UIButton buttonWithType:UIButtonTypeSystem];
        button.tag = ButtonTag;
        [button setTitle:@"Stop MahoMain" forState:UIControlStateNormal];
        [button addAction:[UIAction actionWithHandler:^(UIAction* action) {
            [(UIButton*)action.sender setTitle:@"Stop requested" forState:UIControlStateNormal];
            RequestExit();
        }] forControlEvents:UIControlEventTouchUpInside];
        [view addSubview:button];
        button.translatesAutoresizingMaskIntoConstraints = NO;
        [NSLayoutConstraint activateConstraints:@[
            [button.centerXAnchor constraintEqualToAnchor:view.safeAreaLayoutGuide.centerXAnchor],
            [button.centerYAnchor constraintEqualToAnchor:view.safeAreaLayoutGuide.centerYAnchor]
        ]];
    });
    return borrowed && valid;
}
} // namespace

class FIOSLifecycleTest final : public Maho::FEngineBase
{
    std::string run;

    bool OnParseCommandLine(int argc, const char* const* argv) override
    {
        for (int i = 1; i + 1 < argc; ++i)
            if (std::string_view(argv[i]) == "--maho-lifecycle")
                run = argv[i + 1];
        return true;
    }

    int OnRun() override;
};

MAHO_IMPLEMENT_ENGINE(FIOSLifecycleTest)

int FIOSLifecycleTest::OnRun()
{
    using namespace Maho::IOS;

    // The simulator script reads a flushed trace scoped to this run. Device
    // builds use the same checks and report to the Xcode console.
    std::ofstream trace;
    if (!run.empty())
        trace.open(std::filesystem::path(NSHomeDirectory().fileSystemRepresentation)
                   / "Documents" / "IOSLifecycle.log");
    const auto log = [&](const std::string& line) {
        NSLog(@"MahoLifecycle %s", line.c_str());
        if (trace.is_open())
            trace << line << std::endl;
    };
    log("ENTER " + run);
    if (Entered.exchange(true) || [NSThread isMainThread])
    {
        log("FAIL duplicate or main-thread entry");
        return 1;
    }
    bool onMain = false;
    if (!RunOnMainThread([&] { onMain = [NSThread isMainThread]; }) || !onMain)
    {
        log("FAIL main-thread dispatch");
        return 2;
    }
    log("DISPATCH main=1");

    std::array<std::byte, 2> snapshot{};
    std::uint64_t restoredGeneration = 0;
    bool backgrounded = false;
    bool sentWarning = false;
    FEvent event{};
    while (!IsExitRequested() && WaitEvent(event))
    {
        @autoreleasepool {
            const auto& state = event.State;
            log(std::string(Name(event.Type)) + " generation=" + std::to_string(state.WindowGeneration));
            if (event.Type == EEventType::StateRestored || event.Type == EEventType::WindowCreated)
            {
                const auto current = GetState();
                if (!current.HasWindow || current.WindowGeneration != state.WindowGeneration ||
                    restoredGeneration == state.WindowGeneration)
                    continue;
                constexpr std::byte Version{1};
                const auto restored = GetRestoredState();
                if (!restored.empty() && (restored.size() != 2 || restored.front() != Version))
                {
                    log("FAIL invalid restored bytes");
                    return 3;
                }
                const unsigned count = restored.empty() ? 1 : (std::to_integer<unsigned>(restored[1]) + 1) % 256;
                snapshot = {Version, static_cast<std::byte>(count)};
                if (!SetSavedState(snapshot))
                {
                    log("FAIL publishing snapshot");
                    return 4;
                }
                if (!restored.empty())
                    restoredGeneration = state.WindowGeneration;
                log(std::string("SNAPSHOT restored=") + (restored.empty() ? "0" : "1") +
                    " count=" + std::to_string(count));
            }
            if (event.Type == EEventType::Background)
                backgrounded = true;
            if (state.Active && state.HasWindow && (event.Type == EEventType::Active ||
                event.Type == EEventType::WindowCreated || event.Type == EEventType::WindowResized))
            {
                const auto current = GetState();
                if (!current.Active || !current.HasWindow || current.WindowGeneration != state.WindowGeneration)
                    continue;
                const bool valid = CheckWindow(current);
                const auto after = GetState();
                if (!after.Active || !after.HasWindow || after.WindowGeneration != current.WindowGeneration ||
                    after.ExitRequested)
                    continue;
                if (!valid)
                {
                    log("FAIL window or metrics");
                    return 5;
                }
                const auto& m = current.Metrics;
                log("WINDOW main=1 width=" + std::to_string(m.Width) + " height=" + std::to_string(m.Height)
                    + " scale=" + std::to_string(m.Scale) + " safe=" + std::to_string(m.SafeTop) + ","
                    + std::to_string(m.SafeLeft) + "," + std::to_string(m.SafeBottom) + ","
                    + std::to_string(m.SafeRight));
                if (!run.empty() && !sentWarning)
                {
                    // Exercise the real delegate methods deterministically. This
                    // does not simulate OS process reclamation or memory pressure.
                    sentWarning = true;
                    bool stateOK = false;
                    if (!WithWindow([&](void* rawWindow, void*) {
                        UIWindowScene* scene = ((__bridge UIWindow*)rawWindow).windowScene;
                        id<UISceneDelegate> delegate = scene.delegate;
                        NSUserActivity* activity = [delegate stateRestorationActivityForScene:scene];
                        if (!activity)
                            return;
                        if (GetRestoredState().empty())
                        {
                            [delegate scene:scene restoreInteractionStateWithUserActivity:activity];
                            const auto copy = GetRestoredState();
                            if (copy.size() != 2 || copy[0] != snapshot[0] || copy[1] != snapshot[1])
                                return;
                        }
                        stateOK = true;
                        UIApplication* app = UIApplication.sharedApplication;
                        [app.delegate applicationDidReceiveMemoryWarning:app];
                    }) || !stateOK)
                    {
                        log("FAIL scene state or memory-warning callback");
                        return 6;
                    }
                    log("DELEGATE state=1");
                }
                if (!run.empty() && backgrounded)
                {
                    log("REQUEST_EXIT");
                    RequestExit();
                }
            }
        }
    }
    if (!IsExitRequested() || RunOnMainThread([] {}) || WithWindow([](void*, void*) {}))
    {
        log("FAIL UI access after stop");
        return 7;
    }
    log("LEAVE exit=1");
    return 0;
}
