#include "Gameplay/Battle.h"
#include "Gameplay/Scoring.h"
#include "Gameplay/Session.h"
#include "Tests/Smoke.h"

#include <cstdio>
#include <fstream>
#include <set>
#include <stdexcept>

namespace Maho::Skirmish
{
struct FScoreScenario final : public IGameplayFeature
{
    struct FUnit { int Type{}, Team{}, X{}, Y{}; };
    struct FOrder { int Frame{}, Target{}; std::string Op; };
    std::vector<FUnit> Units;
    std::vector<FOrder> Orders;
    std::vector<FCommand> Buffer;
    FBattleFeature B;
    unsigned Seed{};
    bool AcceptedAsExpected{true};
    bool Transactions{};
    int Miner{}, Shooter{}, Infantry{}, Armor{};

    explicit FScoreScenario(const FCatalog& Data) : B(Data, FOptions{.Country = 0, .Enemy = 8, .Units = 0, .Crates = false}, Buffer) {}
    std::string_view GetName() const noexcept override { return "ScoreScenario"; }
    bool RequiresFixedStep() const noexcept override { return true; }
    bool OnAttach(const FGameplayContext& Ctx) override
    {
        B.Registry = Ctx.Registry;
        B.World.Explored.assign(B.Data.Cells.size(), 1);
        B.Random.Seed(Seed);
        B.World.Houses[0].Country = B.Options.Country;
        B.World.Houses[1].Country = B.Options.Enemy;
        for (const auto& U : Units) B.Spawn(U.Team, U.Type, U.X, U.Y);
        if (Transactions)
        {
            B.Spawn(0, B.Index("GAREFN"), 32, 57);
            B.Spawn(0, B.Index("GAOREP"), 37, 57);
            Miner = B.Spawn(0, B.Index("HARV"), 30, 57);
            Shooter = B.Spawn(0, B.Index("MTNK"), 28, 57);
            Infantry = B.Spawn(1, B.Index("E2"), 28, 58);
            Armor = B.Spawn(1, B.Index("HTNK"), 28, 59);
            B.Get(Miner).Cargo = 12;
            B.Get(Miner).CargoValue = 425;
            for (int Id : {Infantry, Armor})
            {
                auto& A = B.Get(Id);
                A.HP = 1;
                A.Experience = double(B.Type(A).Cost) * B.Data.VeteranRatio * B.Data.VeteranCap;
            }
        }
        B.Refresh();
        if (Transactions)
        {
            B.Recount(0);
            B.World.Houses[0].Capacity = 1000;
        }
        return true;
    }

    void OnFixedTick(const FGameplayTickContext& Ctx) override
    {
        if (!Ctx.SynchronizeAll()) return Ctx.Fail();
        auto& V = B.World;
        ++V.Frame;
        if (Transactions)
        {
            // Only the first bin can be delivered on arrival. Run the real
            // miner wait and return path before checking the second payment.
            B.Collect(Miner);
            if (V.Frame == 1 || V.Frame == 2)
            {
                const auto* Weapon = B.Data.Weapon(B.Type(B.Get(Shooter)).Primary);
                if (!Weapon) return Ctx.Fail();
                const int Target = V.Frame == 1 ? Infantry : Armor;
                B.ApplyDamage(Target, 0, Shooter, *Weapon, 200);
                B.ApplyDamage(Target, 0, Shooter, *Weapon, 200);
            }
            B.RemoveDead();
            B.Refresh();
            return;
        }
        for (const auto& O : Orders)
        {
            if (O.Frame != V.Frame) continue;
            if (O.Op == "remove")
            {
                // The Web fixture removes actors directly, without combat credit.
                if (B.Live.contains(O.Target)) B.Get(O.Target).HP = 0;
            }
            else if (O.Op == "surrender")
            {
                const bool Expected = B.PendingSurrender || SurrenderAvailable(V);
                B.Execute({EAction::Surrender});
                if (B.PendingSurrender != Expected) AcceptedAsExpected = false;
            }
            // Cancel dismisses a menu, so no gameplay command is emitted.
        }
        B.RemoveDead();
        B.Refresh();
        B.CheckOutcome();
        if (B.PendingSurrender) AcceptedAsExpected = false;
    }

    void OnDetach(const FGameplayContext& Ctx) noexcept override { B.OnDetach(Ctx); }
    const FView& View() const { return B.World; }
    void Configure(bool Fast) { B.Options.Fast = Fast; }

    int VictimRank(const FRule& Rule, int XP) const
    {
        FActor A;
        A.Type = int(&Rule - B.Data.Rules.data());
        A.Experience = XP;
        return B.Rank(A);
    }
};

namespace
{
struct FScoreSample
{
    std::istream& In;
    std::string Name;

    void Check(bool Pass, const std::string& Field) const
    {
        if (!Pass || !In) throw std::runtime_error("score " + Name + ": " + Field);
    }
    void Compare(std::int64_t Got, std::int64_t Expected, const std::string& Field) const
    {
        if (Got != Expected)
            Check(false, Field + " got " + std::to_string(Got) + " expected " + std::to_string(Expected));
    }

    void Ore(const FCatalog& Data) const
    {
        FHouse H;
        FActor Miner;
        int Level{}, Team{}, Paid{}, Points{}, Left{}, Value{};
        bool Powered{};
        In >> Level >> Team >> Powered >> H.Purifiers >> Miner.Cargo >> Miner.CargoValue >> Paid >> Points >>
            Left >> Value;
        Check(Level >= 1 && Level <= 3 && (Team == 0 || Team == 1), "deposit");
        H.Capacity = int(Powered);
        H.Drain = 1;
        H.Cash = 175;
        H.Income = 23;
        H.OrePoints = 7;
        Miner.Team = Team;
        Compare(DepositOre(Data, H, Miner, Team, Level), Paid, "deposit amount");
        Compare(H.Cash, 175 + Paid, "cash");
        Compare(H.Income, 23 + Paid, "income");
        Compare(H.OrePoints, 7 + Points, "ore points");
        Compare(Miner.Cargo, Left, "cargo");
        Compare(Miner.CargoValue, Value, "cargo value");
    }

    int Score(const FCatalog& Data) const
    {
        unsigned Seed{};
        int Win{}, Count{}, Events{};
        FView V;
        In >> Seed >> V.Frame >> Win >> Count >> Events;
        Check(Count == 2 && Events >= 0 && Events <= 512, "score header");
        V.Winner = 1 - Win;
        std::string Tag;
        for (int I = 0; I < Count; ++I)
        {
            int Team{};
            bool Out{};
            auto& H = V.Houses[I];
            In >> Tag >> Team >> Out >> H.KillPoints >> H.OrePoints;
            Check(Tag == "init" && Team == I, "initial points");
            H.DefeatFrame = int(Out);
        }
        const FScoreScenario Native(Data);
        for (int I = 0; I < Events; ++I)
        {
            std::string Op, Id;
            int Source{}, Victim{}, XP{};
            In >> Tag >> Op >> Source >> Victim >> Id >> XP;
            Check(Tag == "event" && Source >= -1 && Source < Count && Victim >= -1 && Victim < Count, "event");
            if (Op == "build")
            {
                Check(Source >= 0, "builder");
                CreditBuild(V.Houses[Source]);
                continue;
            }
            const auto& Rule = Data.Rule(Id);
            if (Op == "capture") CreditCapture(V, Source, Victim, Rule);
            else
            {
                Check(Op == "kill", "kill");
                if (Victim >= 0) CreditLoss(V.Houses[Victim], Rule);
                CreditKill(V, Source, Victim, Rule, Native.VictimRank(Rule, XP));
            }
        }
        FScenarioRandom Random;
        Random.Seed(Seed);
        TallyScores(V, Random);
        for (int Team : ScoreOrder(V))
        {
            int Expected{}, Kills{}, Losses{}, Built{}, KillPoints{}, OrePoints{}, Total{};
            In >> Tag >> Expected >> Kills >> Losses >> Built >> KillPoints >> OrePoints >> Total;
            Check(Tag == "rank" && Team == Expected, "rank");
            const auto& H = V.Houses.at(Team);
            Compare(H.Kills, Kills, "kills");
            Compare(H.Losses, Losses, "losses");
            Compare(H.Constructed, Built, "constructed");
            Compare(H.KillPoints, KillPoints, "kill points");
            Compare(H.OrePoints, OrePoints, "ore points");
            Compare(H.Score, Total, "score");
        }
        std::string Duration;
        int Result{}, Next{};
        In >> Tag >> Result >> Duration >> Next;
        Check(Tag == "end" && Result == Win && Duration == MatchDuration(V.Frame), "duration");
        Compare(Random.Draw(1000000), Next, "next random value");
        return Events;
    }

    int Match(const FCatalog& Data, int& Actions) const
    {
        TGameplayFramework<ESpaceDimType::Space2D, FMatchTraits> Game;
        auto* Scenario = Game.AddFeature<FScoreScenario>(Data);
        Check(Scenario != nullptr, "missing feature");
        bool Fast{};
        int Count{}, Units{}, Orders{}, Limit{};
        In >> Scenario->Seed >> Fast >> Count >> Units >> Orders >> Limit;
        Check(Count == 2 && Units >= 0 && Units <= 64 && Orders >= 0 && Orders <= 64 &&
                  Limit >= 1 && Limit <= 4096, "match header");
        Scenario->Configure(Fast);
        Actions += Orders;
        std::string Tag;
        for (int I = 0; I < Units; ++I)
        {
            std::string Id;
            auto& U = Scenario->Units.emplace_back();
            In >> Tag >> Id >> U.Team >> U.X >> U.Y;
            Check(Tag == "unit" && U.Team >= -1 && U.Team < Count && Data.Cell(U.X, U.Y), "unit");
            U.Type = int(&Data.Rule(Id) - Data.Rules.data());
        }
        for (int I = 0; I < Orders; ++I)
        {
            auto& O = Scenario->Orders.emplace_back();
            In >> Tag >> O.Frame >> O.Op >> O.Target;
            Check(Tag == "order" && O.Frame >= 1 && O.Frame <= Limit &&
                      (O.Op == "remove" ? O.Target >= 1 && O.Target <= Units :
                       (O.Op == "surrender" || O.Op == "cancel") && O.Target == 0), "order");
        }
        int Final{}, Win{}, Verdict{}, Until{};
        In >> Tag >> Final >> Win >> Verdict >> Until;
        Check(Tag == "result" && Final > 0 && Final <= Limit && Win >= -1 && Win <= 1, "result");
        std::array<int, 2> Defeat{}, Losses{}, Scores{};
        for (int I = 0; I < Count; ++I)
        {
            int Team{};
            In >> Tag >> Team >> Defeat[I] >> Losses[I] >> Scores[I];
            Check(Tag == "side" && Team == I, "side");
        }
        Check(Game.Initialize({.WorldName = "Score"}), "init");
        const auto& V = Scenario->View();
        Check(SurrenderAvailable(V), "surrender at start");
        for (int Frame = 1; Frame <= Final; ++Frame)
        {
            Check(Game.Tick({.FrameNumber = std::uint64_t(Frame), .DeltaTime = FMatchTraits::DefaultFixedDt}) ==
                      EGameplayTickResult::Success, "tick");
            Compare(V.Frame, Frame, "frame");
            Check(Scenario->AcceptedAsExpected, "surrender command");
            Compare(V.Winner, Frame == Final && Win >= 0 ? 1 - Win : -1, "winner");
            bool CanSurrender = true;
            for (int Team = 0; Team < Count; ++Team)
            {
                const auto& H = V.Houses[Team];
                const bool Out = Defeat[Team] && Defeat[Team] <= Frame;
                Compare(H.DefeatFrame, Out ? Defeat[Team] : 0, "defeat frame");
                Compare(H.Losses, Out ? Losses[Team] : 0, "defeat losses");
                Compare(H.Kills, 0, "uncredited removal");
                CanSurrender &= !Out;
            }
            Check(SurrenderAvailable(V) == CanSurrender, "surrender availability");
        }
        const int At = V.Houses[0].DefeatFrame ? V.Houses[0].DefeatFrame : V.Houses[1].DefeatFrame;
        Compare(At, Verdict, "verdict");
        Compare(At ? At + Data.SavourDelay : 0, Until, "deadline");
        for (int Team = 0; Team < Count; ++Team) Compare(V.Houses[Team].Score, Scores[Team], "match score");
        return Final;
    }
};
} // namespace

void VerifyScore(const FCatalog& Data, const std::filesystem::path& Content)
{
    std::ifstream In(Content / "score.tsv");
    std::set<std::string> Names;
    int Scores{}, Matches{}, Ticks{}, Deposits{}, Credits{}, Actions{};
    std::string Kind;
    while (In >> Kind)
    {
        FScoreSample S{In, {}};
        In >> S.Name;
        S.Check(Names.insert(Kind + "/" + S.Name).second, "duplicate case");
        if (Kind == "ore")
        {
            S.Ore(Data);
            ++Deposits;
        }
        else if (Kind == "score")
        {
            Credits += S.Score(Data);
            ++Scores;
        }
        else
        {
            S.Check(Kind == "match", "unknown case");
            Ticks += S.Match(Data, Actions);
            ++Matches;
        }
    }
    if (!In.eof() || Scores != 17 || Credits != 25 || Matches != 14 || Actions != 17 || Ticks != 1194 || Deposits != 19)
        throw std::runtime_error("score coverage");
    std::printf("PASS score: %d Web tallies, %d ore deposits, %d matches, %d ticks including surrender and defeat.\n",
                Scores, Deposits, Matches, Ticks);
    TGameplayFramework<ESpaceDimType::Space2D, FMatchTraits> Game;
    auto* Scenario = Game.AddFeature<FScoreScenario>(Data);
    if (!Scenario) throw std::runtime_error("score transaction feature");
    Scenario->Transactions = true;
    if (!Game.Initialize({.WorldName = "ScoreTransactions"})) throw std::runtime_error("score transaction setup");
    for (int Frame = 1; Frame <= 16; ++Frame)
    {
        if (Game.Tick({.FrameNumber = std::uint64_t(Frame), .DeltaTime = FMatchTraits::DefaultFixedDt}) !=
            EGameplayTickResult::Success) throw std::runtime_error("score transaction tick");
        const auto& View = Scenario->View();
        const auto& H = View.Houses[0];
        const auto* Harvester = Actor(View, Scenario->Miner);
        const auto* Shooter = Actor(View, Scenario->Shooter);
        const bool Mixed = Frame < 16;
        if (!Harvester || H.Purifiers != 1 || H.Cash != (Mixed ? 218 : 530) || H.Cash != H.Income ||
            H.OrePoints != (Mixed ? 43 : 74) || Harvester->Cargo != (Mixed ? 5 : 0) || Harvester->Unloading != Mixed)
            throw std::runtime_error("score mixed deposit at frame " + std::to_string(Frame));
        const int Count = Frame == 1 ? 1 : 2;
        if (!Shooter || H.Kills != Count || View.Houses[1].Losses != Count ||
            H.KillPoints != (Frame == 1 ? 300 : 3000) || Shooter->Experience != H.KillPoints)
            throw std::runtime_error("score elite kills or double credit at frame " + std::to_string(Frame));
    }
    std::puts("PASS score integration: two elite kills, 3000 XP, mixed load on frames 1/16, 530 credits, 74 points.");
}
} // namespace Maho::Skirmish
