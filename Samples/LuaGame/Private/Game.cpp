// Copyright (c) 2026 Maho Engine contributors.
#include "Game.h"

#include <Core/HAL/Paths.h>
#include <EntryPoint.h>
#include <Runtime/EngineBase.h>

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <stdexcept>

namespace Maho::LuaGame
{
FSession::FSession(std::string_view Source)
{
    if (!Scripts.Load(GetServiceRegistry(), Source, "Game.lua") || !Scripts.Install(Game)
        || !Game.Initialize({.WorldName = "LumenHop"}))
        throw std::runtime_error("initializing Lua world: " + std::string(Scripts.Error()));
}

const FScriptValue& FSession::Tick(double Seconds, std::string_view Press)
{
    // Input is retained between frames. In particular, zero-step frames must
    // not erase a press before the fixed-step feature gets a chance to run.
    if (Frame == 0 || !Press.empty())
    {
        if (!Press.empty()) ++Serial;
        if (!Scripts.SetInput(FScriptValue::MakeMap({
                {"serial", FScriptValue::MakeInt(Serial)}, {"action", FScriptValue::MakeString(Press)}})))
            throw std::runtime_error("setting input: " + std::string(Scripts.Error()));
    }
    if (Game.Tick({.FrameNumber = ++Frame, .DeltaTime = Seconds}) != EGameplayTickResult::Success)
        throw std::runtime_error("tick " + std::to_string(Frame) + ": " + std::string(Scripts.Error()));
    return Scripts.Output();
}

namespace
{
void Check(const FScriptValue& Snapshot, int Pond, int Phase, int Lights, int X = 0, int Y = 0)
{
    const auto Expect = [&](const char* Key, int Value)
    {
        const auto* Field = Snapshot.FindMapValue(Key);
        if (!Field || !Field->IsInt() || Field->AsInt() != Value)
            throw std::runtime_error(std::string("expected ") + Key + "=" + std::to_string(Value)
                + ", got " + (Field ? std::to_string(Field->AsInt(-1)) : "no value"));
    };
    Expect("pond", Pond);
    Expect("phase", Phase);
    Expect("left", Lights);
    if (X) Expect("x", X);
    if (Y) Expect("y", Y);
    const auto* List = Snapshot.FindMapValue("sprites");
    if (!List || !List->TryGetArray() || List->TryGetArray()->empty())
        throw std::runtime_error("empty draw snapshot");
}

void SmokeTest(FSession& Session)
{
    const auto Travel = [&](std::string_view Keys) -> const FScriptValue&
    {
        for (char Key : Keys)
        {
            constexpr std::string_view Names[]{"up", "down", "left", "right"};
            Session.Tick(0.1, Names[std::string_view("UDLR").find(Key)]);
            Session.Tick(0.1);
        }
        return Session.Tick(0);
    };
    Check(Session.Tick(0), 1, 0, 13, 1, 1);
    Check(Session.Tick(0, "start"), 1, 0, 13);
    Check(Session.Tick(0, "right"), 1, 0, 13); // Transition survives a later direction.
    Check(Session.Tick(0.1), 1, 1, 13);
    Check(Travel("UR"), 1, 1, 12, 2, 1);
    Check(Travel("L"), 1, 1, 12, 2, 1); // Cannot return to a sunken pad.
    Check(Session.Tick(0.1, "reset"), 1, 1, 13);
    Check(Travel("DRDL"), 1, 2, 9);
    Check(Session.Tick(0.1, "start"), 1, 1, 13);
    Check(Travel("RRRRDD"), 1, 1, 8, 5, 2); // The flag is still locked.
    Check(Session.Tick(0.1, "reset"), 1, 1, 13);
    Check(Travel("RRRRDLLLLDRRRR"), 1, 3, 0);
    Check(Session.Tick(0.1, "start"), 2, 1, 20);
    Check(Travel("DDRUURRRRDLDRDLLULDLL"), 2, 3, 0);
    Check(Session.Tick(0.1, "start"), 3, 1, 27);
    Check(Travel("RRRDLLLDRDLDRRRUURDRUUURDDDD"), 3, 4, 0);
    Check(Session.Tick(0.1, "start"), 1, 1, 13, 1, 1);
    std::puts("Lumen Hop passed: fixed input, sunken pad, dead end, retry, locked flag, three ponds, replay");
}
} // namespace

class FLuaGame final : public FEngineBase
{
    std::filesystem::path Script, Image;
    bool Smoke = false, WindowSmoke = false;

    bool OnParseCommandLine(int Count, const char* const* Args) override
    {
        for (int I = 1; I < Count; ++I)
        {
            const std::string_view Flag = Args[I];
            if (Flag == "--smoke") Smoke = true;
            else if (Flag == "--window-smoke") WindowSmoke = true;
            else if ((Flag == "--script" || Flag == "--capture") && I + 1 < Count)
            {
                const std::string_view Path = Args[++I];
                if (Path.empty()) return false;
                (Flag == "--script" ? Script : Image) = std::u8string(Path.begin(), Path.end());
            }
            else return false;
        }
        return int(Smoke) + int(WindowSmoke) + int(!Image.empty()) <= 1;
    }

    int OnRun() override try
    {
        if (Script.empty())
        {
            std::error_code Error;
            const auto Exe = HAL::GetExecutablePath(Error);
            if (Error || Exe.empty()) throw std::runtime_error("cannot locate executable");
            Script = Exe.parent_path() / "LuaGame" / "Game.lua";
        }
        std::ifstream File(Script, std::ios::binary);
        if (!File) throw std::runtime_error("cannot open Lua script");
        const std::string Source{std::istreambuf_iterator<char>(File), {}};
        if (File.bad() || Source.empty()) throw std::runtime_error("cannot read Lua script");

        // The render host unwinds before the gameplay world. The world in turn
        // detaches its script features before the VM and service lease go away.
        FSession Session(Source);
        if (Smoke) SmokeTest(Session);
        else if (!Image.empty()) Capture(Session, WorkerPool(), TaskSystem(), Image);
        else return Play(Session, WorkerPool(), TaskSystem(), WindowSmoke);
        return 0;
    }
    catch (const std::exception& Error)
    {
        std::fprintf(stderr, "Lumen Hop: %s\n", Error.what());
        return 1;
    }
};
} // namespace Maho::LuaGame

MAHO_IMPLEMENT_ENGINE(::Maho::LuaGame::FLuaGame)
