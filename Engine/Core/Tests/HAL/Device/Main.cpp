#include <EntryPoint.h>
#include <Core/HAL/Debug.h>
#include <Core/HAL/Input.h>
#include <Core/HAL/Window.h>
#include <atomic>
#include <cstdio>
#include <utility>

using namespace Maho::HAL;

#if MAHO_PLATFORM_ANDROID
bool PostTestFrame(const FNativeWindow& native) noexcept;
#endif

// Exercise the same ownership boundary as an asynchronous renderer. No
// native rendering work is required to observe OS retirement in this test.
class FPresentationProbe
{
    std::atomic<bool> Stopping{false};
    Maho::FThreadedServer Reader{"SurfaceProbe"};

public:
    bool Start() { return Reader.Initialize(); }
    ~FPresentationProbe()
    {
        Stopping.store(true);
        Reader.Shutdown();
    }

    bool Observe(FWindowSystem& windows, FWindowId id)
    {
        FWindowSurface lease;
        std::error_code ec;
        if (!windows.AcquireSurface(id, lease, ec))
            return ec == std::errc::device_or_resource_busy || ec == std::errc::no_such_file_or_directory ||
                   ec == std::errc::resource_unavailable_try_again;

        return Reader.TryPost([this, surface = std::move(lease)]() mutable {
            using namespace std::chrono_literals;
            while (!Stopping.load())
            {
                const auto state = surface.GetState();
                FNativeWindow native{};
                if (state.Revoking)
                {
                    WriteDiagnostic(false, surface.TryGetNative(native) ?
                        "HALDevice invalid retired access" : "HALDevice surface retired");
                    break;
                }
                if (surface.TryGetNative(native))
                    WriteDiagnostic(false, "HALDevice surface ready");
                else if (state.Background)
                    WriteDiagnostic(false, "HALDevice surface background");
                else if (!state.Active)
                    WriteDiagnostic(false, "HALDevice surface paused");
                while (!Stopping.load() && !surface.WaitForChange(state.Revision, 50ms)) {}
            }
            surface.Reset();
        });
    }
};

class FWindowDevice final : public Maho::FEngineBase
{
    int OnRun() override
    {
        using namespace std::chrono_literals;
        FWindowSystem windows;
        std::error_code ec;
        if (!windows.Open(ec)) return 1;
        if (windows.Create({}, ec) || ec != std::errc::not_supported) return 2;
        FPresentationProbe probe;
        if (!probe.Start()) return 10;
        FInputDevices devices;
        std::vector<FGamepadState> pads;
        if (!devices.Open(ec) || !devices.PollGamepads(pads, ec)) return 6;
        bool waiting = devices.SetMotionEnabled(true, ec);
        WriteDiagnostic(false, waiting ? "HALDevice motion-enabled" : "HALDevice motion-unavailable");
        std::uint64_t session = 0;
        WriteDiagnostic(false, "HALDevice ready");
        FWindowEvent event;
        while (windows.Pump(5s, ec))
        {
            FMotionSample sample;
            if (waiting && devices.ReadMotion(sample, ec))
            {
                if (!sample.HasAcceleration && !sample.HasAngularVelocity) return 7;
                WriteDiagnostic(false, sample.HasAcceleration && sample.HasAngularVelocity ?
                    "HALDevice acceleration+gyro" : "HALDevice motion-sample");
                if (!devices.SetMotionEnabled(false, ec)) return 8;
                waiting = false;
            }
            while (windows.Poll(event))
            {
                char line[256];
                const char* name = "Other";
                switch (event.Type)
                {
                case EWindowEvent::Created:
                {
                    bool borrowed = false;
                    const bool live = windows.WithWindow(event.Window, [&](const FNativeWindow& native) {
                        borrowed = native.Window && native.Generation == event.Metrics.Generation;
#if MAHO_PLATFORM_ANDROID
                        borrowed = borrowed && PostTestFrame(native);
#endif
                    }, ec);
                    if (live && !borrowed) return 3;
                    if (live && !probe.Observe(windows, event.Window)) return 11;
                    name = live ? "CreatedBorrowed" : "CreatedExpired";
                    break;
                }
                case EWindowEvent::Destroyed:
                    if (windows.WithWindow(event.Window, [](auto&) {}, ec)) return 4;
                    name = "DestroyedExpired";
                    break;
                case EWindowEvent::Resized: name = "Resized"; break;
                case EWindowEvent::FocusGained:
                    if (!probe.Observe(windows, event.Window)) return 12;
                    name = "FocusGained";
                    break;
                case EWindowEvent::FocusLost: name = "FocusLost"; break;
                case EWindowEvent::TouchDown: name = "TouchDown"; break;
                case EWindowEvent::TouchMove: name = "TouchMove"; break;
                case EWindowEvent::TouchUp:
                    name = "TouchUp";
                    if (event.X < 110)
                    {
                        FTextInputState edit;
                        edit.Session = ++session;
                        edit.Text = u"\u6d4b\u8bd5";
                        edit.SelectionStart = edit.SelectionEnd = 2;
                        edit.Caret = {32,48,2,24};
                        if (!windows.SetTextInput(event.Window, &edit, ec)) return 9;
                        WriteDiagnostic(false, "HALDevice editor-started");
                    }
                    break;
                case EWindowEvent::TouchCancel: name = "TouchCancel"; break;
                case EWindowEvent::KeyDown: name = "KeyDown"; break;
                case EWindowEvent::KeyUp: name = "KeyUp"; break;
                case EWindowEvent::Text: name = "Text"; break;
                case EWindowEvent::TextEdit:
                    std::snprintf(line, sizeof(line), "HALDevice TextEdit session=%llu length=%zu selection=%d,%d marked=%d,%d",
                        static_cast<unsigned long long>(event.Edit.Session), event.Edit.Text.size(),
                        event.Edit.SelectionStart, event.Edit.SelectionEnd, event.Edit.MarkedStart, event.Edit.MarkedEnd);
                    WriteDiagnostic(false, line);
                    continue;
                case EWindowEvent::TextAction: name = "TextAction"; break;
                case EWindowEvent::TextCancelled: name = "TextCancelled"; break;
                case EWindowEvent::KeyboardChanged: name = "KeyboardChanged"; break;
                case EWindowEvent::CaptureGained: name = "CaptureGained"; break;
                case EWindowEvent::Quit: WriteDiagnostic(false, "HALDevice quit"); return 0;
                default: break;
                }
                // Keep input content, including key codes and touch positions, out of device logs.
                std::snprintf(line, sizeof(line), "HALDevice %s window=%llu",
                    name, static_cast<unsigned long long>(event.Window));
                WriteDiagnostic(false, line);
            }
        }
        return 5;
    }
};

MAHO_IMPLEMENT_ENGINE(FWindowDevice)
