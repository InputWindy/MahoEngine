#include <EntryPoint.h>
#include <Runtime/EngineBase.h>
#include "Platform/Display.h"
#include "Platform/Effects.h"
#include "UI/Controller.h"
#include "UI/Painter.h"
#include "Tests/Smoke.h"
#include <Core/HAL/Paths.h>

#include <chrono>
#include <cstdio>
#include <fstream>
#include <random>
#include <stdexcept>
#include <thread>

namespace Maho::Skirmish
{
namespace
{
using FClock = std::chrono::steady_clock;
std::string Read(const std::filesystem::path& Path)
{
    std::ifstream In(Path, std::ios::binary | std::ios::ate);
    if (!In || In.tellg() <= 0 || In.tellg() > std::streamoff(FDisplay::AtlasSide) * FDisplay::AtlasSide * 4)
        throw std::runtime_error("missing or invalid " + Path.filename().string());
    std::string Result(static_cast<std::size_t>(In.tellg()), '\0');
    In.seekg(0);
    if (!In.read(Result.data(), std::streamsize(Result.size()))) throw std::runtime_error("read failed");
    return Result;
}

void SaveFrame(const std::filesystem::path& File, const std::vector<std::uint8_t>& RGBA)
{
    if (RGBA.size() != 800 * 600 * 4) throw std::runtime_error("frame extent");
    std::ofstream Out(File, std::ios::binary);
    Out << "P6\n800 600\n255\n";
    std::vector<std::uint8_t> RGB;
    RGB.reserve(800 * 600 * 3);
    int Lit = 0;
    for (std::size_t I = 0; I < RGBA.size(); I += 4)
    {
        if (RGBA[I] + RGBA[I + 1] + RGBA[I + 2] > 70) ++Lit;
        RGB.insert(RGB.end(), RGBA.begin() + I, RGBA.begin() + I + 3);
    }
    if (Lit < 4000 || !Out.write(reinterpret_cast<const char*>(RGB.data()), std::streamsize(RGB.size())))
        throw std::runtime_error("empty or unwritable RDG readback");
}
} // namespace

class FSkirmishApp final : public FEngineBase
{
    std::filesystem::path Capture, Content;
    bool QuickStart = false;
    bool Verify = false, LongTest = false, ResizeTest = false;
    bool OnParseCommandLine(int Count, const char* const* Args) override
    {
        for (int I = 1; I < Count; ++I)
        {
            const std::string_view Flag = Args[I];
            if (Flag == "--content" && I + 1 < Count && Content.empty())
            {
                const std::string_view Dir = Args[++I];
                if (Dir.empty() || Dir.starts_with("--")) return false;
                Content = std::u8string(Dir.begin(), Dir.end());
            }
            else if (Flag == "--quick-start")
                QuickStart = true;
            else if (Flag == "--verify")
                Verify = true;
            else if (Flag == "--match-test")
                LongTest = true;
            else if (Flag == "--resize-test")
                ResizeTest = true;
            else if (Flag == "--capture" && I + 1 < Count)
            {
                const std::string_view Dir = Args[++I];
                if (Dir.empty()) return false;
                Capture = std::u8string(Dir.begin(), Dir.end());
            }
            else
                return false;
        }
        if (QuickStart) return !ResizeTest && !Verify && !LongTest && Capture.empty() && Content.empty();
        return !ResizeTest || (!Verify && !LongTest && Capture.empty());
    }
    int OnRun() override
    try
    {
        std::error_code Error;
        const auto Local = HAL::GetExecutablePath(Error).parent_path() / "Skirmish";
        if (Error) throw std::system_error(Error);
        const auto Script = Read(Local / "Commander.lua");
        const auto Root = Content.empty() ? Local : Content;
        if (QuickStart || (Content.empty() && !Verify && !LongTest && !ResizeTest && Capture.empty() &&
                           !std::filesystem::is_regular_file(Local / "rules.tsv")))
        {
            RunQuickStart(Script);
            std::puts("To run the graphical example, supply --content <packaged data directory>.");
            return 0;
        }
        if (!std::filesystem::is_regular_file(Root / "rules.tsv"))
            throw std::runtime_error("Missing rules.tsv. Use --quick-start or --content <packaged data directory>.");
        FCatalog Data(Root);
        int Failures = 0;
        FSupportFrames Support;
        if (LongTest)
        {
            // Independent scenarios must all run when one Web revision
            // changes several systems. A failed check always fails the build.
            const auto Scenario = [&](auto Test) {
                try
                {
                    Test();
                }
                catch (const std::exception& Ex)
                {
                    ++Failures;
                    std::fprintf(stderr, "Scenario failed: %s\n", Ex.what());
                }
                if (Data.LoadedMapIndex) Data.LoadMap(0);
            };
            Scenario([&] { VerifyMaps(Data, Script); });
            Scenario([&] { VerifyOpenings(Data, Root, Script); });
            Scenario([&] { VerifyReference(Data, Root); });
            Scenario([&] { VerifyForce(Data, Root); });
            Scenario([&] { VerifyCommandInput(Data); });
            Scenario([&] { VerifyFooter(Data); });
            Scenario([&] { VerifyBindings(Data); });
            Scenario([&] { VerifyRoutes(Data); });
            Scenario([&] { VerifySight(Data, Root); });
            Scenario([&] { VerifyDetection(Data, Root); });
            Scenario([&] { VerifyDeployment(Data, Root); });
            Scenario([&] { VerifySales(Data, Root); });
            Scenario([&] { VerifyHospital(Data, Root); });
            Scenario([&] { VerifyRecovery(Data, Root); });
            Scenario([&] { VerifyEmergency(Data); });
            Scenario([&] { VerifySupport(Data, Root, Support); });
            Scenario([&] { VerifyParasites(Data, Root, Support); });
            Scenario([&] { VerifyScore(Data, Root); });
            Scenario([&] { TestDeparture(Data, Root); });
            Scenario([&] { VerifyPlots(Data, Root); });
            Scenario([&] { VerifyCommander(Data, Root, Script); });
            Scenario([&] { VerifyAutoRepair(Data, Root, Script); });
            Scenario([&] { VerifyIntelligence(Data, Root, Script); });
            Scenario([&] { VerifyProductionQueue(Data, Root); });
            Scenario([&] { VerifyTraffic(Data); });
            Scenario([&] { VerifyOutcome(Data); });
            Scenario([&] { VerifySaves(Data, Script); });
            Scenario([&] { VerifyNavigation(Data, Script); });
            Scenario([&] { VerifyStorm(Data); });
            Scenario([&] { VerifyEconomy(Data); });
            Scenario([&] { VerifyTransport(Data); });
            Scenario([&] { VerifyInteraction(Data); });
        }
        FController Game(Data, Script);
        if (Verify || LongTest || !Capture.empty())
        {
            FSoundBank OfflineTest(Root, true);
        }
        if (Capture.empty() && (Verify || LongTest))
        {
            Smoke(Game, Data, {}, LongTest);
            return Failures ? 1 : 0;
        }
        FPainter Painter(Root);
        Game.PickPixel = [&](const FView& View, const FScreen& Screen) { return Painter.PickPixel(View, Screen); };
        auto Pixels = Read(Root / "atlas.rgba");
        const bool Offscreen = !Capture.empty();
        FDisplay Display(WorkerPool(), Offscreen ? 800 : 1120, Offscreen ? 600 : 840, "Maho | Classic RTS",
                         Offscreen, {reinterpret_cast<const std::uint8_t*>(Pixels.data()), Pixels.size()}, ResizeTest);
        if (!Offscreen) Game.ToggleFullscreen = [&] { return Display.ToggleFullscreen(); };
        std::string{}.swap(Pixels);
        std::uint64_t Number = 0;
        const auto RenderView = [&](const FView& View, const FScreen& Screen) {
            if ((Screen.Page == EPage::Battle || Screen.Page == EPage::Pause) &&
                !Display.SelectTerrain(Data.LoadedMapIndex))
            {
                const auto& Info = Data.Maps.at(Data.LoadedMapIndex);
                Display.AddTerrain(Data.LoadedMapIndex, Info.Width, Info.Height, Data.ReadTerrain(Data.LoadedMapIndex));
            }
            ++Number;
            if (TaskSystem().Advance(Number).Frame != Number) throw std::runtime_error("task frame mismatch");
            return Display.Present(TaskSystem(), Painter.Paint(Data, View, Screen));
        };
        const auto Render = [&]() { return RenderView(Game.View(), Game.Screen()); };
        if (Offscreen)
        {
            if (LongTest) VerifyPicking(Data, Script, Painter);
            std::filesystem::create_directories(Capture);
            for (const auto& [Name, View] : Support)
            {
                FScreen Screen;
                Screen.Page = EPage::Battle;
                Screen.Options.Country = View.Houses[0].Country;
                const auto& Link = View.Effects.front();
                const auto Center = Maho::Skirmish::Project(Data, Screen, Link.EndX, Link.EndY);
                Screen.CameraX = Center.X - 319;
                Screen.CameraY = Center.Y - 310;
                LayoutBattle(Data, View, Screen);
                if (!RenderView(View, Screen)) throw std::runtime_error("support frame not submitted");
                SaveFrame(Capture / (Name + ".ppm"), Display.Readback());
            }
            Smoke(
                Game, Data,
                [&](std::string_view Name) {
                    // Compare the full command strip against the Web HUD without a cursor covering the button.
                    if (Name.starts_with("footer-"))
                    {
                        auto Clean = Game.Screen();
                        Clean.CursorIcon = -1;
                        if (!RenderView(Game.View(), Clean)) throw std::runtime_error("footer frame not submitted");
                    }
                    else if (!Render()) throw std::runtime_error("frame not submitted");
                    const auto RGBA = Display.Readback();
                    VerifySockets(Name, RGBA);
                    SaveFrame(Capture / (std::string(Name) + ".ppm"), RGBA);
                },
                LongTest);
            return Failures ? 1 : 0;
        }
        if (ResizeTest)
        {
            VerifyResize(Game, Display, Render);
            return 0;
        }
        FSoundBank Audio(Root);
        Game.NewSeed = [] { return std::random_device{}(); };
        Game.ReadControls();
        FControls Controls = Game.Screen();
        Game.Sound = [&](std::string_view ID) { Audio.Play(ID); };
        auto Prev = FClock::now();
        double Budget = 0;
        while (!Game.Quit && Display.Poll())
        {
            const auto Now = FClock::now();
            const double Delta = std::chrono::duration<double>(Now - Prev).count();
            Game.Handle(Display.Input(), Delta);
            if (Controls != static_cast<const FControls&>(Game.Screen()))
            {
                Controls = Game.Screen();
                Game.WriteControls();
            }
            const bool Loading = Game.Screen().Page == EPage::Loading;
            Game.AdvanceUI(Delta);
            if (!Loading && Game.Screen().Page == EPage::Battle && Game.View().Winner < 0)
            {
                Budget += std::min(.13, Delta) * Game.Screen().TicksPerSecond();
                const int Steps = int(Budget);
                Budget -= Steps;
                if (Steps > 0) Game.Tick(Steps);
            }
            else
                Budget = 0;
            Prev = Now;
            if (!Game.Quit)
            {
                Audio.Update(Data, Game.Screen(), Game.View());
                Render();
            }
            std::this_thread::sleep_until(Now + std::chrono::milliseconds(16));
        }
        return 0;
    }
    catch (const std::exception& Ex)
    {
        std::fprintf(stderr, "Skirmish failed: %s\n", Ex.what());
        return 1;
    }
};
} // namespace Maho::Skirmish

MAHO_IMPLEMENT_ENGINE(::Maho::Skirmish::FSkirmishApp)
