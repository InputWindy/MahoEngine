#include "../WindowInternal.h"
#include "TextInput.h"

#import <AppKit/AppKit.h>
#import <CoreGraphics/CoreGraphics.h>
#import <GameController/GameController.h>
#import <IOKit/hidsystem/IOLLEvent.h>
#import <QuartzCore/QuartzCore.h>
#import <QuartzCore/CAMetalLayer.h>

#include <cmath>
#include <iterator>
#include <utility>

using namespace Maho::HAL;
using namespace Maho::HAL::Detail;

namespace
{
// AppKit reports the hardware position independently of the current keyboard
// layout. Keep it separate from the text input context, including dead keys.
EKey PhysicalKey(unsigned short code) noexcept
{
    using enum EKey;
    static constexpr EKey Keys[] = {
        /* 00 */ A, S, D, F, H, G, Z, X, C, V, NonUSBackslash, B, Q, W, E, R,
        /* 10 */ Y, T, Digit1, Digit2, Digit3, Digit4, Digit6, Digit5, Equal, Digit9,
                 Digit7, Minus, Digit8, Digit0, RightBracket, O,
        /* 20 */ U, LeftBracket, I, P, Enter, L, J, Apostrophe, K, Semicolon, Backslash,
                 Comma, Slash, N, M, Period,
        /* 30 */ Tab, Space, Grave, Backspace, Unknown, Escape, RightMeta, LeftMeta,
                 LeftShift, CapsLock, LeftAlt, LeftControl, RightShift, RightAlt, RightControl, Unknown,
        /* 40 */ Unknown, KeypadPeriod, Unknown, KeypadMultiply, Unknown, KeypadPlus, Unknown,
                 NumLock, Unknown, Unknown, Unknown, KeypadDivide, KeypadEnter, Unknown, KeypadMinus, Unknown,
        /* 50 */ Unknown, Unknown, Keypad0, Keypad1, Keypad2, Keypad3, Keypad4, Keypad5,
                 Keypad6, Keypad7, Unknown, Keypad8, Keypad9, Unknown, Unknown, Unknown,
        /* 60 */ F5, F6, F7, F3, F8, F9, Unknown, F11, Unknown, Unknown, Unknown,
                 Unknown, Unknown, F10, Menu, F12,
        /* 70 */ Unknown, Unknown, Insert, Home, PageUp, Delete, F4, End, F2, PageDown,
                 F1, Left, Right, Down, Up, Unknown
    };
    static_assert(std::size(Keys) == 128);
    return code < std::size(Keys) ? Keys[code] : Unknown;
}

// flagsChanged: provides a snapshot. The aggregate Shift/Command/... flags
// cannot distinguish releasing one side while its counterpart is still down.
NSEventModifierFlags ModifierMask(EKey key) noexcept
{
    switch (key)
    {
    case EKey::LeftShift:    return NX_DEVICELSHIFTKEYMASK;
    case EKey::RightShift:   return NX_DEVICERSHIFTKEYMASK;
    case EKey::LeftAlt:      return NX_DEVICELALTKEYMASK;
    case EKey::RightAlt:     return NX_DEVICERALTKEYMASK;
    case EKey::LeftControl:  return NX_DEVICELCTLKEYMASK;
    case EKey::RightControl: return NX_DEVICERCTLKEYMASK;
    case EKey::LeftMeta:     return NX_DEVICELCMDKEYMASK;
    case EKey::RightMeta:    return NX_DEVICERCMDKEYMASK;
    case EKey::CapsLock:     return NSEventModifierFlagCapsLock;
    default:                 return NSEventModifierFlagFunction;
    }
}

FWindowMetrics Metrics(NSWindow* window, FWindowId identity)
{
    const NSRect bounds = window.contentView.bounds;
    const NSRect pixels = [window.contentView convertRectToBacking:bounds];
    const auto safe = window.contentView.safeAreaInsets;
    return {int(std::lround(bounds.size.width)), int(std::lround(bounds.size.height)),
            int(std::lround(pixels.size.width)), int(std::lround(pixels.size.height)),
            window.backingScaleFactor, bool(window.isKeyWindow && NSApp.isActive), identity,
            safe.left, safe.top, safe.right, safe.bottom};
}

bool Visible(NSWindow* window)
{
    return window.isVisible && !NSApp.isHidden;
}

NSString* TitleString(std::string_view title)
{
    return title.empty() ? @"" : [[NSString alloc] initWithBytes:title.data()
            length:title.size() encoding:NSUTF8StringEncoding];
}

// Tag wakeups so a post left over from a closed driver cannot wake its successor.
// Open and Close are serialized with all producers by the source's lifetime.
constexpr short WakeSubtype = 0x4D48;
constexpr NSInteger WakeCookie = 0x4D41484F;
NSUInteger SourceGeneration = 0;
std::uint64_t NextTouch = 0; // AppKit main thread only, shared by pens and trackpads
bool ClosedWindowsPending = false; // one source, AppKit main thread only

bool PostWake(NSApplication* app)
{
    NSEvent* event = [NSEvent otherEventWithType:NSEventTypeApplicationDefined
        location:NSZeroPoint modifierFlags:0 timestamp:0 windowNumber:0 context:nil
        subtype:WakeSubtype data1:WakeCookie data2:static_cast<NSInteger>(SourceGeneration)];
    if (!event)
        return false;
    [app postEvent:event atStart:NO];
    return true;
}
} // namespace

@class MahoHALContentView;

@interface MahoHALWindow : NSWindow
@property(nonatomic, strong) MahoHALContentView* closedView;
@property(nonatomic) BOOL coversScreen;
@property(nonatomic) NSWindowStyleMask savedStyle;
@property(nonatomic) NSRect savedFrame;
@end

@implementation MahoHALWindow
- (BOOL)canBecomeKeyWindow { return YES; }
- (BOOL)canBecomeMainWindow { return YES; }
@end

@class MahoHALNativeEditor;

// Keep native identities private and retain the last position for cancellation.
@interface MahoHALContact : NSObject
@property(nonatomic) std::uint64_t identifier;
@property(nonatomic) EPointerType tool;
@property(nonatomic) NSPoint point;
@end

@implementation MahoHALContact
@end

// The view is owned by its NSWindow. AppKit invokes its methods on the main
// thread. Detach clears the borrowed event sink before the window is closed.
@interface MahoHALContentView : NSView <NSWindowDelegate, NSTextInputClient>
{
    FWindowEvents* _events;
    FWindowId _identity;
    bool _focused;
    FCursorOptions _cursor;
    id _captureMonitor;
    GCMouseMoved _motion;
    std::uint64_t _motionGeneration;
    NSAttributedString* _marked;
    NSRange _selection;
    MahoHALNativeEditor* _editor;
    NSMutableDictionary<id, MahoHALContact*>* _touches;
    NSMutableDictionary<NSNumber*, MahoHALContact*>* _tablets;
}
@property(nonatomic, strong) CAMetalLayer* mahoMetalLayer;
- (void)syncPresentation:(const FWindowMetrics&)metrics;
- (void)refreshPresentation:(NSNotification*)notification;
- (void)attach:(FWindowEvents*)events identity:(FWindowId)identity;
- (void)detach;
- (void)releaseCursor;
- (void)cancelTouches;
- (BOOL)centerPointer;
- (std::errc)configureCursor:(FCursorOptions)options;
- (void)physicalKeyDown:(NSEvent*)event;
- (BOOL)setEditorState:(const FTextInputState*)state;
@end

// A transparent system text view supplies AppKit's selection, IME and
// editing commands. The client draws the field and owns its hit testing.
@interface MahoHALNativeEditor : NSTextView <NSTextViewDelegate>
{
    FWindowEvents* _sink;
    FWindowId _identity;
    FTextInputState _edit;
    bool _syncing;
}
- (void)load:(const FTextInputState&)state events:(FWindowEvents*)events identity:(FWindowId)identity;
- (void)finish:(BOOL)cancel;
- (std::uint64_t)session;
@end

@implementation MahoHALNativeEditor
- (NSView*)hitTest:(NSPoint)point { return nil; }
- (std::uint64_t)session { return _edit.Session; }
- (void)load:(const FTextInputState&)state events:(FWindowEvents*)events identity:(FWindowId)identity
{
    const bool changed = !SameDocument(state, _edit);
    _edit = state;
    _sink = events;
    _identity = identity;
    _syncing = true;
    self.delegate = self;
    if (changed)
    {
        [self.inputContext discardMarkedText];
        self.string = Document(state);
        if (state.MarkedStart >= 0)
        {
            const NSRange marked = Mark(state);
            [self setSelectedRange:marked];
            [super setMarkedText:[self.string substringWithRange:marked]
                  selectedRange:RelativeSelection(state) replacementRange:marked];
        }
        else
            [self setSelectedRange:Selection(state)];
    }
    [self.inputContext invalidateCharacterCoordinates];
    _syncing = false;
}
- (void)finish:(BOOL)cancel
{
    if (cancel && _sink && _edit.Session)
    {
        FWindowEvent item{EWindowEvent::TextCancelled, _identity};
        item.Edit.Session = _edit.Session;
        _sink->Push(std::move(item));
    }
    _sink = nullptr;
    _edit = {};
    self.delegate = nil;
    [self.inputContext discardMarkedText];
    self.string = @"";
}
- (void)publishEdit
{
    if (_syncing || !_sink)
        return;
    PublishDocument(_edit, self.string, self.selectedRange, self.markedRange,
        [self](FWindowEvent item) {
            item.Window = self->_identity;
            self->_sink->Push(std::move(item));
        });
}
- (void)textDidChange:(NSNotification*)note { [self publishEdit]; }
- (void)textViewDidChangeSelection:(NSNotification*)note { [self publishEdit]; }
- (void)textDidEndEditing:(NSNotification*)note
{
    if (!_syncing && _sink)
        [self finish:YES];
}
- (void)setMarkedText:(id)text selectedRange:(NSRange)selection replacementRange:(NSRange)range
{
    const bool previous = std::exchange(_syncing, true);
    [super setMarkedText:text selectedRange:selection replacementRange:range];
    _syncing = previous;
    [self publishEdit];
}
- (void)unmarkText
{
    [super unmarkText];
    [self publishEdit];
}
- (void)insertText:(id)text replacementRange:(NSRange)range
{
    const bool previous = std::exchange(_syncing, true);
    [super insertText:text replacementRange:range];
    _syncing = previous;
    [self publishEdit];
}
- (void)insertNewline:(id)sender
{
    if (_edit.Keyboard == EKeyboardType::Multiline)
        [super insertNewline:sender];
    else if (_sink)
    {
        FWindowEvent item{EWindowEvent::TextAction, _identity};
        item.Edit.Session = _edit.Session;
        _sink->Push(std::move(item));
    }
}
- (void)cancelOperation:(id)sender
{
    if (!_sink)
        return;
    MahoHALContentView* host = (MahoHALContentView*)self.superview;
    [self finish:YES];
    [host setEditorState:nullptr];
}
- (NSRect)firstRectForCharacterRange:(NSRange)range actualRange:(NSRangePointer)actual
{
    if (actual)
        *actual = range;
    const auto& r = _edit.Caret;
    const NSRect caret = NSMakeRect(r.X, r.Y, std::max(1, r.Width), std::max(1, r.Height));
    return [self.window convertRectToScreen:[self.superview convertRect:caret toView:nil]];
}
- (void)keyDown:(NSEvent*)event
{
    [(MahoHALContentView*)self.superview physicalKeyDown:event];
    [super keyDown:event];
}
- (void)keyUp:(NSEvent*)event { [self.superview keyUp:event]; }
- (void)flagsChanged:(NSEvent*)event { [self.superview flagsChanged:event]; }
@end

@implementation MahoHALContentView
- (BOOL)isFlipped { return YES; }
- (BOOL)acceptsFirstResponder { return YES; }
- (BOOL)acceptsFirstMouse:(NSEvent*)event { return YES; }

- (void)attach:(FWindowEvents*)events identity:(FWindowId)identity
{
    _events = events;
    _identity = identity;
    _cursor = FCursorOptions{};
    _focused = self.window.isKeyWindow && NSApp.isActive;
    _touches = [NSMutableDictionary new];
    _tablets = [NSMutableDictionary new];
    self.allowedTouchTypes = NSTouchTypeMaskIndirect;
    self.wantsRestingTouches = YES;
    [self registerForDraggedTypes:@[NSPasteboardTypeFileURL]];
    NSNotificationCenter* center = NSNotificationCenter.defaultCenter;
    [center addObserver:self selector:@selector(refreshFocus:)
        name:NSApplicationDidBecomeActiveNotification object:NSApp];
    [center addObserver:self selector:@selector(refreshFocus:)
        name:NSApplicationDidResignActiveNotification object:NSApp];
    [center addObserver:self selector:@selector(refreshPresentation:)
        name:NSApplicationDidHideNotification object:NSApp];
    [center addObserver:self selector:@selector(refreshPresentation:)
        name:NSApplicationDidUnhideNotification object:NSApp];
}

- (void)detachInput
{
    [NSNotificationCenter.defaultCenter removeObserver:self];
    [self unregisterDraggedTypes];
    [self cancelTouches];
    [self releaseCursor];
    [self setEditorState:nullptr];
    _events = nullptr;
    [self.inputContext discardMarkedText];
}

- (void)detach
{
    if (_events)
        [self detachInput];
    [_mahoMetalLayer removeFromSuperlayer];
    _mahoMetalLayer = nil;
}

// The backing layer and all input responders remain AppKit's. Only the
// presentation sublayer is lent to the graphics backend.
- (void)syncPresentation:(const FWindowMetrics&)metrics
{
    if (!_events || !_mahoMetalLayer || !self.window)
        return;
    [CATransaction begin];
    [CATransaction setDisableActions:YES];
    if (_mahoMetalLayer.superlayer != self.layer)
        [self.layer insertSublayer:_mahoMetalLayer atIndex:0];
    _mahoMetalLayer.frame = self.bounds;
    _mahoMetalLayer.contentsScale = metrics.Scale;
    if (metrics.PixelWidth > 0 && metrics.PixelHeight > 0)
        _mahoMetalLayer.drawableSize = CGSizeMake(metrics.PixelWidth, metrics.PixelHeight);
    [CATransaction commit];
    _events->Surfaces.Update(_identity, metrics, Visible(self.window), self.window.isMiniaturized, false);
}
- (void)refreshPresentation:(NSNotification*)notification
{
    if (_mahoMetalLayer && self.window)
        [self syncPresentation:Metrics(self.window, _identity)];
}
- (void)windowDidMiniaturize:(NSNotification*)note { [self refreshPresentation:note]; }
- (void)windowDidDeminiaturize:(NSNotification*)note { [self refreshPresentation:note]; }
- (void)windowDidChangeOcclusionState:(NSNotification*)note { [self refreshPresentation:note]; }

- (BOOL)setEditorState:(const FTextInputState*)state
{
    // The old input context can still have callbacks in flight. Retire its
    // sink before handing first responder to a different field.
    if (_editor && (!state || [_editor session] != state->Session))
    {
        [_editor finish:NO];
        [self.window makeFirstResponder:self];
        [_editor removeFromSuperview];
        _editor = nil;
    }
    if (!state)
        return YES;
    if (!_editor)
    {
        [self.inputContext discardMarkedText];
        [self unmarkText];
        _editor = [[MahoHALNativeEditor alloc] initWithFrame:self.bounds];
        if (!_editor)
            return NO;
        _editor.alphaValue = 0;
        _editor.drawsBackground = NO;
        _editor.richText = NO;
        _editor.allowsUndo = NO;
        _editor.automaticTextCompletionEnabled = NO;
        _editor.automaticSpellingCorrectionEnabled = NO;
        _editor.continuousSpellCheckingEnabled = NO;
        [self addSubview:_editor];
    }
    [_editor load:*state events:_events identity:_identity];
    if ([self.window makeFirstResponder:_editor])
        return YES;
    [self setEditorState:nullptr];
    return NO;
}

- (BOOL)windowShouldClose:(NSWindow*)sender
{
    if (_events)
        _events->Push({EWindowEvent::CloseRequested, _identity});
    return NO;
}

// A direct -close bypasses windowShouldClose:. HAL's own CloseWindow
// clears the delegate first, so only an external close reaches here.
- (void)windowWillClose:(NSNotification*)note
{
    MahoHALWindow* window = note.object;
    if (!_events || window.delegate != self)
        return;
    // Keep the existing view and layer alive if AppKit drops its hierarchy.
    // Do not wait for a renderer or allocate a retirement list here.
    window.closedView = self;
    ClosedWindowsPending = true;
    FWindowEvents* events = std::exchange(_events, nullptr);
    events->Push({EWindowEvent::Destroyed, _identity}); // seals the lease before publishing
    window.delegate = nil;
    [self detachInput];
}

- (void)windowDidResize:(NSNotification*)notification
{
    if (_cursor.Confine && ![self centerPointer])
        [self releaseCursor];
    if (_events)
    {
        const auto metrics = Metrics(self.window, _identity);
        [self syncPresentation:metrics];
        _events->Push({EWindowEvent::Resized, _identity, metrics});
    }
}
- (void)windowDidMove:(NSNotification*)notification
{
    if (_cursor.Confine && ![self centerPointer])
        [self releaseCursor];
}
- (void)windowDidChangeBackingProperties:(NSNotification*)note { [self windowDidResize:note]; }

- (void)refreshFocus:(NSNotification*)notification
{
    const FWindowMetrics metrics = Metrics(self.window, _identity);
    [self syncPresentation:metrics];
    if (!_events || metrics.Focused == _focused)
        return;
    _focused = metrics.Focused;
    MahoHALWindow* window = (MahoHALWindow*)self.window;
    if (window.coversScreen)
        window.level = _focused ? NSMainMenuWindowLevel + 1 : NSNormalWindowLevel;
    if (!_focused)
    {
        [self cancelTouches];
        [self releaseCursor];
        [_editor finish:YES];
        [self setEditorState:nullptr];
        [self.inputContext discardMarkedText];
        [self unmarkText];
    }
    _events->Push({_focused ? EWindowEvent::FocusGained : EWindowEvent::FocusLost,
                   _identity, metrics});
}
- (void)windowDidBecomeKey:(NSNotification*)note { [self refreshFocus:note]; }
- (void)windowDidResignKey:(NSNotification*)note { [self refreshFocus:note]; }

- (void)physicalKeyDown:(NSEvent*)event
{
    if (!_events)
        return;
    _events->Push({EWindowEvent::KeyDown, _identity, {}, PhysicalKey(event.keyCode),
                   event.keyCode, bool(event.isARepeat)});
}
- (void)keyDown:(NSEvent*)event
{
    [self physicalKeyDown:event];
    if (_events && ![_editor session])
        [self interpretKeyEvents:@[event]];
}
- (void)keyUp:(NSEvent*)event
{
    if (_events)
        _events->Push({EWindowEvent::KeyUp, _identity, {}, PhysicalKey(event.keyCode), event.keyCode});
}
- (void)flagsChanged:(NSEvent*)event
{
    if (!_events)
        return;
    const EKey key = PhysicalKey(event.keyCode);
    const bool down = (event.modifierFlags & ModifierMask(key)) != 0;
    _events->Push({down ? EWindowEvent::KeyDown : EWindowEvent::KeyUp,
                   _identity, {}, key, event.keyCode});
}

// NSTextInputClient commits are separate from composition and editing commands.
- (void)insertText:(id)value replacementRange:(NSRange)range
{
    [self unmarkText];
    if (!_events || [_editor session])
        return;
    NSString* text = [value isKindOfClass:NSAttributedString.class] ? [value string] : value;
    for (NSUInteger index = 0; index < text.length; ++index)
    {
        const unichar first = [text characterAtIndex:index];
        char32_t scalar = first;
        if (CFStringIsSurrogateHighCharacter(first))
        {
            const unichar next = index + 1 < text.length ? [text characterAtIndex:index + 1] : 0;
            if (CFStringIsSurrogateLowCharacter(next))
            {
                scalar = CFStringGetLongCharacterForSurrogatePair(first, next);
                ++index;
            }
            else
                scalar = 0xfffd;
        }
        else if (CFStringIsSurrogateLowCharacter(first))
            scalar = 0xfffd;
        FWindowEvent item{EWindowEvent::Text, _identity};
        item.Codepoint = scalar;
        _events->Push(std::move(item));
    }
}
- (void)insertText:(id)value { [self insertText:value replacementRange:NSMakeRange(NSNotFound, 0)]; }
- (void)doCommandBySelector:(SEL)selector {}
- (BOOL)hasMarkedText { return _marked.length != 0; }
- (NSRange)markedRange { return NSMakeRange(_marked.length ? 0 : NSNotFound, _marked.length); }
- (NSRange)selectedRange { return _selection; }
- (void)unmarkText { _marked = nil; _selection = NSMakeRange(0, 0); }
- (void)setMarkedText:(id)value selectedRange:(NSRange)selection replacementRange:(NSRange)range
{
    _marked = [value isKindOfClass:NSAttributedString.class] ? [value copy]
        : [[NSAttributedString alloc] initWithString:value];
    _selection = selection;
}
- (NSArray<NSAttributedStringKey>*)validAttributesForMarkedText { return @[]; }
- (NSAttributedString*)attributedSubstringForProposedRange:(NSRange)range actualRange:(NSRangePointer)actual
{
    NSRange part = NSIntersectionRange(range, NSMakeRange(0, _marked.length));
    if (actual)
        *actual = part;
    return part.length ? [_marked attributedSubstringFromRange:part] : nil;
}
- (NSUInteger)characterIndexForPoint:(NSPoint)point { return NSNotFound; }
- (NSRect)firstRectForCharacterRange:(NSRange)range actualRange:(NSRangePointer)actual
{
    if (actual)
        *actual = range;
    return [self.window convertRectToScreen:[self convertRect:NSMakeRect(0, 0, 1, 1) toView:nil]];
}

- (NSDragOperation)draggingEntered:(id<NSDraggingInfo>)sender
{
    return [sender draggingSourceOperationMask] & NSDragOperationCopy;
}
- (BOOL)performDragOperation:(id<NSDraggingInfo>)sender
{
    if (!_events)
        return NO;
    try
    {
        FWindowEvent item{EWindowEvent::FilesDropped, _identity};
        NSArray* urls = [[sender draggingPasteboard] readObjectsForClasses:@[NSURL.class]
            options:@{NSPasteboardURLReadingFileURLsOnlyKey: @YES}];
        for (NSURL* url in urls)
        {
            const char* path = url.fileSystemRepresentation;
            if (url.isFileURL && path)
                item.Paths.emplace_back(path);
        }
        if (item.Paths.empty())
            return NO;
        _events->Push(std::move(item));
        return YES;
    }
    catch (...)
    {
        _events->Resync();
        return NO;
    }
}

- (void)cancelContact:(MahoHALContact*)contact
{
    if (!_events || !contact.identifier)
        return;
    FWindowEvent item{EWindowEvent::TouchCancel, _identity};
    item.TouchId = contact.identifier;
    item.Pointer = contact.tool;
    item.X = contact.point.x;
    item.Y = contact.point.y;
    contact.identifier = 0;
    _events->Push(std::move(item));
}
- (void)cancelTouches
{
    for (MahoHALContact* touch in _touches.objectEnumerator)
        [self cancelContact:touch];
    for (MahoHALContact* pen in _tablets.objectEnumerator)
        [self cancelContact:pen];
    [_touches removeAllObjects];
    [_tablets removeAllObjects];
}

- (void)trackpad:(NSEvent*)event phase:(NSTouchPhase)phase kind:(EWindowEvent)kind
{
    if (!_events || !_focused)
        return;
    const NSSize size = self.bounds.size;
    for (NSTouch* touch in [event touchesMatchingPhase:phase inView:self])
    {
        if (touch.type != NSTouchTypeIndirect)
            continue;
        MahoHALContact* contact = _touches[touch.identity];
        if (kind == EWindowEvent::TouchDown)
        {
            [self cancelContact:contact];
            contact = [MahoHALContact new];
            contact.identifier = ++NextTouch;
            contact.tool = EPointerType::Touchpad;
            _touches[touch.identity] = contact;
        }
        if (!contact)
            continue; // late move or release from a cancelled sequence

        // Indirect touches describe the pad, with the origin at bottom left.
        const NSPoint p = touch.normalizedPosition;
        contact.point = NSMakePoint(p.x * size.width, (1.0 - p.y) * size.height);
        FWindowEvent item{kind, _identity};
        item.TouchId = contact.identifier;
        item.Pointer = contact.tool;
        item.X = contact.point.x;
        item.Y = contact.point.y;
        _events->Push(std::move(item));
        if (kind == EWindowEvent::TouchUp || kind == EWindowEvent::TouchCancel)
            [_touches removeObjectForKey:touch.identity];
    }
}
- (void)touchesBeganWithEvent:(NSEvent*)event
{ [self trackpad:event phase:NSTouchPhaseBegan kind:EWindowEvent::TouchDown]; }
- (void)touchesMovedWithEvent:(NSEvent*)event
{ [self trackpad:event phase:NSTouchPhaseMoved kind:EWindowEvent::TouchMove]; }
- (void)touchesEndedWithEvent:(NSEvent*)event
{ [self trackpad:event phase:NSTouchPhaseEnded kind:EWindowEvent::TouchUp]; }
- (void)touchesCancelledWithEvent:(NSEvent*)event
{ [self trackpad:event phase:NSTouchPhaseCancelled kind:EWindowEvent::TouchCancel]; }

- (void)tabletProximity:(NSEvent*)event
{
    if (!_events || !_focused)
        return;
    NSNumber* key = @(event.deviceID);
    [self cancelContact:_tablets[key]];
    [_tablets removeObjectForKey:key];
    if (event.isEnteringProximity)
    {
        // AppKit exposes the tool type only on proximity events.
        MahoHALContact* contact = [MahoHALContact new];
        contact.tool = event.pointingDeviceType == NSPointingDeviceTypeEraser ? EPointerType::Eraser :
                       event.pointingDeviceType == NSPointingDeviceTypeCursor ? EPointerType::Mouse :
                       EPointerType::Pen;
        _tablets[key] = contact;
    }
}

// AppKit sends tablet samples either directly or as a subtype on mouse
// events. Only the tip becomes a contact. Side buttons remain mouse buttons.
- (BOOL)pen:(NSEvent*)event position:(NSPoint)position
{
    if (!_events || !_focused)
        return NO;
    NSNumber* key = @(event.deviceID);
    MahoHALContact* contact = _tablets[key];
    if (contact.tool == EPointerType::Mouse)
        return NO;
    const double pressure = std::clamp(double(event.pressure), 0.0, 1.0);
    const bool down = event.type == NSEventTypeTabletPoint
        ? (event.buttonMask & NSEventButtonMaskPenTip) != 0 || pressure > 0
        : event.type != NSEventTypeLeftMouseUp;
    if (!contact.identifier && (!down || event.type == NSEventTypeLeftMouseDragged))
        return YES;
    if (!contact)
    {
        // The window can gain focus while the tip is already in proximity.
        contact = [MahoHALContact new];
        contact.tool = EPointerType::Pen;
        _tablets[key] = contact;
    }
    FWindowEvent item{down ? EWindowEvent::TouchMove : EWindowEvent::TouchUp, _identity};
    if (!contact.identifier)
    {
        contact.identifier = ++NextTouch;
        item.Type = EWindowEvent::TouchDown;
    }
    contact.point = position;
    item.TouchId = contact.identifier;
    item.Pointer = contact.tool;
    item.X = position.x;
    item.Y = position.y;
    item.Pressure = pressure;
    const NSPoint tilt = event.tilt;
    if (tilt.x != 0 || tilt.y != 0)
    {
        item.HasTilt = true;
        item.TiltX = std::clamp(tilt.x, -1.0, 1.0) * 90;
        item.TiltY = std::clamp(tilt.y, -1.0, 1.0) * 90;
    }
    _events->Push(std::move(item));
    if (!down)
        contact.identifier = 0;
    return YES;
}
- (void)tabletPoint:(NSEvent*)event
{
    // Standalone tablet events lack a defined locationInWindow. Use the
    // system cursor to obtain a client position without assuming tablet size.
    [self pen:event position:[self convertPoint:self.window.mouseLocationOutsideOfEventStream fromView:nil]];
}

- (void)pointer:(NSEvent*)event
{
    if (!_events)
        return;
    NSPoint position = event.locationInWindow;
    if (event.window != self.window)
    {
        if (event.window)
            position = [event.window convertPointToScreen:position];
        position = [self.window convertPointFromScreen:position];
    }
    position = [self convertPoint:position fromView:nil];
    if (event.type != NSEventTypeScrollWheel)
    {
        if (event.subtype == NSEventSubtypeTabletProximity)
            [self tabletProximity:event];
        else if (event.subtype == NSEventSubtypeTabletPoint &&
                 (event.type == NSEventTypeLeftMouseDown || event.type == NSEventTypeLeftMouseDragged ||
                  event.type == NSEventTypeLeftMouseUp) && [self pen:event position:position])
            return;
    }
    FWindowEvent item{EWindowEvent::MouseMove, _identity};
    item.X = position.x;
    item.Y = position.y;
    switch (event.type)
    {
    case NSEventTypeLeftMouseDown:
    case NSEventTypeRightMouseDown:
    case NSEventTypeOtherMouseDown: item.Type = EWindowEvent::MouseDown; break;
    case NSEventTypeLeftMouseUp:
    case NSEventTypeRightMouseUp:
    case NSEventTypeOtherMouseUp: item.Type = EWindowEvent::MouseUp; break;
    case NSEventTypeScrollWheel:
        item.Type = EWindowEvent::Wheel;
        item.DeltaX = -event.scrollingDeltaX;
        item.DeltaY = event.scrollingDeltaY;
        break;
    default: break;
    }
    if (item.Type == EWindowEvent::MouseDown || item.Type == EWindowEvent::MouseUp)
    {
        const NSInteger button = event.buttonNumber;
        if (button >= 0 && button <= 4)
            item.Button = static_cast<EMouseButton>(button);
    }
    _events->Push(std::move(item));
}
- (void)mouseMoved:(NSEvent*)event { [self pointer:event]; }
- (void)mouseDragged:(NSEvent*)event { [self pointer:event]; }
- (void)rightMouseDragged:(NSEvent*)event { [self pointer:event]; }
- (void)otherMouseDragged:(NSEvent*)event { [self pointer:event]; }
- (void)mouseDown:(NSEvent*)event { [self pointer:event]; }
- (void)mouseUp:(NSEvent*)event { [self pointer:event]; }
- (void)rightMouseDown:(NSEvent*)event { [self pointer:event]; }
- (void)rightMouseUp:(NSEvent*)event { [self pointer:event]; }
- (void)otherMouseDown:(NSEvent*)event { [self pointer:event]; }
- (void)otherMouseUp:(NSEvent*)event { [self pointer:event]; }
- (void)scrollWheel:(NSEvent*)event { [self pointer:event]; }

// GCMouse delivers device counts. Never label accelerated AppKit pointer
// movement as raw input or take over an existing handler from another owner.
- (BOOL)connectMouse:(GCMouse*)mouse
{
    GCMouseInput* input = mouse.mouseInput;
    if (!input || mouse.handlerQueue != dispatch_get_main_queue() ||
        (input.mouseMovedHandler && input.mouseMovedHandler != _motion))
        return NO;
    input.mouseMovedHandler = _motion;
    return YES;
}
- (void)mouseConnected:(NSNotification*)note
{
    if (_motion && ![self connectMouse:note.object])
        [self releaseCursor];
}
- (void)mouseDisconnected:(NSNotification*)note
{
    GCMouse* mouse = note.object;
    if (mouse.mouseInput.mouseMovedHandler == _motion)
        mouse.mouseInput.mouseMovedHandler = nil;
}
- (void)stopMotion
{
    if (!_motion)
        return;
    ++_motionGeneration; // queued deliveries from this subscription are obsolete
    NSNotificationCenter* center = NSNotificationCenter.defaultCenter;
    [center removeObserver:self name:GCMouseDidConnectNotification object:nil];
    [center removeObserver:self name:GCMouseDidDisconnectNotification object:nil];
    for (GCMouse* mouse in [GCMouse mice])
        if (mouse.mouseInput.mouseMovedHandler == _motion)
            mouse.mouseInput.mouseMovedHandler = nil;
    _motion = nil;
}
- (BOOL)startMotion
{
    __weak MahoHALContentView* target = self;
    const auto generation = ++_motionGeneration;
    _motion = ^(GCMouseInput* input, float dx, float dy) {
        if (![NSThread isMainThread])
            return;
        MahoHALContentView* view = target;
        if (!view || view->_motionGeneration != generation || !view->_events || !view->_focused ||
            input.mouseMovedHandler != view->_motion)
            return;
        FWindowEvent item{EWindowEvent::RawMotion, view->_identity};
        item.DeltaX = dx;
        item.DeltaY = -dy;
        const bool wake = !view->_events->Pending();
        view->_events->Push(std::move(item));
        if (wake)
            PostWake(NSApp);
    };
    NSNotificationCenter* center = NSNotificationCenter.defaultCenter;
    [center addObserver:self selector:@selector(mouseConnected:)
        name:GCMouseDidConnectNotification object:nil];
    [center addObserver:self selector:@selector(mouseDisconnected:)
        name:GCMouseDidDisconnectNotification object:nil];
    for (GCMouse* mouse in [GCMouse mice])
    {
        if (![self connectMouse:mouse])
        {
            [self stopMotion];
            return NO;
        }
    }
    return YES;
}

- (void)releaseCursor
{
    const bool wasCaptured = _cursor.Capture || _cursor.Confine || _cursor.RawMotion;
    if (_cursor.Confine)
        CGAssociateMouseAndMouseCursorPosition(true);
    if (_captureMonitor)
        [NSEvent removeMonitor:_captureMonitor];
    _captureMonitor = nil;
    [self stopMotion];
    if (!_cursor.Visible)
        [NSCursor unhide];
    _cursor = {};
    if (_events && wasCaptured)
        _events->Push({EWindowEvent::CaptureLost, _identity});
}

- (BOOL)centerPointer
{
    const NSPoint center = NSMakePoint(NSMidX(self.bounds), NSMidY(self.bounds));
    const NSPoint screen = [self.window convertPointToScreen:[self convertPoint:center toView:nil]];
    const CGFloat top = NSMaxY(NSScreen.screens.firstObject.frame);
    return CGWarpMouseCursorPosition(CGPointMake(screen.x, top - screen.y)) == kCGErrorSuccess;
}

- (std::errc)configureCursor:(FCursorOptions)options
{
    // AppKit supports an app-local capture and a fixed, decoupled pointer.
    // It has no public operation for a visible pointer confined to a rectangle.
    if (options.Confine && options.Visible)
        return std::errc::not_supported;
    if ((!options.Visible || options.Confine || options.Capture || options.RawMotion) &&
        (!_focused || !self.window.isKeyWindow || !NSApp.isActive))
        return std::errc::resource_unavailable_try_again;

    id nextMonitor = _captureMonitor;
    if (options.Capture && !_cursor.Capture)
    {
        const NSEventMask mask = NSEventMaskMouseMoved | NSEventMaskScrollWheel |
            NSEventMaskLeftMouseDragged | NSEventMaskRightMouseDragged | NSEventMaskOtherMouseDragged |
            NSEventMaskLeftMouseDown | NSEventMaskRightMouseDown | NSEventMaskOtherMouseDown |
            NSEventMaskLeftMouseUp | NSEventMaskRightMouseUp | NSEventMaskOtherMouseUp;
        __weak MahoHALContentView* target = self;
        nextMonitor = [NSEvent addLocalMonitorForEventsMatchingMask:mask
            handler:^NSEvent*(NSEvent* event) {
                MahoHALContentView* view = target;
                if (!view || !view->_events || !view->_cursor.Capture)
                    return event;
                [view pointer:event];
                return nil;
            }];
        if (!nextMonitor)
            return std::errc::io_error;
    }
    const bool start = options.RawMotion && !_cursor.RawMotion;
    if (start && ![self startMotion])
    {
        if (nextMonitor && !_captureMonitor)
            [NSEvent removeMonitor:nextMonitor];
        return std::errc::device_or_resource_busy;
    }
    if (options.Confine != _cursor.Confine)
    {
        const CGError result = CGAssociateMouseAndMouseCursorPosition(!options.Confine);
        if (result != kCGErrorSuccess || (options.Confine && ![self centerPointer]))
        {
            if (result == kCGErrorSuccess)
                CGAssociateMouseAndMouseCursorPosition(true);
            if (start)
                [self stopMotion];
            if (nextMonitor && !_captureMonitor)
                [NSEvent removeMonitor:nextMonitor];
            return std::errc::io_error;
        }
    }
    if (!options.Capture && nextMonitor)
    {
        [NSEvent removeMonitor:nextMonitor];
        nextMonitor = nil;
    }
    _captureMonitor = nextMonitor;
    if (!options.RawMotion)
        [self stopMotion];
    if (options.Visible != _cursor.Visible)
    {
        if (options.Visible)
            [NSCursor unhide];
        else
            [NSCursor hide];
    }
    _cursor = options;
    return {};
}
@end

@interface MahoHALApplicationDelegate : NSObject <NSApplicationDelegate>
@property(nonatomic, assign) FWindowEvents* events;
@end

@implementation MahoHALApplicationDelegate
- (void)applicationDidChangeScreenParameters:(NSNotification*)note
{
    if (self.events)
        self.events->Push({EWindowEvent::DisplaysChanged});
}
- (NSApplicationTerminateReply)applicationShouldTerminate:(NSApplication*)sender
{
    if (self.events)
    {
        self.events->Push({EWindowEvent::Quit});
        PostWake(sender);
    }
    return NSTerminateCancel; // The host decides when to complete shutdown.
}
@end

namespace Maho::HAL::Detail
{
namespace
{
void CloseWindow(NSWindow* window)
{
    MahoHALWindow* host = (MahoHALWindow*)window;
    if (host.closedView)
    {
        [host.closedView detach];
        host.closedView = nil;
        return;
    }
    window.delegate = nil;
    [(MahoHALContentView*)window.contentView detach];
    [window close];
}

class FAppKitDriver final : public FWindowDriver
{
public:
    FAppKitDriver(NSApplication* app, FWindowEvents& events)
        : App(app), Events(events), Windows([NSMutableDictionary new]),
          Delegate([MahoHALApplicationDelegate new])
    {
        Delegate.events = &events;
        App.delegate = Delegate;
    }

    ~FAppKitDriver() override
    {
        @autoreleasepool {
            Delegate.events = nullptr;
            if (App.delegate == Delegate)
                App.delegate = nil;
            for (NSWindow* window in Windows.objectEnumerator)
                CloseWindow(window);
            [Windows removeAllObjects];
            ClosedWindowsPending = false;
        }
    }

    bool Create(FWindowId identity, const FWindowDesc& desc, std::error_code& ec) override
    {
        @autoreleasepool {
            NSWindowStyleMask style = NSWindowStyleMaskTitled | NSWindowStyleMaskClosable |
                                      NSWindowStyleMaskMiniaturizable;
            if (desc.Resizable)
                style |= NSWindowStyleMaskResizable;
            const NSRect frame = NSMakeRect(0, 0, desc.Width, desc.Height);
            NSString* title = TitleString(desc.Title);
            if (!title)
                return Fail(ec, std::errc::invalid_argument);
            NSWindow* window = [[MahoHALWindow alloc] initWithContentRect:frame styleMask:style
                backing:NSBackingStoreBuffered defer:NO];
            if (!window)
                return Fail(ec, std::errc::io_error);
            window.releasedWhenClosed = NO;
            MahoHALContentView* view = [[MahoHALContentView alloc] initWithFrame:frame];
            if (!view)
            {
                [window close];
                return Fail(ec, std::errc::not_enough_memory);
            }
            window.contentView = view;
            window.collectionBehavior = NSWindowCollectionBehaviorFullScreenNone;
            window.title = title;
            window.acceptsMouseMovedEvents = YES;
            [window center];
            [window makeFirstResponder:view];
            Windows[@(identity)] = window;
            [view attach:&Events identity:identity];
            window.delegate = view;
            Events.Push({EWindowEvent::Created, identity, Metrics(window, identity)});
            if (desc.Visible)
            {
                [window makeKeyAndOrderFront:nil];
#if __MAC_OS_X_VERSION_MAX_ALLOWED >= 140000
                if (@available(macOS 14.0, *))
                    [App activate];
                else
#endif
                    [App activateIgnoringOtherApps:NO];
            }
            return true;
        }
    }

    bool Destroy(FWindowId identity, std::error_code& ec) override
    {
        @autoreleasepool {
            NSWindow* window = Find(identity, ec);
            if (!window)
                return false;
            [Windows removeObjectForKey:@(identity)];
            CloseWindow(window);
            Events.Push({EWindowEvent::Destroyed, identity});
            return true;
        }
    }

    bool SetTitle(FWindowId identity, std::string_view text, std::error_code& ec) override
    {
        @autoreleasepool {
            NSWindow* window = Find(identity, ec);
            if (!window)
                return false;
            NSString* title = TitleString(text);
            if (!title)
                return Fail(ec, std::errc::invalid_argument);
            window.title = title;
            return true;
        }
    }

    bool SetSize(FWindowId identity, int width, int height, std::error_code& ec) override
    {
        @autoreleasepool {
            NSWindow* window = Find(identity, ec);
            if (!window)
                return false;
            if (((MahoHALWindow*)window).coversScreen)
                return Fail(ec, std::errc::device_or_resource_busy);
            [window setContentSize:NSMakeSize(width, height)];
            [(MahoHALContentView*)window.contentView refreshPresentation:nil];
            return true;
        }
    }

    bool GetDisplays(std::vector<FDisplayInfo>& out, std::error_code& ec) override
    {
        @autoreleasepool {
            NSArray<NSScreen*>* screens = NSScreen.screens;
            if (!screens.count)
                return Fail(ec, std::errc::no_such_device);
            const CGFloat top = NSMaxY(screens.firstObject.frame);
            const auto convert = [top](NSRect frame) {
                return FWindowRect{int(std::lround(NSMinX(frame))), int(std::lround(top - NSMaxY(frame))),
                                   int(std::lround(NSWidth(frame))), int(std::lround(NSHeight(frame)))};
            };
            for (NSScreen* screen in screens)
            {
                NSString* name = screen.localizedName;
                FDisplayInfo info;
                if (const char* utf8 = name.UTF8String)
                    info.Name = utf8;
                info.Bounds = convert(screen.frame);
                info.WorkArea = convert(screen.visibleFrame);
                info.Scale = screen.backingScaleFactor;
                info.Primary = screen == screens.firstObject;
                out.push_back(std::move(info));
            }
            return true;
        }
    }

    bool SetPosition(FWindowId identity, int x, int y, std::error_code& ec) override
    {
        @autoreleasepool {
            MahoHALWindow* window = (MahoHALWindow*)Find(identity, ec);
            if (!window)
                return false;
            if (window.coversScreen)
                return Fail(ec, std::errc::device_or_resource_busy);
            const CGFloat top = NSMaxY(NSScreen.screens.firstObject.frame);
            [window setFrameTopLeftPoint:NSMakePoint(x, top - y)];
            return true;
        }
    }

    bool SetVisible(FWindowId identity, bool visible, std::error_code& ec) override
    {
        @autoreleasepool {
            NSWindow* window = Find(identity, ec);
            if (!window)
                return false;
            if (visible)
                [window makeKeyAndOrderFront:nil];
            else
                [window orderOut:nil];
            [(MahoHALContentView*)window.contentView refreshPresentation:nil];
            return true;
        }
    }

    bool SetFullscreen(FWindowId identity, bool fullscreen, std::error_code& ec) override
    {
        @autoreleasepool {
            MahoHALWindow* window = (MahoHALWindow*)Find(identity, ec);
            if (!window)
                return false;
            if (fullscreen == bool(window.coversScreen))
                return true;
            NSResponder* responder = window.firstResponder;
            if (fullscreen)
            {
                NSScreen* screen = window.screen;
                if (!screen)
                    screen = NSScreen.screens.firstObject;
                if (!screen)
                    return Fail(ec, std::errc::no_such_device);
                window.savedFrame = window.frame;
                window.savedStyle = window.styleMask;
                window.coversScreen = YES;
                window.styleMask = NSWindowStyleMaskBorderless;
                if (window.isKeyWindow && NSApp.isActive)
                    window.level = NSMainMenuWindowLevel + 1;
                [window setFrame:screen.frame display:window.isVisible];
            }
            else
            {
                window.coversScreen = NO;
                window.level = NSNormalWindowLevel;
                window.styleMask = window.savedStyle;
                [window setFrame:window.savedFrame display:window.isVisible];
            }
            [window makeFirstResponder:responder];
            [(MahoHALContentView*)window.contentView refreshPresentation:nil];
            return true;
        }
    }

    bool SetTextInput(FWindowId identity, const FTextInputState* state, std::error_code& ec) override
    {
        @autoreleasepool {
            NSWindow* window = Find(identity, ec);
            if (!window)
                return false;
            return [(MahoHALContentView*)window.contentView setEditorState:state] ||
                   Fail(ec, std::errc::resource_unavailable_try_again);
        }
    }

    bool SetCursorOptions(FWindowId identity, FCursorOptions options, std::error_code& ec) override
    {
        @autoreleasepool {
            NSWindow* window = Find(identity, ec);
            if (!window)
                return false;
            auto result = [(MahoHALContentView*)window.contentView configureCursor:options];
            return result == std::errc{} || Fail(ec, result);
        }
    }

    bool GetMetrics(FWindowId identity, FWindowMetrics& out, std::error_code& ec) override
    {
        @autoreleasepool {
            NSWindow* window = Find(identity, ec);
            if (!window)
                return false;
            out = Metrics(window, identity);
            return true;
        }
    }

    bool AcquireSurface(FWindowId identity, FWindowSurface& out, std::error_code& ec) override
    {
        @autoreleasepool {
            if (![NSThread isMainThread])
                return Fail(ec, std::errc::operation_not_permitted);
            NSWindow* window = Find(identity, ec);
            if (!window)
                return false;
            MahoHALContentView* view = (MahoHALContentView*)window.contentView;
            if (!view || view.window != window)
                return Fail(ec, std::errc::no_such_device);
            view.wantsLayer = YES;
            CAMetalLayer* layer = view.mahoMetalLayer;
            if (!layer)
                layer = [CAMetalLayer layer];
            if (!view.layer || !layer)
                return Fail(ec, std::errc::resource_unavailable_try_again);
            const auto metrics = Metrics(window, identity);
            const FNativeWindow native{EWindowPlatform::MacOS, nullptr, nullptr, nullptr,
                                       identity, (__bridge void*)layer};
            FWindowSurface lease;
            if (!Events.Surfaces.Acquire(identity, native, metrics, Visible(window),
                                         window.isMiniaturized, false, lease, ec))
                return false;
            view.mahoMetalLayer = layer;
            [view syncPresentation:metrics];
            out = std::move(lease);
            return true;
        }
    }

    bool WithWindow(FWindowId identity, const FWindowVisitor& visitor, std::error_code& ec) override
    {
        @autoreleasepool {
            NSWindow* window = Find(identity, ec);
            if (!window)
                return false;
            visitor({EWindowPlatform::MacOS, (__bridge void*)window, nullptr,
                     (__bridge void*)window.contentView, identity});
            return true;
        }
    }

    bool Pump(std::chrono::milliseconds timeout, std::error_code&) override
    {
        @autoreleasepool {
            NSDate* until = timeout.count() == 0 ? NSDate.distantPast
                : [NSDate dateWithTimeIntervalSinceNow:std::chrono::duration<double>(timeout).count()];
            // Only the first fetch can wait. Bound a batch under continuous input.
            for (unsigned count = 0; count < 256; ++count)
            {
                NSEvent* event = [App nextEventMatchingMask:NSEventMaskAny untilDate:until
                    inMode:NSDefaultRunLoopMode dequeue:YES];
                if (!event)
                    break;
                if (event.type == NSEventTypeApplicationDefined &&
                    event.subtype == WakeSubtype && event.data1 == WakeCookie)
                {
                    if (static_cast<NSUInteger>(event.data2) == SourceGeneration)
                        break;
                    continue;
                }
                // NSApplication can consume Command-modified key releases as
                // key equivalents. Forward those directly to our key window.
                if (event.type == NSEventTypeKeyUp && (event.modifierFlags & NSEventModifierFlagCommand) &&
                    [App.keyWindow.contentView isKindOfClass:MahoHALContentView.class])
                    [App.keyWindow sendEvent:event];
                else
                    [App sendEvent:event];
                until = NSDate.distantPast;
            }
            [App updateWindows];
            ReapClosedWindows();
            return true;
        }
    }

    bool Wake(std::error_code& ec) noexcept override
    {
        @autoreleasepool {
            @try {
                return PostWake(App) || Fail(ec, std::errc::io_error);
            }
            @catch (NSException*) {
                return Fail(ec, std::errc::io_error);
            }
        }
    }

private:
    void ReapClosedWindows()
    {
        if (!ClosedWindowsPending)
            return;
        ClosedWindowsPending = false;
        for (NSNumber* key in Windows.allKeys)
        {
            MahoHALWindow* window = (MahoHALWindow*)Windows[key];
            if (!window.closedView)
                continue;
            const auto identity = key.unsignedLongLongValue;
            if (!Events.Surfaces.Retire(identity))
            {
                ClosedWindowsPending = true;
                continue;
            }
            Events.Surfaces.Lost(identity);
            [Windows removeObjectForKey:key];
            CloseWindow(window);
        }
    }

    NSWindow* Find(FWindowId identity, std::error_code& ec) const
    {
        MahoHALWindow* window = (MahoHALWindow*)Windows[@(identity)];
        if (!window || window.closedView)
        {
            Fail(ec, std::errc::no_such_file_or_directory);
            return nil;
        }
        return window;
    }

    NSApplication* App;
    FWindowEvents& Events;
    NSMutableDictionary<NSNumber*, NSWindow*>* Windows;
    MahoHALApplicationDelegate* Delegate;
};
} // namespace

std::unique_ptr<FWindowDriver> OpenWindowDriver(FWindowEvents& events, std::error_code& ec)
{
    @autoreleasepool {
        if (![NSThread isMainThread])
        {
            Fail(ec, std::errc::operation_not_permitted);
            return {};
        }
        NSApplication* app = [NSApplication sharedApplication];
        if (!app || app.delegate)
        {
            Fail(ec, app ? std::errc::device_or_resource_busy : std::errc::io_error);
            return {};
        }
        if (app.activationPolicy != NSApplicationActivationPolicyRegular &&
            ![app setActivationPolicy:NSApplicationActivationPolicyRegular])
        {
            Fail(ec, std::errc::operation_not_permitted);
            return {};
        }
        ++SourceGeneration;
        auto driver = std::make_unique<FAppKitDriver>(app, events);
        static bool launched = false;
        if (!launched)
        {
            [app finishLaunching];
            launched = true;
        }
        return driver;
    }
}
} // namespace Maho::HAL::Detail
