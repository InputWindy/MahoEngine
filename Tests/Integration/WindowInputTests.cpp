// Headless cursor checks adapted from Maho2 Samples/Sandbox (28c636d).
// Copyright (c) 2026 InputWindy. MIT license, see LICENSE.Maho2.txt.
#include <EntryPoint.h>
#include <Input/IInputFrames.h>
#include <Window/IWindow.h>

#include <algorithm>
#include <cstdio>
#include <stdexcept>
#include <utility>

namespace
{
using namespace Maho;
#define EXPECT(Expr) do { if (!(Expr)) throw std::runtime_error(#Expr); } while (false)

class FWindowInputTest final : public FEngineBase
{
    // Release all three leases through member destruction before the engine
    // unloads either plugin, including when a test throws during startup.
    TServiceLease<IWindow> Windows;
    TServiceLease<IInputFrames> Frames;
    TServiceLease<IInputService> Input;
    std::uint64_t Cursor = 0;
    HAL::FWindowId Remaining = 0;

    bool OnStartup() override
    {
        Windows = GetWindow();
        Frames = GetInputFrames();
        Input = GetInputService();
        EXPECT(Windows && Frames && Input);
        EXPECT(!Windows->GetMainWindow().Id);
        return true;
    }

    FInputFrame Sample(std::uint64_t number, std::span<const HAL::FWindowEvent> events)
    {
        const auto state = Windows->GetMainWindow();
        const auto source = state.bHeadless ? 0 : state.Id;
        EXPECT(Frames->PollEvents(number, events, source, state.Metrics, state.bCursorLocked));
        Input->Tick(Frames->GetKeySamples(), 1.0f / 60.0f);
        std::vector<FInputFrame> out;
        EXPECT(Frames->ReadInputFrames(Cursor, out) == EInputFrameRead::Complete);
        EXPECT(Cursor == number && out.size() == 1 && out.front().FrameNumber == number);
        EXPECT(out.front().Window == source);
        return std::move(out.front());
    }

    void Headless()
    {
        std::error_code ec;
        FWindowDesc desc;
        desc.Width = 320;
        desc.Height = 200;
        desc.bHeadless = true;
        const auto id = Windows->CreateWindow(desc, ec);
        EXPECT(id && !ec && Windows->IsHeadless() && !Windows->HasWindow());
        EXPECT(Windows->GetMainWindow().Id == id && !Windows->IsCursorLocked());
        EXPECT(Windows->GetWidth() == 320 && Windows->GetHeight() == 200);
        bool visited = false;
        EXPECT(!Windows->WithWindow(id, [&](const auto&) noexcept { visited = true; }, ec));
        EXPECT(ec && !visited);

        std::vector<HAL::FWindowEvent> events;
        for (std::uint64_t number = 1; number <= 2; ++number)
        {
            const bool locked = number == 1;
            EXPECT(Windows->SetCursorLocked(id, locked, ec) && !ec);
            EXPECT(Windows->IsCursorLocked() == locked);
            EXPECT(Windows->PollEvents(events, ec) && !ec && events.empty());
            const auto frame = Sample(number, events);
            EXPECT(frame.bCursorLocked == locked && frame.Events.empty());
            EXPECT(frame.WindowWidth == 320 && frame.WindowHeight == 200);
            EXPECT(frame.MouseDeltaX == 0 && frame.MouseDeltaY == 0);
        }

        // A second reader sees the same snapshots despite the first reader
        // advancing through both frames and the lock request changing.
        std::uint64_t reader = 0;
        std::vector<FInputFrame> history;
        EXPECT(Frames->ReadInputFrames(reader, history) == EInputFrameRead::Complete);
        EXPECT(reader == 2 && history.size() == 2 && history[0].bCursorLocked && !history[1].bCursorLocked);

        // Replay host samples through the same frame-to-action path. No OS
        // event injection or hardware keyboard is required.
        constexpr auto key = HAL::EKey::Space;
        constexpr auto index = static_cast<std::size_t>(key);
        EXPECT(Input->RegisterAction({1, "Jump"}));
        FInputMappingContextDesc context;
        context.ContextId = 1;
        context.Name = "Gameplay";
        auto& binding = context.Mappings.emplace_back();
        binding.ActionId = 1;
        binding.KeyCode = static_cast<std::int32_t>(key);
        EXPECT(Input->AddMappingContext(context));
        auto& press = events.emplace_back();
        press.Type = HAL::EWindowEvent::KeyDown;
        press.Key = key;
        const auto down = Sample(3, events);
        EXPECT(down.KeysPressed[index] && down.KeysDown[index]);
        const auto* action = Input->GetActionState(1);
        EXPECT(action && action->bActive && action->EventType == EInputTriggerEventType::Triggered);
        press.Type = HAL::EWindowEvent::KeyUp;
        const auto up = Sample(4, events);
        EXPECT(up.KeysReleased[index] && !up.KeysDown[index]);
        EXPECT(!action->bActive && action->EventType == EInputTriggerEventType::Completed);
        EXPECT(down.Events.size() == 1 && down.Events[0].Type == HAL::EWindowEvent::KeyDown);

        EXPECT(Windows->SetCursorLocked(id, true, ec));
        EXPECT(Windows->DestroyWindow(id, ec) && !ec);
        EXPECT(!Windows->IsCursorLocked() && !Windows->GetMainWindow().Id);
    }

    void Desktop()
    {
        std::error_code ec;
        FWindowDesc desc;
        desc.Title = "Maho hidden window";
        desc.Width = 480;
        desc.Height = 300;
        desc.bVisible = false;
        const auto first = Windows->CreateWindow(desc, ec);
        if (!first)
        {
            // An X11 host without a display must report the missing device,
            // never pretend that it created a native window.
            EXPECT(ec == std::errc::no_such_device && !Windows->GetMainWindow().Id);
            std::puts("No display device. Verified explicit native creation failure.");
            return;
        }
        EXPECT(!ec && Windows->HasWindow() && !Windows->IsHeadless());
        EXPECT(Windows->GetMainWindow().Id == first && !Windows->IsCursorLocked());
        const auto second = Windows->CreateWindow(desc, ec);
        EXPECT(second && second != first && !ec);
        EXPECT(Windows->SetMainWindow(first, ec));
        std::vector<FWindowState> states;
        EXPECT(Windows->GetWindows(states, ec) && states.size() == 2);
        bool borrowed = false;
        EXPECT(Windows->WithWindow(first, [&](const HAL::FNativeWindow& native) noexcept {
            borrowed = native.Window != nullptr && native.Generation != 0;
        }, ec) && borrowed && !ec);
        EXPECT(Windows->SetTitle(first, "Hidden test", ec));
        EXPECT(Windows->SetCloseRequested(first, true, ec) && Windows->ShouldClose());
        EXPECT(Windows->HasWindow() && Windows->SetCloseRequested(first, false, ec));
        EXPECT(!Windows->ShouldClose());

        std::vector<HAL::FWindowEvent> events;
        EXPECT(Windows->PollEvents(events, ec) && !ec);
        const auto frame = Sample(5, events);
        EXPECT(frame.Window == first && frame.WindowWidth && frame.WindowHeight);
        EXPECT(std::ranges::any_of(frame.Events, [first](const auto& event) {
            return event.Window == first && event.Type == HAL::EWindowEvent::Created;
        }));
        EXPECT(std::ranges::none_of(frame.Events, [second](const auto& event) { return event.Window == second; }));

        EXPECT(Windows->SetMainWindow(second, ec));
        // Move the lease to an independent submission owner. It must
        // observe retirement without a second window call or a new frame.
        bool retired = false;
        FThreadedServer render("SurfaceConsumer");
        EXPECT(render.Initialize());
        HAL::FWindowSurface surface;
        EXPECT(Windows->AcquireSurface(first, surface, ec));
        EXPECT(render.TryPost([lease = std::move(surface), &retired]() mutable {
            using namespace std::chrono_literals;
            const auto deadline = std::chrono::steady_clock::now() + 3s;
            auto state = lease.GetState();
            while (!state.Revoking && std::chrono::steady_clock::now() < deadline)
            {
                (void)lease.WaitForChange(state.Revision, 50ms);
                state = lease.GetState();
            }
            retired = state.Revoking && !state.CanPresent();
            lease.Reset();
        }));
        EXPECT(!Windows->DestroyWindow(first, ec) && ec == std::errc::operation_in_progress);
        render.Flush();
        EXPECT(retired && !surface);
        render.Shutdown();
        EXPECT(Windows->DestroyWindow(first, ec));
        EXPECT(!Windows->WithWindow(first, [](const auto&) noexcept {}, ec) && ec);
        EXPECT(Windows->GetWindows(states, ec) && !ec && states.size() == 1 && states[0].Id == second);
        EXPECT(Windows->PollEvents(events, ec));
        EXPECT(std::ranges::any_of(events, [first](const auto& event) {
            return event.Window == first && event.Type == HAL::EWindowEvent::Destroyed;
        }));
        EXPECT(Sample(6, events).Window == second);
        Remaining = second;
    }

    int OnRun() override
    {
        Headless();
        Desktop();
        return 0;
    }

    void OnShutdown() override
    {
        // Leave a live hidden window to the plugin. The engine must retire
        // the pump and close the source on its owner before unloading.
        if (Remaining)
            EXPECT(Windows->HasWindow() && Windows->GetMainWindow().Id == Remaining);
    }
};
} // namespace

MAHO_IMPLEMENT_ENGINE(FWindowInputTest)
