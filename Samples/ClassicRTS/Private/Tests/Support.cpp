#include "Gameplay/Battle.h"
#include "Gameplay/Session.h"
#include "Tests/Smoke.h"

#include <algorithm>
#include <cstdio>
#include <fstream>
#include <stdexcept>

namespace Maho::Skirmish
{
// Equivalent to the isolated Web combat samples. Use Maho's registry and
// the real order and combat paths, without advancing a lobby or economy.
struct FSupportScenario final : public IGameplayFeature
{
    struct FUnit
    {
        int Type{}, Team{}, X{}, Y{}, XP{};
    };
    struct FOrder
    {
        int Frame{}, Source{}, Target{};
        std::string Action;
    };
    std::vector<FUnit> Units;
    std::vector<FOrder> Orders;
    std::vector<FCommand> Buffer;
    FBattleFeature B;
    explicit FSupportScenario(const FCatalog& Data) : B(Data, FOptions{}, Buffer) {}
    std::string_view GetName() const noexcept override { return "SupportScenario"; }
    bool RequiresFixedStep() const noexcept override { return true; }
    bool OnAttach(const FGameplayContext& Ctx) override
    {
        B.Registry = Ctx.Registry;
        B.World.Explored.assign(B.Data.Cells.size(), 1);
        for (auto& H : B.World.Houses) H.Cash = 10000;
        B.World.Houses[1].Country = 8;
        B.Random.Seed(1);
        for (const auto& U : Units)
            B.Get(B.Spawn(U.Team, U.Type, U.X, U.Y)).Experience = U.XP;
        B.Refresh();
        return true;
    }
    void OnFixedTick(const FGameplayTickContext& Ctx) override
    {
        if (!Ctx.SynchronizeAll()) return Ctx.Fail();
        auto& V = B.World;
        ++V.Frame;
        std::erase_if(V.Effects, [](auto& E) { return ++E.Age >= (E.Duration ? E.Duration : 30); });
        for (const auto& O : Orders)
        {
            if (O.Frame != V.Frame) continue;
            if (O.Action == "kill") B.Get(O.Source).HP = 0;
            else if (O.Action == "outage") V.Houses[0].OutageUntil = O.Target;
            else if (O.Action == "stop") B.Execute({EAction::Stop, 0, O.Source});
            else
            {
                const auto& A = B.Get(O.Target);
                B.Execute({EAction::Attack, 0, O.Source, 0, int(A.X), int(A.Y), O.Target});
            }
        }
        if (V.Houses[0].OutageUntil <= V.Frame) V.Houses[0].OutageUntil = 0;
        B.Refresh();
        B.StepActors();
        B.Refresh();
    }
    void OnDetach(const FGameplayContext& Ctx) noexcept override { B.OnDetach(Ctx); }

    void Check(std::istream& In, const std::string& Name, int Frame, std::array<int, 3>& Shots,
               FSupportFrames& Frames) const
    {
        const auto Error = [&](std::string Reason) {
            throw std::runtime_error("support " + Name + " frame " + std::to_string(Frame) + " " + Reason);
        };
        int Time{};
        std::string Tag;
        if (!(In >> Tag >> Time) || Tag != "tick" || Time != Frame || Time != B.World.Frame)
            Error("invalid clock");
        for (const auto& A : B.World.Actors)
        {
            const auto Compare = [&](int Value, const char* Key) {
                int Expected{};
                if (!(In >> Expected) || Value != Expected)
                    Error("actor " + std::to_string(A.Serial) + " " + Key + " got " +
                          std::to_string(Value) + " expected " + std::to_string(Expected));
            };
            Compare(A.HP, "HP");
            Compare(A.Cooldown, "cooldown");
            Compare(A.Overpowered, "overpowered");
            Compare(A.Prism.Left, "timer");
            Compare(A.Prism.Providers, "providers");
            Compare(A.Prism.Active ? (A.Prism.Relay ? 2 : 1) : 0, "role");
        }
        int Count{};
        if (!(In >> Count) || Count != int(B.Impacts.size())) Error("shot count");
        for (const auto& Hit : B.Impacts)
        {
            int From{}, To{}, Depth{}, Damage{};
            if (!(In >> From >> To >> Depth >> Damage) || Hit.Source != From || Hit.Target != To ||
                Hit.Depth != Depth || Hit.Damage != Damage || Hit.Due != Frame + 1)
                Error("shot " + std::to_string(Hit.Source) + " -> " + std::to_string(Hit.Target) +
                      " damage " + std::to_string(Hit.Damage) + " expected " + std::to_string(Damage));
            ++Shots.at(Hit.Depth);
        }
        const auto Capture = [&](const char* File, const char* Link) {
            auto& V = Frames[File];
            V = B.World;
            const auto It = std::find_if(V.Effects.begin(), V.Effects.end(),
                                         [&](const FEffect& E) { return E.Name == Link; });
            if (It == V.Effects.end()) Error("missing " + std::string(Link) + " link");
            std::iter_swap(It, V.Effects.begin());
            const auto Heard = [&](std::string_view Cue) {
                return std::any_of(V.Effects.begin(), V.Effects.end(), [&](const auto& E) { return E.Sound == Cue; });
            };
            if (Name == "tesla-power-two" && (!Heard("TeslaTroopRechargeCoil") || !Heard("TeslaCoilSuper")))
                Error("missing coil audio");
            if (Name == "prism-cap" && !Heard("PrismTowerAttack")) Error("missing prism audio");
            for (const auto& A : V.Actors)
                if (A.Prism.Relay && A.Cooldown) Error("relay already on cooldown");
        };
        if (Name == "tesla-power-two" && Frame == 2) Capture("28-charge", "charge");
        if (Name == "prism-cap" && Frame == 37) Capture("29-support", "support");
        if (Name == "elite-ring" && Frame == 3) Capture("30-split", "split");
    }
};

void VerifySupport(const FCatalog& Data, const std::filesystem::path& Content, FSupportFrames& Frames)
{
    std::ifstream In(Content / "support.tsv");
    std::set<std::string> Cases;
    std::array<int, 3> Shots{};
    int Ticks = 0, Events = 0;
    std::string Tag, Name;
    while (In >> Tag)
    {
        int End{}, Count{}, Orders{};
        if (Tag != "case" || !(In >> Name >> End >> Count >> Orders) || !Cases.insert(Name).second ||
            Count <= 0 || Count > 64 || End <= 0 || End > 2000 || Orders < 0 || Orders > 128)
            throw std::runtime_error("support sample header");
        TGameplayFramework<ESpaceDimType::Space2D, FMatchTraits> Game;
        auto* Scenario = Game.AddFeature<FSupportScenario>(Data);
        if (!Scenario) throw std::runtime_error("support scenario unavailable");
        for (int I = 0; I < Count; ++I)
        {
            std::string Id;
            auto& U = Scenario->Units.emplace_back();
            if (!(In >> Tag >> Id >> U.Team >> U.X >> U.Y >> U.XP) || Tag != "unit" ||
                !Data.Cell(U.X, U.Y) || U.Team < 0 || U.Team > 1)
                throw std::runtime_error("support unit " + Name);
            U.Type = int(&Data.Rule(Id) - Data.Rules.data());
        }
        for (int I = 0; I < Orders; ++I)
        {
            auto& O = Scenario->Orders.emplace_back();
            if (!(In >> Tag >> O.Frame >> O.Action >> O.Source >> O.Target) || Tag != "order" ||
                (O.Action != "attack" && O.Action != "charge" && O.Action != "kill" &&
                 O.Action != "stop" && O.Action != "outage"))
                throw std::runtime_error("support order " + Name);
            ++Events;
        }
        if (!Game.Initialize({.WorldName = "Support"})) throw std::runtime_error("support init");
        for (int I = 1; I <= End; ++I)
        {
            if (Game.Tick({.FrameNumber = std::uint64_t(I), .DeltaTime = FMatchTraits::DefaultFixedDt}) !=
                EGameplayTickResult::Success) throw std::runtime_error("support tick");
            Scenario->Check(In, Name, I, Shots, Frames);
            ++Ticks;
        }
    }
    if (!In.eof() || Cases.size() != 45 || Frames.size() != 3 || Ticks != 1653 || Events != 81 ||
        Shots != std::array{48, 32, 49}) throw std::runtime_error("support coverage");
    std::printf("PASS support: %zu Web cases, %d events, %d frames, %d primary + %d first + %d second beams.\n",
                Cases.size(), Events, Ticks, Shots[0], Shots[1], Shots[2]);
}
} // namespace Maho::Skirmish
