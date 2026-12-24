#import <UIKit/UIKit.h>
#import <dispatch/dispatch.h>
#include "../MahoMain.h"
#include "Lifecycle.h"
#include <Core/HAL/Detail/MobileWindow.h>
#include <cstdlib>
#include <exception>

namespace
{
using Maho::IOS::EEventType;
using Maho::IOS::FWindowMetrics;

int LaunchArgc;
char** LaunchArgv;
thread_local bool InMahoMain = false;

// The scene delegate owns the window. This weak reference is main-thread only.
__weak UIWindow* CurrentWindow = nil;
NSString* const ActivityType = @"org.maho.runtime.scene-state";
NSString* const SnapshotKey = @"MahoState.v1";

Maho::IOS::Detail::FLifecycle& Life()
{
    // Process lifetime. UIKit may terminate without joining a waiting GCD task.
    static auto* const instance = new Maho::IOS::Detail::FLifecycle;
    return *instance;
}

FWindowMetrics Measure(UIWindow* window)
{
    UIView* view = window.rootViewController.view;
    const CGSize size = view.bounds.size;
    const UIEdgeInsets insets = view.safeAreaInsets;
    return {size.width, size.height, window.windowScene.screen.scale,
            insets.top, insets.left, insets.bottom, insets.right};
}

void UpdateWindowState(UIWindow* window)
{
    const auto state = Life().Snapshot();
    Maho::HAL::Detail::UpdateIOSWindow((__bridge void*)window, state.Active, !state.Foreground);
}

void UpdateMetrics(UIWindow* window)
{
    if (window && window == CurrentWindow)
    {
        Life().Resize(Measure(window));
        UpdateWindowState(window);
    }
}

NSData* ReadState(NSUserActivity* activity)
{
    if (![activity.activityType isEqualToString:ActivityType])
        return nil;
    NSData* data = activity.userInfo[SnapshotKey];
    if (![data isKindOfClass:NSData.class] || data.length > Maho::IOS::MaxSavedStateSize)
        return nil;
    return data;
}

void RunApplication()
{
    @autoreleasepool {
        InMahoMain = true;
        Maho::HAL::Detail::BindIOSWindowSource(true);
        int code = EXIT_FAILURE;
        try {
            code = MahoMain(LaunchArgc, LaunchArgv);
        } catch (const std::exception& error) {
            NSLog(@"MahoMain: %s", error.what());
        } catch (...) {
            NSLog(@"MahoMain: unhandled exception");
        }
        Maho::HAL::Detail::BindIOSWindowSource(false);
        InMahoMain = false;
        Maho::IOS::RequestExit();
        NSLog(@"MahoMain returned %d", code);
    }
}
} // namespace

namespace Maho::IOS
{
FLifecycleState GetState() { return Life().Snapshot(); }
bool IsExitRequested() { return GetState().ExitRequested; }
void RequestExit()
{
    Maho::HAL::Detail::StopIOSWindow();
    Life().Notify(EEventType::ExitRequested);
}

bool WaitEvent(FEvent& event, std::chrono::milliseconds timeout)
{
    return InMahoMain && Life().Wait(event, timeout);
}

bool PollEvent(FEvent& event) { return WaitEvent(event, std::chrono::milliseconds::zero()); }

bool RunOnMainThread(const std::function<void()>& action)
{
    if (!action || IsExitRequested())
        return false;
    if ([NSThread isMainThread])
    {
        action();
        return true;
    }

    // Never dispatch while holding a lifecycle lock. Keep C++ unwinding off
    // the dispatch boundary and propagate any exception to the caller.
    bool ran = false;
    std::exception_ptr failure;
    const auto invoke = [&] {
        if (IsExitRequested())
            return;
        try { action(); ran = true; }
        catch (...) { failure = std::current_exception(); }
    };
    dispatch_sync(dispatch_get_main_queue(), ^{ invoke(); });
    if (failure)
        std::rethrow_exception(failure);
    return ran;
}

bool WithWindow(const std::function<void(void*, void*)>& visitor)
{
    const auto expected = GetState();
    if (!visitor || !expected.HasWindow)
        return false;
    bool visited = false;
    const bool ran = RunOnMainThread([&] {
        const auto current = GetState();
        UIWindow* window = CurrentWindow;
        UIView* view = window.rootViewController.view;
        if (!current.HasWindow || current.WindowGeneration != expected.WindowGeneration ||
            !window || !view || !window.windowScene)
            return;
        visitor((__bridge void*)window, (__bridge void*)view);
        visited = true;
    });
    return ran && visited;
}

std::vector<std::byte> GetRestoredState()
{
    const auto bytes = Life().RestoredBytes();
    return bytes ? *bytes : std::vector<std::byte>{};
}

bool SetSavedState(std::span<const std::byte> bytes) { return Life().Publish(bytes); }
} // namespace Maho::IOS

@interface MahoAppDelegate : UIResponder <UIApplicationDelegate>
@end

@implementation MahoAppDelegate
- (BOOL)application:(UIApplication*)application
        didFinishLaunchingWithOptions:(NSDictionary*)options
{
    if (Life().Begin())
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{ RunApplication(); });
    return YES;
}
- (void)applicationDidReceiveMemoryWarning:(UIApplication*)application
{
    Life().Notify(EEventType::LowMemory);
}
- (void)applicationWillTerminate:(UIApplication*)application
{
    // This callback is best-effort. Never join on the main queue.
    Maho::HAL::Detail::StopIOSWindow();
    Life().Notify(EEventType::Terminating);
}
@end

@interface MahoRootController : UIViewController
@end

@implementation MahoRootController
- (BOOL)prefersPointerLocked
{
    return Maho::HAL::Detail::IOSPrefersPointerLocked();
}
- (void)viewDidLayoutSubviews
{
    [super viewDidLayoutSubviews];
    UpdateMetrics(self.view.window);
}
- (void)viewSafeAreaInsetsDidChange
{
    [super viewSafeAreaInsetsDidChange];
    UpdateMetrics(self.view.window);
}
@end

@interface MahoEventWindow : UIWindow
@end

@implementation MahoEventWindow
- (void)sendEvent:(UIEvent*)event
{
    if (self == CurrentWindow)
        Maho::HAL::Detail::ForwardIOSInput((__bridge void*)self, (__bridge void*)event);
    [super sendEvent:event];
}
@end

@interface MahoSceneDelegate : UIResponder <UIWindowSceneDelegate>
@property(nonatomic, strong) UIWindow* window;
@end

@implementation MahoSceneDelegate
- (void)scene:(UIScene*)scene
        willConnectToSession:(UISceneSession*)session
        options:(UISceneConnectionOptions*)options
{
    if (![scene isKindOfClass:UIWindowScene.class])
        return;

    UIWindow* window = [[MahoEventWindow alloc] initWithWindowScene:(UIWindowScene*)scene];
    self.window = window;
    MahoRootController* root = [MahoRootController new];
    root.view.backgroundColor = UIColor.systemBackgroundColor;
    window.rootViewController = root;
    [window makeKeyAndVisible];
    [root.view layoutIfNeeded];

    CurrentWindow = window;
    NSData* data = ReadState(session.stateRestorationActivity);
    Life().Connect(Measure(window), {static_cast<const std::byte*>(data.bytes), data.length});
    UpdateWindowState(window);
}

- (BOOL)ownsScene:(UIScene*)scene
{
    UIWindow* window = self.window;
    return window && window == CurrentWindow && window.windowScene == scene;
}

- (void)sceneWillEnterForeground:(UIScene*)scene
{
    if ([self ownsScene:scene])
    {
        Life().Notify(EEventType::Foreground);
        UpdateWindowState(self.window);
    }
}
- (void)sceneDidBecomeActive:(UIScene*)scene
{
    if ([self ownsScene:scene])
    {
        UpdateMetrics(self.window);
        Life().Notify(EEventType::Active);
        UpdateWindowState(self.window);
    }
}
- (void)sceneWillResignActive:(UIScene*)scene
{
    if ([self ownsScene:scene])
    {
        Life().Notify(EEventType::Inactive);
        UpdateWindowState(self.window);
    }
}
- (void)sceneDidEnterBackground:(UIScene*)scene
{
    if ([self ownsScene:scene])
    {
        Life().Notify(EEventType::Background);
        // After RequestExit the lifecycle snapshot stops changing, but
        // UIKit still needs us to retire outstanding presentation access.
        Maho::HAL::Detail::UpdateIOSWindow((__bridge void*)self.window, false, true);
    }
}
- (void)sceneDidDisconnect:(UIScene*)scene
{
    // UIKit may already have detached the window from its UIWindowScene.
    if (self.window && self.window == CurrentWindow)
    {
        Maho::HAL::Detail::UpdateIOSWindow(nullptr, false, true);
        CurrentWindow = nil;
        Life().Notify(EEventType::WindowDestroyed);
    }
    self.window = nil;
}

- (void)windowScene:(UIWindowScene*)scene
        didUpdateCoordinateSpace:(id<UICoordinateSpace>)previousCoordinateSpace
        interfaceOrientation:(UIInterfaceOrientation)previousInterfaceOrientation
        traitCollection:(UITraitCollection*)previousTraitCollection
{
    if ([self ownsScene:scene])
        UpdateMetrics(self.window);
}

- (NSUserActivity*)stateRestorationActivityForScene:(UIScene*)scene
{
    if (![self ownsScene:scene])
        return nil;
    const auto bytes = Life().Capture();
    if (!bytes)
        return nil;
    NSUserActivity* activity = [[NSUserActivity alloc] initWithActivityType:ActivityType];
    activity.eligibleForHandoff = NO;
    activity.eligibleForSearch = NO;
    activity.eligibleForPublicIndexing = NO;
    activity.userInfo = @{SnapshotKey: [NSData dataWithBytes:bytes->data() length:bytes->size()]};
    return activity;
}

- (void)scene:(UIScene*)scene restoreInteractionStateWithUserActivity:(NSUserActivity*)activity
{
    if (![self ownsScene:scene])
        return;
    NSData* data = ReadState(activity);
    Life().RestoreLater({static_cast<const std::byte*>(data.bytes), data.length});
}
@end

int main(int argc, char* argv[])
{
    @autoreleasepool {
        LaunchArgc = argc;
        LaunchArgv = argv;
        return UIApplicationMain(argc, argv, nil, NSStringFromClass(MahoAppDelegate.class));
    }
}
