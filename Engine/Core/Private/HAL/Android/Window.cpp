#include "InputBridge.h"
#include <algorithm>
#include <numbers>
#include <Core/HAL/Detail/MobileWindow.h>
#include <android/configuration.h>
#include <android/input.h>
#include <android/native_activity.h>
#include <android/native_window.h>
#include <cmath>

namespace Maho::HAL::Detail
{
namespace
{
thread_local FAndroidWindowSource* Current = nullptr;

// Native callbacks may arrive after a UI-thread runnable has been queued.
// Check both the driver and surface generation, then copy only native data.
// The destructor removes the target under this same gate before detaching.
class FAndroidDriver final : public FMobileWindowDriver
{
    FAndroidWindowSource& Host;
    inline static std::mutex Gate;
    inline static FAndroidDriver* Active = nullptr;
    inline static jlong NextRoute = 0;
    const jlong Route = ++NextRoute;
    std::uint64_t CurrentSession = 0, Editor = 0, PointerSession = 0;
    EKeyboardType Keyboard = EKeyboardType::Normal;
    FWindowRect Caret{};
    double EditorScale = 1;
    bool Composing = false, WantsCapture = false;

    static void JNICALL Receive(JNIEnv* env, jclass, jlong route, jlong token, jint kind,
                                jstring text, jint a, jint b, jint c, jint d) noexcept
    {
        std::lock_guard lock(Gate);
        if (!Active || Active->Route != route) return;
        try { Active->OnEvent(env, static_cast<std::uint64_t>(token), kind, text, a,b,c,d); }
        catch (...) { Active->Source.Input(Active->CurrentSession, {EWindowEvent::Resync}); }
    }

    void OnEvent(JNIEnv* env, std::uint64_t token, int kind, jstring text, int a, int b, int c, int d)
    {
        if (kind == 6)
        {
            Host.SetHostInsets(a,b,c,d);
            return;
        }
        if (kind == 4 || kind == 5)
        {
            if (!token || token != PointerSession || (kind == 4 && !WantsCapture)) return;
            if (kind == 5) WantsCapture = false;
            Source.Input(PointerSession, {kind == 4 ? EWindowEvent::CaptureGained : EWindowEvent::CaptureLost});
            return;
        }
        if (!token || Editor != token || Source.BeginInput() != CurrentSession) return;
        FWindowEvent event;
        auto& edit = event.Edit;
        edit.Session = token;
        edit.Keyboard = Keyboard;
        edit.Caret = Caret;
        if (kind == 0 && text)
        {
            const jsize length = env->GetStringLength(text);
            if (a < 0 || b < a || b > length) return;
            auto& value = edit.Text;
            value.resize(length);
            if (length)
                env->GetStringRegion(text, 0, length, reinterpret_cast<jchar*>(value.data()));
            if (env->ExceptionCheck()) { env->ExceptionClear(); return; }
            edit.SelectionStart = a;
            edit.SelectionEnd = b;
            const bool marked = c >= 0 && d > c && d <= length;
            if (marked || Composing)
            {
                FWindowEvent preedit{EWindowEvent::Composition};
                preedit.Edit.Session = token;
                if (marked)
                {
                    edit.MarkedStart = c;
                    edit.MarkedEnd = d;
                    preedit.Edit.Text = value.substr(c, d - c);
                    preedit.Edit.MarkedStart = 0;
                    preedit.Edit.MarkedEnd = d - c;
                    preedit.Edit.SelectionStart = std::clamp(a, c, d) - c;
                    preedit.Edit.SelectionEnd = std::clamp(b, c, d) - c;
                }
                Source.Input(CurrentSession, std::move(preedit));
            }
            Composing = marked;
            event.Type = EWindowEvent::TextEdit;
        }
        else if (kind == 1) event.Type = EWindowEvent::TextAction;
        else if (kind == 2)
        {
            event.Type = EWindowEvent::TextCancelled;
            Host.Editing = false;
            Editor = 0;
            Composing = false;
        }
        else if (kind == 3)
        {
            event.Type = EWindowEvent::KeyboardChanged;
            auto units = [&](int px) { return static_cast<int>(std::lround(px / EditorScale)); };
            event.KeyboardFrame = {units(a), units(b), units(c), units(d)};
        }
        else return;
        Source.Input(CurrentSession, std::move(event));
    }

public:
    FAndroidDriver(FAndroidWindowSource& source, FWindowEvents& events)
        : FMobileWindowDriver(source, events), Host(source) {}

    bool Bind(std::error_code& ec)
    {
        FJavaInput java(Host.Activity);
        auto bind = java.Method("bind", "(J)V");
        if (!bind) return Fail(ec, std::errc::function_not_supported);
        const JNINativeMethod handler{const_cast<char*>("deliver"),
            const_cast<char*>("(JJILjava/lang/String;IIII)V"), reinterpret_cast<void*>(&Receive)};
        if (java.Env->RegisterNatives(java.Class, &handler, 1) != JNI_OK)
            return Fail(ec, std::errc::io_error);
        std::lock_guard lock(Gate);
        java.Env->CallVoidMethod(java.Object, bind, Route);
        if (!java.Good()) return Fail(ec, std::errc::io_error);
        Active = this;
        return true;
    }

    ~FAndroidDriver() override
    {
        {
            std::lock_guard lock(Gate);
            if (Active != this) return;
            Active = nullptr;
            Host.Editing = false;
        }
        FJavaInput java(Host.Activity);
        if (auto unbind = java.Method("unbind", "(J)V"))
            java.Env->CallVoidMethod(java.Object, unbind, Route);
    }

    bool AcquireSurface(FWindowId id, FWindowSurface& out, std::error_code& ec) override
    {
        return Source.AcquireSurface(EWindowPlatform::Android, id, nullptr, out, ec);
    }

    bool WithWindow(FWindowId id, const FWindowVisitor& visitor, std::error_code& ec) override
    {
        return Source.Visit(EWindowPlatform::Android, id, visitor, ec);
    }

    bool SetTextInput(FWindowId id, const FTextInputState* state, std::error_code& ec) override
    {
        const auto channel = Source.BeginInput();
        FWindowMetrics metrics;
        if (!channel || !Source.GetMetrics(id, metrics, ec))
            return ec ? false : Fail(ec, std::errc::no_such_device);
        if (state && !metrics.Focused) return Fail(ec, std::errc::resource_unavailable_try_again);
        FJavaInput java(Host.Activity);
        auto method = java.Method("edit", "(JJLjava/lang/String;IIIIIIIII)V");
        if (!method) return Fail(ec, std::errc::function_not_supported);
        const FTextInputState empty;
        const auto& edit = state ? *state : empty;
        const auto text = java.Env->NewString(reinterpret_cast<const jchar*>(edit.Text.data()),
                                              static_cast<jsize>(edit.Text.size()));
        if (!text) return Fail(ec, std::errc::not_enough_memory);
        const auto pixels = [&](int units) {
            return static_cast<jint>(std::round(std::clamp(units * metrics.Scale,
                                     double(INT32_MIN), double(INT32_MAX))));
        };
        std::lock_guard lock(Gate);
        java.Env->CallVoidMethod(java.Object, method, Route, static_cast<jlong>(edit.Session), text,
            edit.SelectionStart, edit.SelectionEnd, edit.MarkedStart, edit.MarkedEnd,
            static_cast<jint>(edit.Keyboard), pixels(edit.Caret.X), pixels(edit.Caret.Y),
            pixels(edit.Caret.Width), pixels(edit.Caret.Height));
        if (!java.Good()) return Fail(ec, std::errc::io_error);
        if (Editor != edit.Session) Composing = false;
        Editor = edit.Session;
        CurrentSession = channel;
        Keyboard = edit.Keyboard;
        Caret = edit.Caret;
        EditorScale = metrics.Scale;
        Host.Editing = state != nullptr;
        return true;
    }

    bool SetCursorOptions(FWindowId id, FCursorOptions options, std::error_code& ec) override
    {
        const auto channel = Source.BeginInput();
        FWindowMetrics metrics;
        if (!channel || !Source.GetMetrics(id, metrics, ec))
            return ec ? false : Fail(ec, std::errc::no_such_device);
        const bool enabled = options.Capture || options.RawMotion || options.Confine;
        // Android grants capture as a hidden, relative pointer, asynchronously.
        if (enabled == options.Visible) return Fail(ec, std::errc::not_supported);
        if (enabled && !metrics.Focused) return Fail(ec, std::errc::resource_unavailable_try_again);
        FJavaInput java(Host.Activity);
        auto method = java.Method("pointer", "(JJZ)V");
        if (!method) return Fail(ec, std::errc::function_not_supported);
        std::lock_guard lock(Gate);
        java.Env->CallVoidMethod(java.Object, method, Route, static_cast<jlong>(channel), static_cast<jboolean>(enabled));
        if (!java.Good()) return Fail(ec, std::errc::io_error);
        PointerSession = channel;
        WantsCapture = enabled;
        return true;
    }
};
EKey Key(int code) noexcept
{
    if (code >= AKEYCODE_A && code <= AKEYCODE_Z)
        return static_cast<EKey>(static_cast<int>(EKey::A) + code - AKEYCODE_A);
    if (code >= AKEYCODE_1 && code <= AKEYCODE_9)
        return static_cast<EKey>(static_cast<int>(EKey::Digit1) + code - AKEYCODE_1);
    if (code >= AKEYCODE_F1 && code <= AKEYCODE_F12)
        return static_cast<EKey>(static_cast<int>(EKey::F1) + code - AKEYCODE_F1);
    if (code >= AKEYCODE_NUMPAD_1 && code <= AKEYCODE_NUMPAD_9)
        return static_cast<EKey>(static_cast<int>(EKey::Keypad1) + code - AKEYCODE_NUMPAD_1);
    switch (code)
    {
    case AKEYCODE_0: return EKey::Digit0;
    case AKEYCODE_TAB: return EKey::Tab;
    case AKEYCODE_SPACE: return EKey::Space;
    case AKEYCODE_ENTER: return EKey::Enter;
    case AKEYCODE_ESCAPE: return EKey::Escape;
    case AKEYCODE_DEL: return EKey::Backspace;
    case AKEYCODE_FORWARD_DEL: return EKey::Delete;
    case AKEYCODE_MOVE_HOME: return EKey::Home;
    case AKEYCODE_MOVE_END: return EKey::End;
    case AKEYCODE_PAGE_UP: return EKey::PageUp;
    case AKEYCODE_PAGE_DOWN: return EKey::PageDown;
    case AKEYCODE_INSERT: return EKey::Insert;
    case AKEYCODE_DPAD_UP: return EKey::Up;
    case AKEYCODE_DPAD_DOWN: return EKey::Down;
    case AKEYCODE_DPAD_LEFT: return EKey::Left;
    case AKEYCODE_DPAD_RIGHT: return EKey::Right;
    case AKEYCODE_CTRL_LEFT: return EKey::LeftControl;
    case AKEYCODE_CTRL_RIGHT: return EKey::RightControl;
    case AKEYCODE_SHIFT_LEFT: return EKey::LeftShift;
    case AKEYCODE_SHIFT_RIGHT: return EKey::RightShift;
    case AKEYCODE_ALT_LEFT: return EKey::LeftAlt;
    case AKEYCODE_ALT_RIGHT: return EKey::RightAlt;
    case AKEYCODE_META_LEFT: return EKey::LeftMeta;
    case AKEYCODE_META_RIGHT: return EKey::RightMeta;
    case AKEYCODE_CAPS_LOCK: return EKey::CapsLock;
    case AKEYCODE_SCROLL_LOCK: return EKey::ScrollLock;
    case AKEYCODE_NUM_LOCK: return EKey::NumLock;
    case AKEYCODE_NUMPAD_0: return EKey::Keypad0;
    case AKEYCODE_NUMPAD_DOT: return EKey::KeypadPeriod;
    case AKEYCODE_NUMPAD_ADD: return EKey::KeypadPlus;
    case AKEYCODE_NUMPAD_SUBTRACT: return EKey::KeypadMinus;
    case AKEYCODE_NUMPAD_MULTIPLY: return EKey::KeypadMultiply;
    case AKEYCODE_NUMPAD_DIVIDE: return EKey::KeypadDivide;
    case AKEYCODE_NUMPAD_ENTER: return EKey::KeypadEnter;
    case AKEYCODE_COMMA: return EKey::Comma;
    case AKEYCODE_PERIOD: return EKey::Period;
    case AKEYCODE_SLASH: return EKey::Slash;
    case AKEYCODE_BACKSLASH: return EKey::Backslash;
    case AKEYCODE_LEFT_BRACKET: return EKey::LeftBracket;
    case AKEYCODE_RIGHT_BRACKET: return EKey::RightBracket;
    case AKEYCODE_SEMICOLON: return EKey::Semicolon;
    case AKEYCODE_APOSTROPHE: return EKey::Apostrophe;
    case AKEYCODE_GRAVE: return EKey::Grave;
    case AKEYCODE_MINUS: return EKey::Minus;
    case AKEYCODE_EQUALS: return EKey::Equal;
    default: return EKey::Unknown;
    }
}

// The glue thread is not the UI thread. Ask the device's actual keyboard
// layout for text instead of interpreting key codes as characters.
void KeyboardText(FAndroidWindowSource& source, const AInputEvent* input) noexcept
{
    JNIEnv* env = nullptr;
    auto* vm = source.VM;
    const auto status = vm->GetEnv(reinterpret_cast<void**>(&env), JNI_VERSION_1_6);
    if (status != JNI_OK && (status != JNI_EDETACHED || vm->AttachCurrentThread(&env, nullptr) != JNI_OK))
        return;
    const auto detach = [status](JavaVM* v) { if (status == JNI_EDETACHED) v->DetachCurrentThread(); };
    std::unique_ptr<JavaVM, decltype(detach)> attachment(vm, detach);
    if (env->ExceptionCheck())
        return;
    if (env->PushLocalFrame(4) != JNI_OK)
    {
        env->ExceptionClear();
        return;
    }
    const auto pop = [](JNIEnv* e) {
        if (e->ExceptionCheck()) e->ExceptionClear();
        e->PopLocalFrame(nullptr);
    };
    std::unique_ptr<JNIEnv, decltype(pop)> frame(env, pop);
    auto type = env->FindClass("android/view/KeyCharacterMap");
    if (!type) return;
    auto load = env->GetStaticMethodID(type, "load", "(I)Landroid/view/KeyCharacterMap;");
    if (!load) return;
    auto map = env->CallStaticObjectMethod(type, load, AInputEvent_getDeviceId(input));
    if (env->ExceptionCheck() || !map) return;
    auto get = env->GetMethodID(type, "get", "(II)I");
    if (!get) return;
    int value = env->CallIntMethod(map, get, AKeyEvent_getKeyCode(input), AKeyEvent_getMetaState(input));
    if (env->ExceptionCheck() || !value) return;
    const auto emit = [&](int scalar) {
        if (scalar <= 0 || scalar > 0x10ffff || (scalar >= 0xd800 && scalar <= 0xdfff)) return;
        FWindowEvent event{EWindowEvent::Text};
        event.TextSource = ETextSource::KeyLayout;
        event.Codepoint = static_cast<char32_t>(scalar);
        source.Input(source.InputSession, std::move(event));
    };
    if (value < 0)
    {
        if (source.Accent) emit(source.Accent);
        source.Accent = value & 0x7fffffff;
        return;
    }
    if (const auto accent = std::exchange(source.Accent, 0))
    {
        auto combine = env->GetStaticMethodID(type, "getDeadChar", "(II)I");
        if (!combine) return;
        const int result = env->CallStaticIntMethod(type, combine, accent, value);
        if (env->ExceptionCheck()) return;
        if (result) value = result;
        else emit(accent);
    }
    emit(value);
}

void Mouse(FAndroidWindowSource& source, const AInputEvent* input, int action, bool relative) noexcept
{
    FWindowEvent event{EWindowEvent::MouseMove};
    event.X = AMotionEvent_getX(input, 0) / source.Scale;
    event.Y = AMotionEvent_getY(input, 0) / source.Scale;
    if (action == AMOTION_EVENT_ACTION_SCROLL)
    {
        event.Type = EWindowEvent::Wheel;
        event.DeltaX = AMotionEvent_getAxisValue(input, AMOTION_EVENT_AXIS_HSCROLL, 0);
        event.DeltaY = AMotionEvent_getAxisValue(input, AMOTION_EVENT_AXIS_VSCROLL, 0);
        source.Input(source.InputSession, std::move(event));
        return;
    }
    if (action == AMOTION_EVENT_ACTION_CANCEL)
    {
        source.Buttons = 0;
        source.Input(source.InputSession, {EWindowEvent::CaptureLost});
        return;
    }
    if (action == AMOTION_EVENT_ACTION_MOVE || action == AMOTION_EVENT_ACTION_HOVER_MOVE)
    {
        if (relative)
        {
            event.Type = EWindowEvent::RawMotion;
            event.DeltaX = AMotionEvent_getX(input, 0);
            event.DeltaY = AMotionEvent_getY(input, 0);
        }
        source.Input(source.InputSession, event);
    }
    constexpr EMouseButton buttons[] = {EMouseButton::Left, EMouseButton::Right, EMouseButton::Middle,
                                        EMouseButton::Extra1, EMouseButton::Extra2};
    const int state = AMotionEvent_getButtonState(input);
    const int changed = std::exchange(source.Buttons, state) ^ state;
    for (unsigned i = 0; i < std::size(buttons); ++i)
    {
        if (!(changed & (1 << i))) continue;
        event.Type = (state & (1 << i)) ? EWindowEvent::MouseDown : EWindowEvent::MouseUp;
        event.Button = buttons[i];
        source.Input(source.InputSession, event);
    }
}
} // namespace

std::shared_ptr<FAndroidWindowSource> MakeAndroidWindowSource(ANativeActivity* activity) noexcept
{
    try { return std::make_shared<FAndroidWindowSource>(activity); }
    catch (...) { return {}; }
}

FAndroidWindowSource* AndroidSource() noexcept { return Current; }

void BindAndroidWindowSource(FAndroidWindowSource* source) noexcept { Current = source; }

void UpdateAndroidWindow(FAndroidWindowSource* source, ANativeWindow* window, bool focused,
                         AConfiguration* configuration, bool replace, bool background, bool active) noexcept
{
    if (!source) return;
    if (!focused || !window || replace)
    {
        source->Buttons = source->Accent = 0;
        source->Editing = false;
        std::lock_guard lock(source->PadMutex);
        for (auto& [id, pad] : source->Pads)
        {
            auto& state = pad.State;
            pad.Hat = 0;
            pad.LeftTrigger = pad.RightTrigger = false;
            state.Buttons = 0;
            state.LeftX = state.LeftY = state.RightX = state.RightY = 0;
            state.LeftTrigger = state.RightTrigger = 0;
        }
    }
    const int density = configuration ? AConfiguration_getDensity(configuration) : 0;
    source->Scale = density > 0 && density < 0xfffe ? density / 160.0 : 1.0;
    FWindowMetrics m{};
    if (window)
    {
        m.Scale = source->Scale;
        m.PixelWidth = ANativeWindow_getWidth(window);
        m.PixelHeight = ANativeWindow_getHeight(window);
        m.Width = static_cast<int>(std::lround(m.PixelWidth / m.Scale));
        m.Height = static_cast<int>(std::lround(m.PixelHeight / m.Scale));
        m.Focused = focused;
    }
    source->Update(window, nullptr, m, replace, background, active);
}

void StopAndroidWindow(FAndroidWindowSource* source) noexcept
{
    if (source) source->Stop();
}

bool ForwardAndroidInput(FAndroidWindowSource* source, const AInputEvent* input) noexcept
{
    if (!source || !input) return false;
    if (PadEvent(*source, input)) return true;
    const auto session = source->BeginInput();
    if (!session) return false;
    if (std::exchange(source->InputSession, session) != session)
        source->Buttons = source->Accent = 0;
    const int type = AInputEvent_getType(input);
    if (type == AINPUT_EVENT_TYPE_KEY)
    {
        // During editing the IME may consume only one half of a key pair.
        // Leave all such keys with the active native InputConnection.
        if (source->Editing) return false;
        const int code = AKeyEvent_getKeyCode(input);
        // Leave navigation and volume handling to NativeActivity.
        if (code == AKEYCODE_BACK || code == AKEYCODE_HOME || code == AKEYCODE_POWER ||
            code == AKEYCODE_VOLUME_UP || code == AKEYCODE_VOLUME_DOWN || code == AKEYCODE_VOLUME_MUTE)
            return false;
        const int action = AKeyEvent_getAction(input);
        if (action != AKEY_EVENT_ACTION_DOWN && action != AKEY_EVENT_ACTION_UP) return false;
        const bool down = action == AKEY_EVENT_ACTION_DOWN;
        FWindowEvent event{down ? EWindowEvent::KeyDown : EWindowEvent::KeyUp};
        event.NativeKey = static_cast<std::uint32_t>(code);
        event.Key = Key(code);
        event.Repeat = AKeyEvent_getRepeatCount(input) > 0;
        source->Input(session, std::move(event));
        if (down) KeyboardText(*source, input);
        return true;
    }
    if (type != AINPUT_EVENT_TYPE_MOTION || !AMotionEvent_getPointerCount(input)) return false;
    const int device = AInputEvent_getSource(input);
    const int rawAction = AMotionEvent_getAction(input);
    const int action = rawAction & AMOTION_EVENT_ACTION_MASK;
    if (device == AINPUT_SOURCE_MOUSE_RELATIVE || (device & AINPUT_SOURCE_MOUSE) == AINPUT_SOURCE_MOUSE)
    {
        Mouse(*source, input, action, device == AINPUT_SOURCE_MOUSE_RELATIVE);
        return true;
    }
    if ((device & AINPUT_SOURCE_CLASS_POINTER) == 0) return false;
    const std::size_t index = (rawAction & AMOTION_EVENT_ACTION_POINTER_INDEX_MASK)
                               >> AMOTION_EVENT_ACTION_POINTER_INDEX_SHIFT;
    EWindowEvent kind;
    switch (action)
    {
    case AMOTION_EVENT_ACTION_DOWN: case AMOTION_EVENT_ACTION_POINTER_DOWN: kind = EWindowEvent::TouchDown; break;
    case AMOTION_EVENT_ACTION_UP: case AMOTION_EVENT_ACTION_POINTER_UP: kind = EWindowEvent::TouchUp; break;
    case AMOTION_EVENT_ACTION_MOVE: kind = EWindowEvent::TouchMove; break;
    case AMOTION_EVENT_ACTION_CANCEL: kind = EWindowEvent::TouchCancel; break;
    default: return false;
    }
    for (std::size_t i = 0; i < AMotionEvent_getPointerCount(input); ++i)
    {
        if (kind != EWindowEvent::TouchMove && kind != EWindowEvent::TouchCancel && i != index) continue;
        FWindowEvent event{kind};
        switch (AMotionEvent_getToolType(input, i))
        {
        case AMOTION_EVENT_TOOL_TYPE_FINGER: event.Pointer = EPointerType::Finger; break;
        case AMOTION_EVENT_TOOL_TYPE_STYLUS: event.Pointer = EPointerType::Pen; break;
        case AMOTION_EVENT_TOOL_TYPE_ERASER: event.Pointer = EPointerType::Eraser; break;
        default: break;
        }
        event.Pressure = std::clamp<double>(AMotionEvent_getPressure(input, i), 0, 1);
        const double major = AMotionEvent_getTouchMajor(input, i);
        const double minor = AMotionEvent_getTouchMinor(input, i);
        const double angle = AMotionEvent_getOrientation(input, i);
        if (major > 0 && minor > 0)
        {
            event.ContactWidth = std::hypot(major * std::sin(angle), minor * std::cos(angle)) / source->Scale;
            event.ContactHeight = std::hypot(major * std::cos(angle), minor * std::sin(angle)) / source->Scale;
        }
        if (event.Pointer == EPointerType::Pen || event.Pointer == EPointerType::Eraser)
        {
            const double tilt = AMotionEvent_getAxisValue(input, AMOTION_EVENT_AXIS_TILT, i);
            event.TiltX = std::atan2(std::sin(angle)*std::sin(tilt), std::cos(tilt))*180/std::numbers::pi;
            event.TiltY = std::atan2(-std::cos(angle)*std::sin(tilt), std::cos(tilt))*180/std::numbers::pi;
            event.HasTilt = tilt != 0;
        }
        event.TouchId = (static_cast<std::uint64_t>(AInputEvent_getDeviceId(input)) << 32) |
                        static_cast<std::uint32_t>(AMotionEvent_getPointerId(input, i));
        event.X = AMotionEvent_getX(input, i) / source->Scale;
        event.Y = AMotionEvent_getY(input, i) / source->Scale;
        source->Input(session, std::move(event));
    }
    return true;
}

std::unique_ptr<FWindowDriver> OpenWindowDriver(FWindowEvents& events, std::error_code& ec)
{
    if (!Current)
    {
        Fail(ec, std::errc::operation_not_permitted);
        return {};
    }
    auto driver = std::make_unique<FAndroidDriver>(*Current, events);
    if (!driver->Bind(ec)) return {};
    return driver;
}
} // namespace Maho::HAL::Detail
