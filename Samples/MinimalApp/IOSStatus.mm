#import <UIKit/UIKit.h>
#include <Runtime/Platform/IOSLifecycle.h>

namespace
{
void ShowResult(UIWindow* window, int code)
{
    UIView* root = window.rootViewController.view;
    constexpr NSInteger StatusTag = 22001;
    if (!root || window.windowLevel != UIWindowLevelNormal || [root viewWithTag:StatusTag])
        return;
    UILabel* label = [[UILabel alloc] initWithFrame:root.bounds];
    label.tag = StatusTag;
    label.autoresizingMask = UIViewAutoresizingFlexibleWidth | UIViewAutoresizingFlexibleHeight;
    label.textAlignment = NSTextAlignmentCenter;
    label.textColor = UIColor.labelColor;
    label.text = [NSString stringWithFormat:@"MahoMain → %d", code];
    [root addSubview:label];
}
} // namespace

void ShowIOSStatus(int code)
{
    (void)Maho::IOS::RunOnMainThread([code] {
        // This short sample can finish before the first scene connects. Keep
        // its result visible on subsequent windows for the life of the sample.
        [NSNotificationCenter.defaultCenter addObserverForName:UIWindowDidBecomeKeyNotification
            object:nil queue:nil usingBlock:^(NSNotification* notification) {
                ShowResult((UIWindow*)notification.object, code);
            }];
        (void)Maho::IOS::WithWindow([code](void* window, void*) {
            ShowResult((__bridge UIWindow*)window, code);
        });
    });
}
