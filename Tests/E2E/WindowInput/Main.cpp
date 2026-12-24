#include <EntryPoint.h>
#include <Core/HAL/Debug.h>
#include <Window/IWindow.h>
#include <Input/IInputFrames.h>

#include <chrono>
#include <thread>

namespace
{
using namespace Maho;
using namespace std::chrono_literals;

class FMobileTest final : public FEngineBase
{
    int OnRun() override
    {
        auto window = GetWindow();
        auto frames = GetInputFrames();
        auto actions = GetInputService();
        std::error_code ec;
        if (!window || !frames || !actions || !window->Open(ec)) return 1;
        HAL::FInputDevices devices;
        if (!devices.Open(ec)) return 2;
        std::vector<HAL::FWindowEvent> events;
        const auto deadline = std::chrono::steady_clock::now() + 15s;
        while (std::chrono::steady_clock::now() < deadline)
        {
            if (!window->PollEvents(events, ec) || window->ShouldClose()) return 3;
            const auto main = window->GetMainWindow();
            if (main.Id && main.Metrics.Focused && main.Metrics.Width > 0 && main.Metrics.Height > 0)
            {
                if (!main.bHosted || !window->HasWindow()) return 4;
                bool live = false;
                if (!window->WithWindow(main.Id, [&](const HAL::FNativeWindow& native) {
                    live = native.Window && native.Generation == main.Metrics.Generation;
                }, ec) || !live) return 5;
                if (window->DestroyWindow(main.Id, ec) || ec != std::errc::not_supported) return 6;
                std::vector<HAL::FDisplayInfo> displays;
                std::vector<HAL::FGamepadState> pads;
                if (!window->GetDisplays(displays, ec) || displays.empty() || !devices.PollGamepads(pads, ec))
                    return 7;
                if (!frames->PollEvents(1, events, main.Id, main.Metrics, main.bCaptured, {pads, {}}))
                    return 8;
                actions->Tick(frames->GetKeySamples(), 0);
                std::uint64_t cursor = 0;
                std::vector<FInputFrame> read;
                if (frames->ReadInputFrames(cursor, read) != EInputFrameRead::Complete || read.size() != 1 ||
                    read[0].Window != main.Id || read[0].Gamepads.size() != pads.size()) return 9;
                HAL::FWindowSurface surface;
                if (!window->AcquireSurface(main.Id, surface, ec)) return 11;
                HAL::FNativeWindow target{};
                if (!surface.TryGetNative(target) || target.Generation != main.Metrics.Generation ||
                    (target.Platform == HAL::EWindowPlatform::IOS ? !target.Layer : !target.Window))
                    return 12;
                if (!surface.GetState().CanPresent()) return 13;
                surface.Reset();
                HAL::WriteDiagnostic(false, "WindowInputDevice presentation lease passed");
                HAL::WriteDiagnostic(false, "WindowInputDevice hosted frame passed");
                return 0;
            }
            std::this_thread::sleep_for(10ms);
        }
        return 10;
    }
};
} // namespace

MAHO_IMPLEMENT_ENGINE(FMobileTest)
