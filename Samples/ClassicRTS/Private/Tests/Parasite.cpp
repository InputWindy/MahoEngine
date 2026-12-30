#include "Gameplay/Battle.h"
#include "Gameplay/Session.h"
#include "Tests/Smoke.h"

#include <algorithm>
#include <cstdio>
#include <fstream>
#include <stdexcept>

namespace Maho::Skirmish
{
struct FParasiteScenario final : public IGameplayFeature
{
    struct FUnit { int Type{}, Team{}, X{}, Y{}, XP{}, HP{}; };
    struct FOrder { int Frame{}, Source{}, Target{}; std::string Action; };
    std::vector<FUnit> Units;
    std::vector<FOrder> Orders;
    std::vector<FCommand> Buffer;
    FBattleFeature B;
    FView Result;
    bool DeployHost{};
    std::vector<FActor> All;
    explicit FParasiteScenario(const FCatalog& Data) : B(Data, FOptions{}, Buffer) {}
    std::string_view GetName() const noexcept override { return "ParasiteScenario"; }
    bool RequiresFixedStep() const noexcept override { return true; }
    bool OnAttach(const FGameplayContext& Ctx) override
    {
        B.Registry = Ctx.Registry;
        B.World.Explored.assign(B.Data.Cells.size(), 1);
        for (auto& H : B.World.Houses) H.Cash = 10000;
        B.World.Houses[1].Country = 8;
        B.Random.Seed(1);
        for (const auto& U : Units)
        {
            auto& A = B.Get(B.Spawn(U.Team, U.Type, U.X, U.Y));
            A.Experience = U.XP;
            A.HP = U.HP;
        }
        B.Refresh();
        return true;
    }
    void OnFixedTick(const FGameplayTickContext& Ctx) override
    {
        if (!Ctx.SynchronizeAll()) return Ctx.Fail();
        auto& V = B.World;
        ++V.Frame;
        if (DeployHost) B.Execute({EAction::Deploy, 1, 2});
        std::erase_if(V.Effects, [](auto& E) { return ++E.Age >= (E.Duration ? E.Duration : 30); });
        for (const auto& O : Orders)
        {
            if (O.Frame != V.Frame) continue;
            auto& A = B.Get(O.Source);
            if (O.Action == "shield") A.Shield = O.Target - V.Frame;
            else if (O.Action == "mechanic") A.IFVMode = O.Target;
            else if (O.Action == "sell") B.Execute({EAction::Sell, A.Team, O.Source});
            else if (O.Action == "stop") B.Execute({EAction::Stop, A.Team, O.Source});
            else
            {
                const auto& T = B.Get(O.Target);
                B.Execute({EAction::Attack, A.Team, O.Source, 0, int(T.X), int(T.Y), O.Target});
            }
        }
        B.Refresh();
        B.StepActors();
        B.Refresh();
        B.Snapshot(Result);
        // The public view excludes riders, but the Web oracle keeps the
        // entire roster, including actors whose death occurred this tick.
        All.clear();
        for (const auto& [Id, Entity] : B.Live) All.push_back(B.Get(Id));
    }
    void OnDetach(const FGameplayContext& Ctx) noexcept override { B.OnDetach(Ctx); }

    void Check(std::istream& In, const std::string& Name, int Frame, FSupportFrames& Frames) const
    {
        const auto Error = [&](std::string Reason) {
            throw std::runtime_error("parasite " + Name + " frame " + std::to_string(Frame) + " " + Reason);
        };
        std::string Tag;
        int Time{};
        if (!(In >> Tag >> Time) || Tag != "tick" || Time != Frame || Time != Result.Frame || All.size() != Units.size())
            Error("clock or roster");
        std::size_t Attached{};
        for (const auto& A : All)
        {
            int HP{}, CD{}, Id{}, Host{}, Bite{}, X{}, Y{};
            if (!(In >> HP >> CD >> Id >> Host >> Bite >> X >> Y)) Error("malformed unit");
            const auto Compare = [&](double Actual, int Expected, const char* Key) {
                if (Actual != Expected)
                    Error("actor " + std::to_string(A.Serial) + " " + Key + " got " +
                          std::to_string(Actual) + " expected " + std::to_string(Expected));
            };
            Compare(A.HP, HP, "hp");
            if (!HP) continue;
            Compare(A.Cooldown, CD, "cooldown");
            Compare(A.Parasite, Id, "parasite");
            Compare(A.Riding, Host, "host");
            Compare(A.BiteAt, Bite, "biteAt");
            Compare(A.X, X, "x");
            Compare(A.Y, Y, "y");
            if (Host)
            {
                ++Attached;
                if (Actor(Result, A.Serial)) Error("attached actor selectable");
            }
        }
        std::size_t Waves{};
        int Cash0{}, Cash1{};
        if (!(In >> Waves >> Cash0 >> Cash1) || Waves != Result.Waves.size() || Attached != Result.Attached.size())
            Error("wave count or rider count");
        if (Cash0 != Result.Houses[0].Cash || Cash1 != Result.Houses[1].Cash) Error("cash");
        if (Name == "sale-queue" && Frame <= 3)
        {
            if (CanSell(B.Data, Result, All.at(0)) != (Frame < 3) ||
                CanSell(B.Data, Result, All.at(1)) != (Frame == 3)) Error("sell cursor while queuing");
        }
        const auto Heard = [&](std::string_view Cue) {
            return std::any_of(Result.Effects.begin(), Result.Effects.end(),
                               [&](const auto& E) { return E.Sound == Cue; });
        };
        if (Name == "sonic-rescue" && Frame == 2 && !Heard("DolphinAttack")) Error("sonic audio");
        if (Name == "drone-mechanic" && Frame == 2 && !Heard("IFVRepair")) Error("repair audio");
        const auto Capture = [&](const char* File, const char* Link) {
            auto& V = Frames[File];
            V = Result;
            auto It = std::find_if(V.Effects.begin(), V.Effects.end(), [&](const auto& E) { return E.Name == Link; });
            if (It == V.Effects.end()) Error("missing " + std::string(Link));
            std::iter_swap(It, V.Effects.begin());
        };
        if (Name == "sonic-rescue" && Frame == 14) Capture("31-wave", "wave");
        if (Name == "drone-mechanic" && Frame == 2) Capture("32-mend", "mend");
        if (Name == "sale-after-step" && Frame == 17)
        {
            Capture("33-sale", "income");
            auto& Fx = Frames.at("33-sale").Effects.front();
            if (Fx.Value != 1500 || !Heard("ubonus")) Error("vehicle sale feedback");
            Fx.EndX = Fx.X;
            Fx.EndY = Fx.Y;
        }
    }
};

void VerifyParasites(const FCatalog& Data, const std::filesystem::path& Content, FSupportFrames& Frames)
{
    std::ifstream In(Content / "parasite.tsv");
    std::set<std::string> Cases;
    int Ticks = 0, Events = 0, Samples = 0;
    std::string Tag, Name;
    while (In >> Tag)
    {
        int End{}, Count{}, Orders{};
        if (Tag != "case" || !(In >> Name >> End >> Count >> Orders) || !Cases.insert(Name).second ||
            Count <= 0 || Count > 64 || End <= 0 || End > 2000 || Orders < 0 || Orders > 128)
            throw std::runtime_error("parasite sample header");
        TGameplayFramework<ESpaceDimType::Space2D, FMatchTraits> Game;
        auto* Scenario = Game.AddFeature<FParasiteScenario>(Data);
        if (!Scenario) throw std::runtime_error("parasite scenario unavailable");
        for (int I = 0; I < Count; ++I)
        {
            std::string Id;
            auto& U = Scenario->Units.emplace_back();
            if (!(In >> Tag >> Id >> U.Team >> U.X >> U.Y >> U.XP >> U.HP) || Tag != "unit" ||
                !Data.Cell(U.X, U.Y) || U.Team < 0 || U.Team > 1)
                throw std::runtime_error("parasite unit " + Name);
            U.Type = int(&Data.Rule(Id) - Data.Rules.data());
        }
        for (int I = 0; I < Orders; ++I)
        {
            auto& O = Scenario->Orders.emplace_back();
            if (!(In >> Tag >> O.Frame >> O.Action >> O.Source >> O.Target) || Tag != "order" ||
                O.Source < 1 || O.Source > Count || O.Frame < 1 || O.Frame > End ||
                (O.Action == "attack" ? O.Target < 1 || O.Target > Count :
                 O.Action != "stop" && O.Action != "shield" && O.Action != "mechanic" && O.Action != "sell"))
                throw std::runtime_error("parasite order " + Name);
            ++Events;
        }
        if (!Game.Initialize({.WorldName = "Parasite"})) throw std::runtime_error("parasite init");
        for (int I = 1; I <= End; ++I)
        {
            if (Game.Tick({.FrameNumber = std::uint64_t(I), .DeltaTime = FMatchTraits::DefaultFixedDt}) !=
                EGameplayTickResult::Success) throw std::runtime_error("parasite tick");
            Scenario->Check(In, Name, I, Frames);
            ++Ticks;
            Samples += Count;
        }
        if (Name == "drone-bite")
        {
            Scenario->DeployHost = true;
            if (Game.Tick({.FrameNumber = std::uint64_t(End + 1), .DeltaTime = FMatchTraits::DefaultFixedDt}) !=
                EGameplayTickResult::Success) throw std::runtime_error("infested MCV deployment tick");
            const auto& Scene = Scenario->Result;
            const auto* Yard = Actor(Scene, 2);
            if (!Yard || !Data.Rules[Yard->Type].Building || Yard->Parasite || Yard->BiteAt ||
                Scene.Attached.size() != 1 || Actor(Scene, 1))
                throw std::runtime_error("infested MCV replacement");
        }
    }
    if (!In.eof() || Cases.size() != 33 || Ticks != 1009 || Events != 66 || Samples != 2553 ||
        !Frames.contains("31-wave") || !Frames.contains("32-mend") || !Frames.contains("33-sale"))
        throw std::runtime_error("parasite coverage");
    std::printf("PASS parasite: %zu Web cases, %d events, %d frames, %d unit samples incl. service, sale and sonic release.\n",
                Cases.size(), Events, Ticks, Samples);
}
} // namespace Maho::Skirmish
