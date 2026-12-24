#import <UIKit/UIKit.h>
#import <GameController/GameController.h>
#import <QuartzCore/QuartzCore.h>
#import <QuartzCore/CAMetalLayer.h>
#import <dispatch/dispatch.h>
#include "../MobileWindow.h"
#include "TextInput.h"
#include <Core/HAL/Detail/MobileWindow.h>
#include <cmath>
#include <exception>
#include <numbers>

using namespace Maho::HAL;
using namespace Maho::HAL::Detail;

namespace
{
thread_local bool EntryThread = false;

// UIKit can outlive the C++ application. Only the scene delegate owns the
// window. All UIKit object access, including a visit, stays on the main queue.
FMobileWindowSource& Source()
{
    static auto* const instance = new FMobileWindowSource;
    return *instance;
}
__weak UIWindow* HostedWindow;
__weak UIView* HostedView;
bool HostedActive = false;
bool HostedBackground = false;
CAMetalLayer* PresentationLayer;

// The scene delegate keeps its original root view and responder chain.
// Geometry and attachment belong to the main queue, including on rotation.
void LayoutPresentation(UIView* view, const FWindowMetrics& metrics)
{
    if (!PresentationLayer || !view)
        return;
    [CATransaction begin];
    [CATransaction setDisableActions:YES];
    if (PresentationLayer.superlayer != view.layer)
        [view.layer insertSublayer:PresentationLayer atIndex:0];
    PresentationLayer.frame = view.bounds;
    if (metrics.Scale > 0)
        PresentationLayer.contentsScale = metrics.Scale;
    if (metrics.PixelWidth > 0 && metrics.PixelHeight > 0)
        PresentationLayer.drawableSize = CGSizeMake(metrics.PixelWidth, metrics.PixelHeight);
    [CATransaction commit];
}

void RemovePresentation()
{
    [PresentationLayer removeFromSuperlayer];
    PresentationLayer = nil;
}
} // namespace

// The proxy is a native text document, never a visible field or hit target.
// All native callbacks and all changes of responder happen on the main queue.
@interface MahoHALTextProxy : UITextView <UITextViewDelegate>
{
    FTextInputState _edit;
    std::uint64_t _ticket;
    bool _muted;
}
- (BOOL)load:(const FTextInputState&)edit ticket:(std::uint64_t)ticket;
- (void)finish:(BOOL)cancel;
- (BOOL)editing;
@end

@implementation MahoHALTextProxy
- (BOOL)pointInside:(CGPoint)point withEvent:(UIEvent*)event { return NO; }
- (BOOL)editing { return _edit.Session != 0; }
- (BOOL)load:(const FTextInputState&)edit ticket:(std::uint64_t)ticket
{
    const bool changed = !SameDocument(_edit, edit);
    const bool inputChanged = !_edit.Session || _edit.Keyboard != edit.Keyboard;
    _edit = edit;
    _ticket = ticket;
    _muted = true;
    if (!self.delegate)
    {
        self.delegate = self;
        self.alpha = 0.001;
        self.backgroundColor = UIColor.clearColor;
        self.textColor = UIColor.clearColor;
        self.tintColor = UIColor.clearColor;
        self.scrollEnabled = NO;
    }
    if (inputChanged)
    {
        self.secureTextEntry = edit.Keyboard == EKeyboardType::Password;
        self.keyboardType = edit.Keyboard == EKeyboardType::Number ? UIKeyboardTypeNumberPad
            : edit.Keyboard == EKeyboardType::Email ? UIKeyboardTypeEmailAddress : UIKeyboardTypeDefault;
        self.returnKeyType = edit.Keyboard == EKeyboardType::Multiline ? UIReturnKeyDefault : UIReturnKeyDone;
    }
    if (changed)
    {
        [super unmarkText];
        self.text = Document(edit);
        if (edit.MarkedStart >= 0)
        {
            self.selectedRange = Mark(edit);
            [super setMarkedText:[self.text substringWithRange:Mark(edit)]
                   selectedRange:RelativeSelection(edit)];
        }
        else
            self.selectedRange = Selection(edit);
    }
    if (inputChanged && self.isFirstResponder)
        [self reloadInputViews];
    const BOOL ok = self.isFirstResponder || [self becomeFirstResponder];
    _muted = false;
    return ok;
}
- (void)finish:(BOOL)cancel
{
    if (!_edit.Session)
        return;
    if (cancel)
    {
        FWindowEvent item{EWindowEvent::TextCancelled};
        item.Edit.Session = _edit.Session;
        Source().Input(_ticket, std::move(item));
    }
    _muted = true;
    _edit = {};
    self.delegate = nil;
    [self resignFirstResponder];
    self.text = @"";
    [self removeFromSuperview];
}
- (CGRect)caretRectForPosition:(UITextPosition*)position
{
    const auto& r = _edit.Caret;
    return [self convertRect:CGRectMake(r.X, r.Y, std::max(1, r.Width), std::max(1, r.Height))
                      fromView:self.superview];
}
- (CGRect)firstRectForRange:(UITextRange*)range { return [self caretRectForPosition:range.start]; }
- (void)publishEdit
{
    if (_muted || !_edit.Session)
        return;
    NSRange mark = NSMakeRange(NSNotFound, 0);
    UITextRange* range = self.markedTextRange;
    if (range)
    {
        const NSInteger at = [self offsetFromPosition:self.beginningOfDocument toPosition:range.start];
        const NSInteger length = [self offsetFromPosition:range.start toPosition:range.end];
        if (at >= 0 && length > 0)
            mark = NSMakeRange(at, length);
    }
    PublishDocument(_edit, self.text, self.selectedRange, mark,
        [self](FWindowEvent item) { Source().Input(self->_ticket, std::move(item)); });
}
- (void)textViewDidChange:(UITextView*)view { [self publishEdit]; }
- (void)textViewDidChangeSelection:(UITextView*)view { [self publishEdit]; }
- (void)textViewDidEndEditing:(UITextView*)view { if (!_muted) [self finish:YES]; }
- (BOOL)handleReturn:(NSString*)text
{
    if (_muted || !_edit.Session || _edit.Keyboard == EKeyboardType::Multiline ||
        (![text isEqualToString:@"\n"] && ![text isEqualToString:@"\r"]))
        return NO;
    FWindowEvent item{EWindowEvent::TextAction};
    item.Edit.Session = _edit.Session;
    Source().Input(_ticket, std::move(item));
    return YES;
}
- (BOOL)textView:(UITextView*)view shouldChangeTextInRange:(NSRange)range replacementText:(NSString*)text
{
    return ![self handleReturn:text];
}
- (void)setMarkedText:(NSString*)text selectedRange:(NSRange)range
{
    const bool previous = std::exchange(_muted, true);
    [super setMarkedText:text selectedRange:range];
    _muted = previous;
    [self publishEdit];
}
- (void)unmarkText
{
    [super unmarkText];
    [self publishEdit];
}
- (void)insertText:(NSString*)text
{
    // Catch Return before suppressing UIKit's intermediate selection callbacks.
    if ([self handleReturn:text])
        return;
    const bool previous = std::exchange(_muted, true);
    [super insertText:text];
    _muted = previous;
    [self publishEdit];
}
@end

@interface MahoHALSurfaceInput : NSObject <UIGestureRecognizerDelegate>
{
    __weak UIView* _view;
    BOOL _oldMultitouch;
    UIHoverGestureRecognizer* _hover;
    UIPanGestureRecognizer* _wheel;
    MahoHALTextProxy* _editor;
    GCMouseMoved _raw;
    std::uint64_t _ticket;
    std::uint64_t _rawGeneration;
    std::uint64_t _keyboardSession;
    bool _keyboardVisible;
    bool _requested;
    bool _locked;
    bool _focused;
}
- (void)attach:(UIView*)view ticket:(std::uint64_t)ticket;
- (void)setFocused:(BOOL)focused;
- (void)detach;
- (BOOL)editing;
- (BOOL)lockRequested;
- (std::errc)setCursor:(FCursorOptions)options;
- (std::errc)setEdit:(const FTextInputState*)edit;
@end

@implementation MahoHALSurfaceInput
- (void)attach:(UIView*)view ticket:(std::uint64_t)ticket
{
    _ticket = ticket;
    _view = view;
    _oldMultitouch = view.multipleTouchEnabled;
    view.multipleTouchEnabled = YES;
    _hover = [[UIHoverGestureRecognizer alloc] initWithTarget:self action:@selector(hover:)];
    _hover.allowedTouchTypes = @[@(UITouchTypeIndirectPointer)];
    _wheel = [[UIPanGestureRecognizer alloc] initWithTarget:self action:@selector(wheel:)];
    _wheel.allowedTouchTypes = @[];
    _wheel.allowedScrollTypesMask = UIScrollTypeMaskAll;
    _hover.cancelsTouchesInView = _wheel.cancelsTouchesInView = NO;
    _hover.delegate = _wheel.delegate = self;
    [view addGestureRecognizer:_hover];
    [view addGestureRecognizer:_wheel];
    NSNotificationCenter* center = NSNotificationCenter.defaultCenter;
    [center addObserver:self selector:@selector(visibilityChanged:)
        name:UIWindowDidBecomeVisibleNotification object:HostedWindow];
    [center addObserver:self selector:@selector(visibilityChanged:)
        name:UIWindowDidBecomeHiddenNotification object:HostedWindow];
    [center addObserver:self selector:@selector(lockChanged:)
        name:UIPointerLockStateDidChangeNotification object:nil];
    [center addObserver:self selector:@selector(keyboard:)
        name:UIKeyboardWillChangeFrameNotification object:nil];
    [center addObserver:self selector:@selector(keyboard:)
        name:UIKeyboardWillHideNotification object:nil];
    [center addObserver:self selector:@selector(connected:) name:GCMouseDidConnectNotification object:nil];
    [center addObserver:self selector:@selector(disconnected:) name:GCMouseDidDisconnectNotification object:nil];
}
- (void)visibilityChanged:(NSNotification*)note
{
    UIWindow* window = HostedWindow;
    if (window && window == note.object && _view == HostedView)
        UpdateIOSWindow((__bridge void*)window, HostedActive, HostedBackground);
}
- (BOOL)gestureRecognizer:(UIGestureRecognizer*)gesture
       shouldRecognizeSimultaneouslyWithGestureRecognizer:(UIGestureRecognizer*)other { return YES; }
- (void)hover:(UIHoverGestureRecognizer*)gesture
{
    if (!_focused || _locked || (gesture.state != UIGestureRecognizerStateBegan &&
                                 gesture.state != UIGestureRecognizerStateChanged))
        return;
    const CGPoint p = [gesture locationInView:_view];
    FWindowEvent item{EWindowEvent::MouseMove};
    item.X = p.x;
    item.Y = p.y;
    Source().Input(_ticket, std::move(item));
}
- (void)wheel:(UIPanGestureRecognizer*)gesture
{
    const CGPoint p = [gesture locationInView:_view];
    const CGPoint delta = [gesture translationInView:_view];
    [gesture setTranslation:CGPointZero inView:_view];
    if (!_focused || (delta.x == 0 && delta.y == 0) || gesture.state == UIGestureRecognizerStateCancelled)
        return;
    FWindowEvent item{EWindowEvent::Wheel};
    item.X = p.x;
    item.Y = p.y;
    item.DeltaX = -delta.x;
    item.DeltaY = delta.y;
    Source().Input(_ticket, std::move(item));
}
- (void)keyboard:(NSNotification*)note
{
    UIView* view = _view;
    if (!view || !_keyboardSession)
        return;
    FWindowEvent item{EWindowEvent::KeyboardChanged};
    item.Edit.Session = _keyboardSession;
    if (![note.name isEqualToString:UIKeyboardWillHideNotification])
    {
        NSValue* value = note.userInfo[UIKeyboardFrameEndUserInfoKey];
        const CGRect frame = [view convertRect:value.CGRectValue
                            fromCoordinateSpace:view.window.windowScene.screen.coordinateSpace];
        const CGRect area = CGRectIntersection(frame, view.bounds);
        if (!CGRectIsEmpty(area))
            item.KeyboardFrame = {int(std::lround(area.origin.x)), int(std::lround(area.origin.y)),
                                  int(std::lround(area.size.width)), int(std::lround(area.size.height))};
    }
    const bool visible = item.KeyboardFrame.Width > 0 && item.KeyboardFrame.Height > 0;
    if (visible || _keyboardVisible)
        Source().Input(_ticket, std::move(item));
    _keyboardVisible = visible;
}
- (void)endEdit:(BOOL)cancel
{
    [_editor finish:cancel];
    _editor = nil;
    if (_keyboardVisible)
    {
        FWindowEvent hidden{EWindowEvent::KeyboardChanged};
        hidden.Edit.Session = _keyboardSession;
        Source().Input(_ticket, std::move(hidden));
    }
    _keyboardVisible = false;
    _keyboardSession = 0;
}
- (BOOL)editing { return [_editor editing]; }
- (std::errc)setEdit:(const FTextInputState*)edit
{
    if (!edit)
    {
        [self endEdit:NO];
        return {};
    }
    UIView* view = _view;
    if (!_focused || !view.window)
        return std::errc::resource_unavailable_try_again;
    // Never rebind a native text document. Late IME callbacks target the
    // retired responder whose delegate and session have already been cleared.
    if (_editor && (_keyboardSession != edit->Session || ![_editor editing]))
        [self endEdit:NO];
    if (!_editor)
    {
        _editor = [[MahoHALTextProxy alloc] initWithFrame:view.bounds];
        if (!_editor)
            return std::errc::not_enough_memory;
        _editor.autoresizingMask = UIViewAutoresizingFlexibleWidth | UIViewAutoresizingFlexibleHeight;
        [view addSubview:_editor];
    }
    _keyboardSession = edit->Session;
    if ([_editor load:*edit ticket:_ticket])
        return {};
    [self endEdit:NO];
    return std::errc::resource_unavailable_try_again;
}
- (BOOL)lockRequested { return _requested; }
- (void)lockChanged:(NSNotification*)note
{
    const bool locked = _requested && _view.window.windowScene.pointerLockState.locked;
    if (_locked == locked)
        return;
    _locked = locked;
    if (!locked)
        [self setCursor:FCursorOptions{}];
    Source().Input(_ticket, {locked ? EWindowEvent::CaptureGained : EWindowEvent::CaptureLost});
}
- (BOOL)connect:(GCMouse*)mouse
{
    GCMouseInput* input = mouse.mouseInput;
    if (!input || mouse.handlerQueue != dispatch_get_main_queue() ||
        (input.mouseMovedHandler && input.mouseMovedHandler != _raw))
        return NO;
    input.mouseMovedHandler = _raw;
    return YES;
}
- (void)connected:(NSNotification*)note
{
    if (_raw && ![self connect:note.object])
    {
        [self setCursor:FCursorOptions{}];
        Source().Input(_ticket, {EWindowEvent::CaptureLost});
    }
}
- (void)disconnected:(NSNotification*)note
{
    GCMouse* mouse = note.object;
    if (_raw && mouse.mouseInput.mouseMovedHandler == _raw)
        mouse.mouseInput.mouseMovedHandler = nil;
}
- (void)stopRaw
{
    if (!_raw)
        return;
    for (GCMouse* mouse in [GCMouse mice])
        if (mouse.mouseInput.mouseMovedHandler == _raw)
            mouse.mouseInput.mouseMovedHandler = nil;
    _raw = nil;
}
- (std::errc)setCursor:(FCursorOptions)options
{
    const bool request = options.Confine || options.Capture || !options.Visible;
    UIViewController* controller = _view.window.rootViewController;
    if (request && (options.Visible || !_view.window.windowScene.pointerLockState))
        return std::errc::not_supported;
    if (!_focused && (request || options.RawMotion))
        return std::errc::resource_unavailable_try_again;
    if (options.RawMotion && !_raw)
    {
        __weak MahoHALSurfaceInput* target = self;
        const auto generation = ++_rawGeneration;
        _raw = ^(GCMouseInput* input, float dx, float dy) {
            if (![NSThread isMainThread]) return;
            MahoHALSurfaceInput* owner = target;
            if (!owner || !owner->_focused || !owner->_raw || owner->_rawGeneration != generation ||
                owner->_raw != input.mouseMovedHandler ||
                (owner->_requested && !owner->_locked))
                return;
            FWindowEvent item{EWindowEvent::RawMotion};
            item.DeltaX = dx;
            item.DeltaY = -dy;
            Source().Input(owner->_ticket, std::move(item));
        };
        for (GCMouse* mouse in [GCMouse mice])
        {
            if (![self connect:mouse])
            {
                [self stopRaw];
                return std::errc::device_or_resource_busy;
            }
        }
    }
    else if (!options.RawMotion)
        [self stopRaw];
    if (_requested != request)
    {
        _requested = request;
        if (!request)
            _locked = false;
        [controller setNeedsUpdateOfPrefersPointerLocked];
        [self lockChanged:nil];
    }
    return {};
}
- (void)setFocused:(BOOL)focused
{
    _focused = focused;
    if (!focused)
    {
        [self endEdit:YES];
        const bool captured = _requested || _raw;
        [self setCursor:FCursorOptions{}];
        if (captured)
            Source().Input(_ticket, {EWindowEvent::CaptureLost});
    }
}
- (void)detach
{
    [NSNotificationCenter.defaultCenter removeObserver:self];
    [self setFocused:NO];
    [_view removeGestureRecognizer:_hover];
    [_view removeGestureRecognizer:_wheel];
    _view.multipleTouchEnabled = _oldMultitouch;
    _view = nil;
    _ticket = 0;
}
@end

namespace
{
MahoHALSurfaceInput* Surface;

void EnsureSurface(bool focused)
{
    const auto ticket = Source().BeginInput((__bridge void*)HostedWindow);
    UIView* view = HostedView;
    if (ticket && view && !Surface)
    {
        Surface = [MahoHALSurfaceInput new];
        [Surface attach:view ticket:ticket];
    }
    [Surface setFocused:focused];
}

template<class F>
void OnMain(const F& work)
{
    if ([NSThread isMainThread])
        work();
    else
        dispatch_sync(dispatch_get_main_queue(), ^{ @autoreleasepool { work(); } });
}

class FIOSDriver final : public FMobileWindowDriver
{
public:
    FIOSDriver(FMobileWindowSource& source, FWindowEvents& events) : FMobileWindowDriver(source, events)
    {
        OnMain([] {
            UIWindow* window = HostedWindow;
            if (window)
                UpdateIOSWindow((__bridge void*)window, HostedActive, HostedBackground);
        });
    }
    ~FIOSDriver() override
    {
        // Retiring the input ticket first prevents layout callbacks during
        // responder teardown from attaching recognizers to the old session.
        Source.Detach();
        OnMain([] {
            RemovePresentation();
            [Surface detach];
            Surface = nil;
        });
    }

    template<class F>
    bool Configure(FWindowId identity, std::error_code& ec, F action)
    {
        std::errc result{};
        std::exception_ptr failure;
        OnMain([&] {
            FWindowMetrics metrics{};
            if (!Source.GetMetrics(identity, metrics, ec)) return;
            if (!Surface) { result = std::errc::resource_unavailable_try_again; return; }
            try { result = action(Surface); }
            catch (...) { failure = std::current_exception(); }
        });
        if (failure) std::rethrow_exception(failure);
        return !ec && (result == std::errc{} || Fail(ec, result));
    }
    bool SetTextInput(FWindowId identity, const FTextInputState* edit, std::error_code& ec) override
    {
        return Configure(identity, ec, [edit](MahoHALSurfaceInput* surface) { return [surface setEdit:edit]; });
    }
    bool SetCursorOptions(FWindowId identity, FCursorOptions options, std::error_code& ec) override
    {
        return Configure(identity, ec, [options](MahoHALSurfaceInput* surface) { return [surface setCursor:options]; });
    }

    bool AcquireSurface(FWindowId id, FWindowSurface& out, std::error_code& ec) override
    {
        FWindowSurface lease;
        std::exception_ptr failure;
        OnMain([&] {
            UIWindow* window = HostedWindow;
            UIView* view = HostedView;
            if (!window || !view || !window.windowScene || view != window.rootViewController.view ||
                view.window != window)
                return;
            FWindowMetrics metrics{};
            if (!Source.GetMetrics(id, metrics, ec))
                return;
            if (HostedBackground)
            {
                Fail(ec, std::errc::resource_unavailable_try_again);
                return;
            }
            CAMetalLayer* layer = PresentationLayer;
            if (!layer)
                layer = [CAMetalLayer layer];
            if (!layer || !view.layer)
            {
                Fail(ec, std::errc::resource_unavailable_try_again);
                return;
            }
            try
            {
                if (Source.AcquireSurface(EWindowPlatform::IOS, id, (__bridge void*)layer, lease, ec))
                {
                    PresentationLayer = layer;
                    LayoutPresentation(view, metrics);
                }
            }
            catch (...) { failure = std::current_exception(); }
        });
        if (failure) std::rethrow_exception(failure);
        if (!lease)
            return ec ? false : Fail(ec, std::errc::no_such_file_or_directory);
        out = std::move(lease);
        return true;
    }

    bool WithWindow(FWindowId id, const FWindowVisitor& visitor, std::error_code& ec) override
    {
        bool visited = false;
        std::exception_ptr failure;
        const auto visit = [&] {
            @autoreleasepool {
                UIWindow* window = HostedWindow;
                UIView* view = HostedView;
                if (!window || !view || !window.windowScene || view != window.rootViewController.view)
                    return;
                try { visited = Source.Visit(EWindowPlatform::IOS, id, visitor, ec); }
                catch (...) { failure = std::current_exception(); }
            }
        };
        if ([NSThread isMainThread]) visit();
        else dispatch_sync(dispatch_get_main_queue(), ^{ visit(); });
        if (failure) std::rethrow_exception(failure);
        if (!visited && !ec) return Fail(ec, std::errc::no_such_file_or_directory);
        return visited;
    }
};

void Text(std::uint64_t session, NSString* string) noexcept
{
    const NSUInteger length = string.length;
    for (NSUInteger i = 0; i < length; ++i)
    {
        char32_t scalar = [string characterAtIndex:i];
        if (scalar >= 0xd800 && scalar <= 0xdbff && i + 1 < length)
        {
            const char32_t low = [string characterAtIndex:i + 1];
            if (low >= 0xdc00 && low <= 0xdfff)
            {
                scalar = 0x10000 + ((scalar - 0xd800) << 10) + low - 0xdc00;
                ++i;
            }
        }
        if (scalar >= 0xd800 && scalar <= 0xdfff) scalar = 0xfffd;
        if (!scalar || (scalar >= 0xf700 && scalar <= 0xf8ff)) continue;
        FWindowEvent item{EWindowEvent::Text};
        item.TextSource = ETextSource::KeyLayout;
        item.Codepoint = scalar;
        Source().Input(session, std::move(item));
    }
}

void Keys(std::uint64_t session, UIPressesEvent* event) noexcept
{
    for (UIPress* press in event.allPresses)
    {
        UIKey* key = press.key;
        if (!key || press.phase == UIPressPhaseStationary || press.phase == UIPressPhaseChanged) continue;
        const bool up = press.phase == UIPressPhaseEnded || press.phase == UIPressPhaseCancelled;
        FWindowEvent item{up ? EWindowEvent::KeyUp : EWindowEvent::KeyDown};
        const auto hid = static_cast<std::uint32_t>(key.keyCode);
        item.NativeKey = hid;
        if ((hid >= 4 && hid <= static_cast<unsigned>(EKey::Menu)) || (hid >= 224 && hid <= 231))
            item.Key = static_cast<EKey>(hid);
        Source().Input(session, std::move(item));
        if (!up && ![Surface editing] && !(key.modifierFlags & (UIKeyModifierCommand | UIKeyModifierControl)))
            Text(session, key.characters);
    }
}

// No pointer values escape as input identifiers. Weak keys disappear even
// when UIKit cancels a stream while the application isn't listening.
void Touches(std::uint64_t session, UIWindow* window, UIEvent* event) noexcept
{
    static NSMapTable<UITouch*, NSNumber*>* identifiers;
    static std::uint64_t next = 0;
    static std::uint64_t lastSession = 0;
    if (std::exchange(lastSession, session) != session)
        identifiers = [NSMapTable weakToStrongObjectsMapTable];
    UIView* view = window.rootViewController.view;
    for (UITouch* touch in event.allTouches)
    {
        if (touch.window != window) continue;
        const CGPoint point = [touch locationInView:view];
        FWindowEvent item;
        item.X = point.x;
        item.Y = point.y;
        if (touch.type == UITouchTypeIndirectPointer)
        {
            switch (touch.phase)
            {
            case UITouchPhaseBegan: item.Type = EWindowEvent::MouseDown; break;
            case UITouchPhaseEnded: item.Type = EWindowEvent::MouseUp; break;
            case UITouchPhaseCancelled: item.Type = EWindowEvent::CaptureLost; break;
            case UITouchPhaseMoved: item.Type = EWindowEvent::MouseMove; break;
            default: continue;
            }
            if (touch.phase == UITouchPhaseBegan)
                [identifiers setObject:@((event.buttonMask & UIEventButtonMaskSecondary) ? 1 : 0) forKey:touch];
            item.Button = [identifiers objectForKey:touch].intValue ? EMouseButton::Right : EMouseButton::Left;
        }
        else
        {
            item.Pointer = touch.type == UITouchTypePencil ? EPointerType::Pen :
                           touch.type == UITouchTypeIndirect ? EPointerType::Touchpad : EPointerType::Finger;
            if (touch.majorRadius > 0)
                item.ContactWidth = item.ContactHeight = 2 * touch.majorRadius;
            if ((item.Pointer == EPointerType::Pen ||
                 view.traitCollection.forceTouchCapability == UIForceTouchCapabilityAvailable) &&
                touch.maximumPossibleForce > 0)
                item.Pressure = std::clamp(double(touch.force / touch.maximumPossibleForce), 0.0, 1.0);
            if (item.Pointer == EPointerType::Pen)
            {
                const double altitude = touch.altitudeAngle;
                const double azimuth = [touch azimuthAngleInView:view];
                const double slope = std::cos(altitude);
                constexpr double degrees = 180.0 / std::numbers::pi;
                item.TiltX = std::atan2(std::cos(azimuth) * slope, std::sin(altitude)) * degrees;
                item.TiltY = std::atan2(std::sin(azimuth) * slope, std::sin(altitude)) * degrees;
                item.HasTilt = true;
            }
            switch (touch.phase)
            {
            case UITouchPhaseBegan: item.Type = EWindowEvent::TouchDown; break;
            case UITouchPhaseMoved: item.Type = EWindowEvent::TouchMove; break;
            case UITouchPhaseEnded: item.Type = EWindowEvent::TouchUp; break;
            case UITouchPhaseCancelled: item.Type = EWindowEvent::TouchCancel; break;
            default: continue;
            }
            if (touch.phase == UITouchPhaseBegan || ![identifiers objectForKey:touch])
                [identifiers setObject:@(++next) forKey:touch];
            item.TouchId = [identifiers objectForKey:touch].unsignedLongLongValue;
        }
        if (touch.phase == UITouchPhaseCancelled || touch.phase == UITouchPhaseEnded)
            [identifiers removeObjectForKey:touch];
        Source().Input(session, std::move(item));
    }
}
} // namespace

namespace Maho::HAL::Detail
{
void BindIOSWindowSource(bool bound) noexcept { EntryThread = bound; }
bool IsIOSEntryThread() noexcept { return EntryThread; }
bool IOSPrefersPointerLocked() noexcept { return [Surface lockRequested]; }

void UpdateIOSWindow(void* native, bool focused, bool background) noexcept
{
    // Resigning the old text responder can synchronously cause UIKit to
    // lay out the old hierarchy again. It must not publish another window.
    static bool detaching = false;
    if (detaching)
        return;
    UIWindow* window = (__bridge UIWindow*)native;
    UIView* view = window.rootViewController.view;
    if (HostedWindow != window || HostedView != view || (!window && (Surface || PresentationLayer)))
    {
        // Revoke the old generation and drain its owner before touching the
        // layer, even when UIKit has already cleared its weak window link.
        detaching = true;
        Source().Update(nullptr, nullptr, {});
        RemovePresentation();
        [Surface detach];
        Surface = nil;
        detaching = false;
    }
    HostedWindow = window;
    HostedView = view;
    HostedActive = focused;
    HostedBackground = background;
    FWindowMetrics m{};
    if (window && view)
    {
        const CGSize size = view.bounds.size;
        m.Scale = window.windowScene.screen.scale;
        m.Width = static_cast<int>(std::lround(size.width));
        m.Height = static_cast<int>(std::lround(size.height));
        m.PixelWidth = static_cast<int>(std::lround(size.width * m.Scale));
        m.PixelHeight = static_cast<int>(std::lround(size.height * m.Scale));
        m.Focused = focused;
        const auto safe = view.safeAreaInsets;
        m.SafeLeft = safe.left;
        m.SafeTop = safe.top;
        m.SafeRight = safe.right;
        m.SafeBottom = safe.bottom;
    }
    if (!background)
        LayoutPresentation(view, m);
    const bool visible = window && view && !window.isHidden && !view.isHidden;
    Source().Update(view ? native : nullptr, (__bridge void*)view, m, false, background, focused, visible);
    EnsureSurface(focused);
}

void ForwardIOSInput(void* native, void* input) noexcept
{
    const auto session = native ? Source().BeginInput(native) : 0;
    if (!session) return;
    UIEvent* event = (__bridge UIEvent*)input;
    if (event.type == UIEventTypeTouches)
        Touches(session, (__bridge UIWindow*)native, event);
    else if (event.type == UIEventTypePresses)
        Keys(session, (UIPressesEvent*)event);
}

// RequestExit only revokes. The layer stays attached until the owner has
// drained at driver teardown or scene disconnection.
void StopIOSWindow() noexcept { Source().Stop(); }

std::unique_ptr<FWindowDriver> OpenWindowDriver(FWindowEvents& events, std::error_code& ec)
{
    if (!EntryThread)
    {
        Fail(ec, std::errc::operation_not_permitted);
        return {};
    }
    return std::make_unique<FIOSDriver>(Source(), events);
}
} // namespace Maho::HAL::Detail
