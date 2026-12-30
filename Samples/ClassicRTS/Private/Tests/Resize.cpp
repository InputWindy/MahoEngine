#include "Tests/Smoke.h"
#include "Platform/Display.h"
#include <RHI/IRHI.h>
#include <Window/IWindow.h>
#include <chrono>
#include <cstdio>
#include <stdexcept>
#include <system_error>
#include <thread>

namespace Maho::Skirmish
{
void VerifyResize(FController& Game, FDisplay& Display, const std::function<bool()>& Render)
{
    using namespace std::chrono_literals;
    using FClock = std::chrono::steady_clock;
    auto Window = GetWindow();
    auto Rhi = GetRHI();
    if (!Window || !Rhi) throw std::runtime_error("Missing test services");
    const auto Id = Window->GetMainWindow().Id;
    int Changes = 0, Verified = 0;
    const auto Resize = [&](int W, int H) {
        std::error_code Error;
        if (!Window->SetSize(Id, W, H, Error)) throw std::system_error(Error, "Resize");
        ++Changes;
    };
    const auto Pump = [&] {
        if (!Display.Poll()) throw std::runtime_error("Lost resize window");
        Game.Handle(Display.Input());
    };
    const auto Check = [&](int W, int H) {
        Resize(W, H);
        const auto Deadline = FClock::now() + 4s;
        int Valid = 0;
        while (Valid < 6 && FClock::now() < Deadline)
        {
            Pump();
            const auto& M = Display.Input().Metrics;
            const bool Presented = Render();
            const auto Pixels = Rhi->GetSwapchainInfo().Extent;
            if (Presented && M.Width == W && M.Height == H && int(Pixels.Width) == M.PixelWidth &&
                int(Pixels.Height) == M.PixelHeight)
                ++Valid;
            else
                Valid = 0;
            std::this_thread::sleep_for(5ms);
        }
        std::printf("resize %dx%d after %d changes: %d consecutive presents\n", W, H, Changes, Valid);
        std::fflush(stdout);
        if (Valid != 6) throw std::runtime_error("Swapchain did not converge");
        Verified += Valid;
    };

    Check(1120, 840);
    Check(1472, 660);
    Check(645, 920);
    for (int I = 0; I < 3; ++I)
        Game.KeyPress(HAL::EKey::Enter);
    Game.AdvanceUI(BriefingSeconds);
    if (Game.Screen().Page != EPage::Battle) throw std::runtime_error("Missing battle during resize");
    for (int Pass = 0; Pass < 2; ++Pass)
    {
        // Reproduce a size change between the input snapshot and image acquisition.
        for (int I = 0; I < 48; ++I)
        {
            Pump();
            const int Step = Pass ? 47 - I : I;
            Resize(720 + Step * 14, 520 + Step * 9);
            Game.Tick();
            Render();
            std::this_thread::sleep_for(6ms);
        }
        Check(1120, 840);
    }
    std::error_code Error;
    if (!Window->SetVisible(Id, false, Error)) throw std::system_error(Error);
    for (int I = 0; I < 16; ++I)
    {
        Pump();
        Render();
        std::this_thread::sleep_for(12ms);
    }
    // Exercise both mode changes while the window remains hidden. Keep the
    // live presentation tests off the desktop even if Windows adjusts placement.
    int Toggles = 0;
    Game.ToggleFullscreen = [&] {
        if (!Display.ToggleFullscreen()) throw std::runtime_error("Fullscreen request rejected");
        ++Toggles;
        return true;
    };
    using K = HAL::EKey;
    const auto Chord = [&](K Modifier, K Key) {
        FInputFrame Frame;
        using E = HAL::EWindowEvent;
        Frame.Events = {{.Type = E::KeyDown, .Key = Modifier}, {.Type = E::KeyDown, .Key = Key},
                        {.Type = E::KeyUp, .Key = Key}, {.Type = E::KeyUp, .Key = Modifier}};
        Game.Handle(Frame);
    };
    Chord(K::LeftControl, K::F);
    Chord(K::RightAlt, K::Enter);
    Game.ToggleFullscreen = {};
    if (Toggles != 2 || Game.Screen().Page != EPage::Battle)
        throw std::runtime_error("Fullscreen input or restoration failed");
    if (!Window->SetPosition(Id, -23000, -23000, Error)) throw std::system_error(Error);
    if (!Window->SetVisible(Id, true, Error)) throw std::system_error(Error);
    Check(1120, 840);
    std::puts("PASS hidden fullscreen: Ctrl+F and Alt+Enter, windowed playback restored.");
    std::printf("PASS native resize: %d changes, %d stable presentations, hide and restore.\n", Changes, Verified);
}
} // namespace Maho::Skirmish
