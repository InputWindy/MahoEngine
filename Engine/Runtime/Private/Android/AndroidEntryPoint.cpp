#include "../MahoMain.h"
#include <Runtime/Platform/AndroidEntryPoint.h>
#include <Core/HAL/Paths.h>
#include <Core/HAL/Detail/MobileWindow.h>
#include "Lifecycle.h"

#include <android/log.h>
#include <android_native_app_glue.h>
#include <thread>

namespace
{
using Maho::Android::EEventType;
struct FHost;
thread_local FHost* Current = nullptr;

// Owned by android_main until the worker has returned. Only the glue thread
// touches android_app and the callback fields managed by android_native_app_glue.
struct FHost
{
    explicit FHost(android_app& app) : Activity(app.activity), Looper(app.looper)
    {
        ALooper_acquire(Looper);
    }
    ~FHost() { ALooper_release(Looper); }

    ANativeActivity* const Activity;
    ALooper* const Looper;
    std::shared_ptr<Maho::HAL::Detail::FAndroidWindowSource> Windows =
        Maho::HAL::Detail::MakeAndroidWindowSource(Activity);
    Maho::Android::Detail::FLifecycle Lifecycle;
    std::thread Worker;

    void RequestExit()
    {
        Maho::HAL::Detail::StopAndroidWindow(Windows.get());
        Lifecycle.Notify(EEventType::ExitRequested);
        ALooper_wake(Looper);
    }

    void Run()
    {
        Current = this;
        Maho::HAL::Detail::BindAndroidWindowSource(Windows.get());
        int result = 1;
        try
        {
            Maho::HAL::Detail::InitializeAndroidPaths(*Activity);
            char name[] = MAHO_ANDROID_APP_ID;
            char* argv[] = {name, nullptr};
            result = MahoMain(1, argv);
        }
        catch (...)
        {
            __android_log_print(ANDROID_LOG_ERROR, "Maho", "Unhandled exception in MahoMain");
        }
        Maho::HAL::Detail::BindAndroidWindowSource(nullptr);
        Current = nullptr;
        __android_log_print(result ? ANDROID_LOG_ERROR : ANDROID_LOG_INFO,
                            "Maho", "MahoMain exit=%d", result);
        RequestExit();
    }
};

void OnCommand(android_app* app, int32_t command)
{
    auto& host = *static_cast<FHost*>(app->userData);
    auto& life = host.Lifecycle;
    using enum EEventType;
    if (command == APP_CMD_TERM_WINDOW || command == APP_CMD_DESTROY)
        Maho::HAL::Detail::UpdateAndroidWindow(host.Windows.get(), nullptr, false, nullptr);
    if (command == APP_CMD_DESTROY)
        Maho::HAL::Detail::StopAndroidWindow(host.Windows.get());
    switch (command)
    {
    case APP_CMD_START: life.Notify(Start); break;
    case APP_CMD_RESUME:
        if (life.Notify(Resume))
        {
            try { host.Worker = std::thread(&FHost::Run, &host); }
            catch (...)
            {
                __android_log_print(ANDROID_LOG_ERROR, "Maho", "Could not start MahoMain");
                host.RequestExit();
            }
        }
        break;
    case APP_CMD_PAUSE: life.Notify(Pause); break;
    case APP_CMD_STOP: life.Notify(Stop); break;
    case APP_CMD_INIT_WINDOW: life.Notify(WindowCreated, app->window); break;
    case APP_CMD_TERM_WINDOW: life.Notify(WindowDestroyed); break;
    case APP_CMD_CONTENT_RECT_CHANGED:
    case APP_CMD_WINDOW_RESIZED: life.Notify(WindowResized); break;
    case APP_CMD_WINDOW_REDRAW_NEEDED: life.Notify(RedrawNeeded); break;
    case APP_CMD_GAINED_FOCUS: life.Notify(FocusGained); break;
    case APP_CMD_LOST_FOCUS: life.Notify(FocusLost); break;
    case APP_CMD_CONFIG_CHANGED: life.Notify(ConfigurationChanged); break;
    case APP_CMD_LOW_MEMORY: life.Notify(LowMemory); break;
    case APP_CMD_SAVE_STATE:
        app->savedState = life.CopyForAndroid(app->savedStateSize);
        life.Notify(SaveState);
        break;
    case APP_CMD_DESTROY: life.Notify(Destroy); break;
    default: break; // Glue attaches/detaches and drains the input queue.
    }
    switch (command)
    {
    case APP_CMD_INIT_WINDOW: case APP_CMD_CONTENT_RECT_CHANGED: case APP_CMD_WINDOW_RESIZED:
    case APP_CMD_CONFIG_CHANGED: case APP_CMD_GAINED_FOCUS: case APP_CMD_LOST_FOCUS:
    case APP_CMD_START: case APP_CMD_PAUSE: case APP_CMD_RESUME: case APP_CMD_STOP:
    {
        const auto state = life.Snapshot();
        Maho::HAL::Detail::UpdateAndroidWindow(host.Windows.get(), state.HasWindow ? app->window : nullptr,
            state.Focused && state.Resumed, app->config, command == APP_CMD_INIT_WINDOW,
            !state.Started, state.Resumed);
        break;
    }
    }
}
} // namespace

AAssetManager* Maho::GetAndroidAssetManager() noexcept
{
    return Current ? Current->Activity->assetManager : nullptr;
}

namespace Maho::Android
{
FLifecycleState GetState()
{
    return Current ? Current->Lifecycle.Snapshot() : FLifecycleState{.ExitRequested = true};
}

bool IsExitRequested() { return GetState().ExitRequested; }

void RequestExit()
{
    if (Current)
        Current->RequestExit();
}

bool WaitEvent(FEvent& event, std::chrono::milliseconds timeout)
{
    return Current && Current->Lifecycle.Wait(event, timeout);
}

bool PollEvent(FEvent& event) { return WaitEvent(event, std::chrono::milliseconds::zero()); }

bool WithWindow(const std::function<void(ANativeWindow*)>& visitor)
{
    return Current && Current->Lifecycle.VisitWindow(visitor);
}

std::span<const std::byte> GetRestoredState() noexcept
{
    return Current ? Current->Lifecycle.Restored() : std::span<const std::byte>{};
}

bool SetSavedState(std::span<const std::byte> bytes)
{
    return Current && Current->Lifecycle.Publish(bytes);
}
} // namespace Maho::Android

extern "C" void android_main(android_app* app)
{
    FHost host(*app);
    app->userData = &host;
    app->onAppCmd = OnCommand;
    app->onInputEvent = [](android_app* owner, AInputEvent* input) -> int32_t {
        auto& current = *static_cast<FHost*>(owner->userData);
        return Maho::HAL::Detail::ForwardAndroidInput(current.Windows.get(), input) ? 1 : 0;
    };
    if (app->savedState && app->savedStateSize)
    {
        try
        {
            host.Lifecycle.Restore({static_cast<const std::byte*>(app->savedState), app->savedStateSize});
        }
        catch (...)
        {
            __android_log_print(ANDROID_LOG_ERROR, "Maho", "Cannot copy Activity state");
            host.RequestExit();
        }
    }

    bool finishing = false;
    bool drainCommands = false;
    while (!app->destroyRequested)
    {
        // Every poll result may include a wakeup from MahoMain. Check the
        // sticky request even when the looper also returned another event.
        if (!finishing && host.Lifecycle.Snapshot().ExitRequested)
        {
            finishing = true;
            ANativeActivity_finish(host.Activity);
        }

        if (drainCommands)
        {
            // A broken looper must not leave the UI thread blocked in one of
            // the glue's synchronous callbacks. Its command pipe still works.
            const auto command = android_app_read_cmd(app);
            if (command < 0)
                break;
            android_app_pre_exec_cmd(app, command);
            OnCommand(app, command);
            android_app_post_exec_cmd(app, command);
            continue;
        }

        void* data = nullptr;
        const int event = ALooper_pollOnce(-1, nullptr, nullptr, &data);
        if (event == ALOOPER_POLL_ERROR)
        {
            __android_log_print(ANDROID_LOG_ERROR, "Maho", "Android looper failed");
            host.RequestExit();
            drainCommands = true;
        }
        else if ((event == LOOPER_ID_MAIN || event == LOOPER_ID_INPUT) && data)
        {
            auto* source = static_cast<android_poll_source*>(data);
            source->process(app, source);
        }
    }

    // A blocked WaitEvent must be signalled before joining. No detach: the
    // worker borrows the Activity's assets, which cease to exist after return.
    Maho::HAL::Detail::UpdateAndroidWindow(host.Windows.get(), nullptr, false, nullptr);
    Maho::HAL::Detail::StopAndroidWindow(host.Windows.get());
    host.Lifecycle.Notify(EEventType::Destroy);
    if (host.Worker.joinable())
        host.Worker.join();
    app->onAppCmd = nullptr;
    app->onInputEvent = nullptr;
    app->userData = nullptr;
}
