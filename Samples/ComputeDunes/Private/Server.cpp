// Copyright (c) 2026 Maho Engine contributors.
#include "Arguments.h"
#include <ComputeDunes/Load.h>
#include <ComputeDunes/Runtime.h>
#include <ComputeGraph/Timeline.h>
#include <EntryPoint.h>
#include <Runtime/EngineBase.h>

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string_view>
#include <utility>

namespace
{
using namespace Maho;
using namespace Maho::ComputeDunes;

namespace Fs=std::filesystem;

Fs::path LocalPath(std::string_view Text)
{
    return Fs::absolute(std::u8string(Text.begin(),Text.end()));
}

bool Query(Compute::TSample<FField> Initial, FPoint Point)
{
    FCell Before;
    if (!Initial.Value || !SampleAt(*Initial.Value, Point.X, Point.Y, Before)) return false;
    Compute::FGraph Plan;
    const auto Previous = Plan.Input<FField>("Dunes.Previous");
    const auto Forcing = Plan.Input<FForcing>("Dunes.Forcing");
    const auto Position = Plan.Input<FPoint>("Dunes.Position");
    const auto Next = Plan.Add<FField>("Dunes.Transport", {Previous, Forcing}, [](Compute::FContext& C)
    {
        FField Out;
        return Advance(C.Read<FField>(0), C.Read<FForcing>(1), Out) && C.Write(std::move(Out));
    }, 1, Compute::EPolicy::Evolution);
    const auto Probe = Plan.Add<FCell>("Dunes.Probe", {Next, Position}, [](Compute::FContext& C)
    {
        const auto& P = C.Read<FPoint>(1);
        FCell Cell;
        return SampleAt(C.Read<FField>(0), P.X, P.Y, Cell) && C.Write(Cell);
    });
    Compute::TTimeline<FField> World;
    std::string Error;
    if (!Plan.Compile(Error, {.Recording = false}) || !World.Reset(Initial)) return false;
    auto Run = World.Begin(Plan, Previous);
    if (!Run.BindSample<FForcing>(Forcing, {std::make_shared<const FForcing>(FirstStep()), 1, 1}, {1, 0})
        || !Run.Bind(Position, 1, Point)
        || !Run.Request({Probe, 0, Compute::FSampleTime{1, 0}, Compute::EDeadline::Host})
        || !Run.Execute() || Run.ActualStep(Probe) != 1) return false;
    const auto Cell = Run.Get<FCell>(Probe);
    const auto Executed = Run.Stats().Executed;
    // Runtime sequence numbers belong to this timeline, never to the source asset.
    const auto Version = Initial.Version == 1 ? 2u : 1u;
    if (!Cell || !World.Stage(std::move(Run), Next, Version) || !World.Confirm(1)) return false;
    std::printf("dunes version=%016llx initial=%.8f wet=%.8f step=%llu height=%.8f wet_after=%.8f executed=%zu\n",
        static_cast<unsigned long long>(Initial.Version), Before.Height, Before.Wetness,
        static_cast<unsigned long long>(World.Current().Step), Cell->Height, Cell->Wetness, Executed);
    return true;
}

// The host owns one timeline across commands. EOF stops the session.
// Every accepted command is observable before the next command is read.
bool Command(FDuneRuntime& World,std::string_view Line)
{
    const auto Token=[&]()
    {
        constexpr auto Space=" \t\r";
        const auto Begin=Line.find_first_not_of(Space);
        if (Begin==Line.npos) return std::string_view{};
        Line.remove_prefix(Begin);
        const auto Word=Line.substr(0,Line.find_first_of(Space));
        Line.remove_prefix(Word.size());
        return Word;
    };
    const auto Read=[&](auto& Value)
    {
        const auto Word=Token();
        return !Word.empty() && Number(Word,Value);
    };
    const auto Name=Token();
    if (Name=="probe")
    {
        std::size_t Count{};
        if (!Read(Count) || !Count || Count>MaxProbes) return false;
        std::array<FPoint,MaxProbes> Points{};
        std::array<FCell,MaxProbes> Cells{};
        for (std::size_t I=0; I<Count; ++I)
            if (!Read(Points[I].X) || !Read(Points[I].Y)) return false;
        if (!Token().empty() || !World.Query(std::span(Points).first(Count),std::span(Cells).first(Count))) return false;
        std::printf("samples step=%llu count=%zu",static_cast<unsigned long long>(World.Current()->Step),Count);
        for (std::size_t I=0; I<Count; ++I)
            std::printf(" height=%.8f wet=%.8f",Cells[I].Height,Cells[I].Wetness);
        std::puts("");
        return true;
    }
    if (Name=="tick")
    {
        std::uint64_t Step{};
        std::size_t Count{};
        FForcing F;
        if (!Read(Step) || !Read(F.Wind) || !Read(F.Rain) || !Read(Count) || Count>MaxPrints) return false;
        F.Prints.resize(Count);
        for (auto& P:F.Prints)
            if (!Read(P.X) || !Read(P.Y) || !Read(P.Depth)) return false;
        if (!Token().empty() || !World.Confirm(World.Prepare(Step,F))) return false;
    }
    else if (Name=="walk")
    {
        std::uint32_t N{};
        if (!Read(N) || !Token().empty() || !N || N>4096 || World.Current()->Step>UINT64_MAX-N) return false;
        for (std::uint32_t I=0; I<N; ++I)
        {
            const auto Step=World.Current()->Step+1;
            if (!World.Confirm(World.Prepare(Step,WalkStep(Step)))) return false;
        }
    }
    else return false;
    std::printf("accepted step=%llu retained=%zu\n",static_cast<unsigned long long>(World.Current()->Step),
                World.History().Inputs.size());
    return true;
}

bool Serve(FRecipe Recipe,FDuneRuntime::FSnapshot Initial,const Fs::path& Resume,const Fs::path& Save)
{
    FDuneRuntime World;
    if (!World.Reset(Recipe,std::move(Initial))) return false;
    std::error_code Error;
    if (!Resume.empty())
    {
        const auto Size=Fs::file_size(Resume,Error);
        if (Error || !Size || Size>MaxCheckpointBytes) return false;
        std::ifstream File(Resume,std::ios::binary);
        std::vector<std::byte> Bytes(static_cast<std::size_t>(Size));
        if (!File.read(reinterpret_cast<char*>(Bytes.data()),static_cast<std::streamsize>(Size)) ||
            File.peek()!=std::char_traits<char>::eof() || !World.Restore(Recipe,Bytes)) return false;
    }
    std::printf("ready step=%llu\n",static_cast<unsigned long long>(World.Current()->Step));
    std::fflush(stdout);
    char Line[4096];
    while (std::cin.getline(Line,sizeof Line))
    {
        // gcount includes the delimiter except for an unterminated last line.
        const auto Length=static_cast<std::size_t>(std::cin.gcount()-(std::cin.eof() ? 0:1));
        if (!Command(World,{Line,Length})) return false;
        std::fflush(stdout);
    }
    if (!std::cin.eof() || std::cin.bad()) return false;
    if (Save.empty()) return true;
    std::vector<std::byte> Bytes;
    if (Fs::exists(Save,Error) || Error || !World.Save(Bytes)) return false;
    std::ofstream File(Save,std::ios::binary);
    File.write(reinterpret_cast<const char*>(Bytes.data()),static_cast<std::streamsize>(Bytes.size()));
    File.close();
    if (!File.good()) return false;
    std::printf("saved bytes=%zu\n",Bytes.size());
    return true;
}

class FServer final : public FEngineBase
{
    std::filesystem::path Path;
    FRecipe Recipe;
    FPoint Point{8.f,8.f};
    bool Stream{};
    Fs::path Resume,Save;

    bool OnParseCommandLine(int Count, const char* const* Args) override
    {
        Stream=(Count==5 || Count==7) && std::string_view(Args[4])=="--stream";
        if ((!Stream && Count != 4 && Count != 6) || !ParseRecipe(Args, Recipe)
            || (Count == 6 && (!Number(Args[4], Point.X) || !Number(Args[5], Point.Y))))
        {
            std::fprintf(stderr, "Usage: ComputeDunesServer <Dunes.masset> <crest-x> <wet-percent> "
                                 "[x y | --stream [resume-or-dash save-or-dash]]\n");
            return false;
        }
        Path=LocalPath(Args[1]);
        if (Stream && Count==7)
        {
            if (std::string_view(Args[5])!="-") Resume=LocalPath(Args[5]);
            if (std::string_view(Args[6])!="-") Save=LocalPath(Args[6]);
        }
        return Path.filename() == "Dunes.masset";
    }

    int OnRun() override
    {
        const auto Initial = LoadInitial(Path, Recipe);
        if (!Initial.Value)
        {
            std::fprintf(stderr, "Dune initial state missing, corrupt or incompatible\n");
            return 1;
        }
        if (!(Stream ? Serve(Recipe,Initial.Value,Resume,Save) : Query(Initial,Point)))
        {
            std::fprintf(stderr, "Dune probe or simulation rejected\n");
            return 1;
        }
        return 0;
    }
};
}
MAHO_IMPLEMENT_ENGINE(FServer)
