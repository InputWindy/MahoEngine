#include "Gameplay/Battle.h"
#include "Gameplay/Formation.h"
#include "Gameplay/Session.h"
#include "Tests/Smoke.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <set>
#include <stdexcept>

namespace Maho::Skirmish
{
struct FDepartureScenario final : public IGameplayFeature
{
    struct FOrder
    {
        int Frame{}, Id{}, X{}, Y{};
        std::string Op;
    };
    std::string Name, Error;
    int Plant{}, X{}, Y{}, Country{};
    unsigned Seed{};
    std::vector<FOrder> Events;
    std::vector<int> Delivered;
    std::vector<FCommand> Buffer;
    FBattleFeature B;
    enum class ELine { Reference, Sealed, Occupied, Gift };
    ELine Line{ELine::Reference};
    int Gate{};
    bool OpenGate{}, FillBay{};

    explicit FDepartureScenario(const FCatalog& Data) : B(Data, FOptions{.Crates = false}, Buffer) {}
    std::string_view GetName() const noexcept override { return "DepartureScenario"; }
    bool RequiresFixedStep() const noexcept override { return true; }

    void Refresh()
    {
        B.Refresh();
        MarkFoundations(B.Data, B.World, B.Blocked);
    }

    bool OnAttach(const FGameplayContext& Ctx) override
    {
        B.Registry = Ctx.Registry;
        B.Options.Country = Country;
        B.World.Houses[0].Country = Country;
        B.World.Explored.assign(B.Data.Cells.size(), 1);
        for (const auto& C : B.Data.Cells)
            if (C.Ore && C.Inside) B.World.Minerals.emplace(Key(C.X, C.Y), C.Ore);
        B.Random.Seed(Seed);
        B.Spawn(0, Plant, X, Y, Line == ELine::Gift ? 1 : 0);
        if (Line != ELine::Reference)
        {
            B.World.Houses[0].Cash = 5000;
            B.Spawn(0, B.Index("GAPOWR"), 26, 57);
            if (Line != ELine::Occupied)
            {
                // A complete wall ring also prevents the refinery's alternate
                // exit search. Later remove only the middle of the east side.
                const auto& R = B.Data.Rules[Plant];
                const int Left = X - (R.Width - 1) / 2, Top = Y - (R.Height - 1) / 2;
                for (int I = Left - 1; I <= Left + R.Width; ++I)
                    for (int J = Top - 1; J <= Top + R.Height; ++J)
                    {
                        if (I >= Left && I < Left + R.Width && J >= Top && J < Top + R.Height) continue;
                        const int Wall = B.Spawn(0, B.Index("GAWALL"), I, J);
                        if (I == Left + R.Width && J == Y) Gate = Wall;
                    }
            }
        }
        Refresh();
        return true;
    }

    void VisitLine()
    {
        if (B.World.Frame == 1 && Line != ELine::Gift)
        {
            B.Recount(0);
            B.Execute({EAction::Order, 0, 0, B.Index("MTNK")});
            B.Execute({EAction::Order, 0, 0, B.Index("FV")});
        }
        if (OpenGate)
        {
            OpenGate = false;
            B.Get(Gate).HP = 0;
            B.RemoveDead();
            Refresh();
        }
        if (FillBay)
        {
            // Put a different vehicle on the rail immediately before
            // factoryStep. The real bay clock determines the retry frame.
            FillBay = false;
            if (!B.Launch(0, B.Index("SREF"), 1, true)) Error = "occupied bay setup";
        }
        B.Produce(0);
        B.TickBuildings(0);
        B.Refresh();
        B.StepActors();
        B.Refresh();
    }

    void OnFixedTick(const FGameplayTickContext& Ctx) override
    {
        if (!Ctx.SynchronizeAll()) return Ctx.Fail();
        const int Frame = ++B.World.Frame;
        if (Line != ELine::Reference) return VisitLine();
        for (const auto& O : Events)
        {
            if (O.Frame != Frame) continue;
            if (O.Op == "produce")
            {
                const int Before = B.NextSerial;
                const bool Launched = B.Launch(0, O.Id, 1, true);
                if (Launched != bool(O.X) || B.NextSerial != Before + int(Launched))
                {
                    Error = "launch " + B.Data.Rules[O.Id].Id + (Launched ? " should wait" : " blocked");
                    return;
                }
                if (Launched) Delivered.push_back(B.NextSerial);
            }
            else if (O.Op == "spawn") B.Spawn(0, O.Id, O.X, O.Y);
            else if (O.Op == "rally") B.Execute({EAction::Rally, 0, 1, 0, O.X, O.Y});
            else if (O.Op == "move") B.Execute({EAction::Move, 0, O.Id, 0, O.X, O.Y});
            else if (O.Op == "hp") B.Get(O.Id).HP = O.X;
            Refresh();
        }
        // Keep the factory and delivered roster in UID order. As on the Web,
        // these fixtures deliberately freeze ordinary movement after release.
        if (B.Get(1).HP > 0 && B.Get(1).Bay.Vehicle) B.PollBay(1);
        for (const int Id : Delivered)
        {
            if (B.Get(Id).HP <= 0 || !B.Get(Id).Egress.Plant) continue;
            if (!B.LeavePlant(Id)) Error = "egress failed to consume actor visit";
            B.Refresh();
        }
        B.Refresh();
    }
    void OnDetach(const FGameplayContext& Ctx) noexcept override { B.OnDetach(Ctx); }
    const FView& View() const { return B.World; }

    void Require(bool Pass, const std::string& Reason) const
    {
        if (!Pass)
            throw std::runtime_error("departure " + Name + " frame " + std::to_string(B.World.Frame) + " " + Reason);
    }

    int Check(std::istream& In, int ExpectedFrame) const
    {
        Require(Error.empty(), Error);
        std::string Tag;
        int Frame{}, Count{};
        FBay Bay;
        In >> Tag >> Frame >> Bay.Vehicle >> Bay.Phase >> Bay.Next >> Bay.Opened >> Bay.Ready >> Count;
        Require(In && Tag == "tick" && Frame == ExpectedFrame && Frame == B.World.Frame &&
                    Count == int(Delivered.size()), "clock or delivered count");
        const auto& Actual = B.World.Actors.at(0).Bay;
        int Serial = 1;
        const auto Equal = [&](int Got, int Expected, const char* Field) {
            if (Got != Expected)
                Require(false, "actor " + std::to_string(Serial) + " " + Field + " got " +
                                   std::to_string(Got) + " expected " + std::to_string(Expected));
        };
        Equal(Actual.Vehicle, Bay.Vehicle, "vehicle");
        Equal(Actual.Phase, Bay.Phase, "bay phase");
        Equal(Actual.Next, Bay.Next, "bay next");
        Equal(Actual.Opened, Bay.Opened, "bay opened");
        Equal(Actual.Ready, Bay.Ready, "bay ready");
        for (const int Id : Delivered)
        {
            int PX{}, PY{}, Dir{}, Heading{}, Index{}, Budget{}, Speed{}, SX{}, SY{}, DX{}, DY{};
            bool Moving{}, Active{}, Redirect{}, Started{};
            In >> Tag >> Serial >> PX >> PY >> Dir >> Moving >> Active >> Heading >> Redirect >> Started >>
                Index >> Budget >> Speed >> SX >> SY >> DX >> DY;
            Require(In && Tag == "actor" && Serial == Id, "actor record");
            const auto& A = B.World.Actors.at(Id - 1);
            const auto& E = A.Egress;
            Equal(A.Serial, Serial, "serial");
            Equal(int(std::round(A.X * 256)), PX, "x256");
            Equal(int(std::round(A.Y * 256)), PY, "y256");
            Equal(A.Direction, AtlasHeading(Dir), "direction");
            Equal(A.Moving, Moving, "moving");
            Equal(E.Plant, Active ? 1 : 0, "plant");
            Equal(E.Heading, Heading, "heading");
            Equal(E.Redirect, Redirect, "redirect");
            Equal(E.Started, Started, "started");
            Equal(E.Track, Speed != 0, "on track");
            if (E.Track)
            {
                Equal(E.Index, Index, "rail index");
                Equal(E.Budget, Budget, "rail budget");
                Equal(E.Speed, Speed, "rail speed");
            }
            Equal(E.HasStep, SX || SY, "step");
            if (E.HasStep)
            {
                Equal(int(std::round(E.StepX * 256)), SX, "step x256");
                Equal(int(std::round(E.StepY * 256)), SY, "step y256");
            }
            const auto It = B.DeparturePaths.find(Id);
            const int Dest = It != B.DeparturePaths.end() && !It->second.empty() ? It->second.front() : 0;
            Equal(Dest % 512, DX, "destination x");
            Equal(Dest / 512, DY, "destination y");
        }
        return Count;
    }

    void CheckRandom(std::istream& In)
    {
        std::string Tag;
        int Expected{};
        Require((In >> Tag >> Expected) && Tag == "end" && B.Random.Draw(1000000) == Expected, "next random draw");
    }
};

namespace
{
void VerifyBlockedProduction(const FCatalog& Data, FDepartureScenario::ELine Line)
{
    using ELine = FDepartureScenario::ELine;
    const auto Type = [&](std::string_view Id) { return int(&Data.Rule(Id) - Data.Rules.data()); };
    TGameplayFramework<ESpaceDimType::Space2D, FMatchTraits> Game;
    auto* S = Game.AddFeature<FDepartureScenario>(Data);
    if (!S) throw std::runtime_error("blocked production feature");
    S->Line = Line;
    S->Name = Line == ELine::Gift ? "gift" : Line == ELine::Occupied ? "busy bay" : "sealed exit";
    S->Plant = Type(Line == ELine::Gift ? "GAREFN" : "GAWEAP");
    S->X = 32;
    S->Y = 57;
    S->Seed = 1;
    S->Require(Game.Initialize({.WorldName = "BlockedProduction"}), "init");
    S->Require(Line == ELine::Occupied || S->Gate, "missing east wall");
    const auto& V = S->View();
    const auto& H = V.Houses[0];
    const auto& Q = H.Queues[3];
    const auto Step = [&] {
        S->Require(Game.Tick({.FrameNumber = std::uint64_t(V.Frame + 1), .DeltaTime = FMatchTraits::DefaultFixedDt}) ==
                       EGameplayTickResult::Success, "tick");
        S->Require(S->Error.empty(), S->Error);
    };
    const auto Count = [&](int Index) {
        return std::count_if(V.Actors.begin(), V.Actors.end(), [&](const auto& A) {
            return !A.Team && A.Type == Index && A.HP > 0;
        });
    };
    if (Line == ELine::Gift)
    {
        // Complete the refinery behind walls, then let the ordinary producer
        // retry the free miner. No call to Launch is made from the test.
        const int Miner = Type(Data.Rules[S->Plant].FreeUnit);
        for (int I = 0; I < 32; ++I)
        {
            S->OpenGate = I == 16;
            Step();
            const auto& Refinery = V.Actors.front();
            S->Require(!Refinery.Build && Refinery.WaitingGift == (I < 16), "gift retry state");
            S->Require(Count(Miner) == int(I >= 16) && H.Cash == 5000 && !H.Constructed && Q.empty(),
                       "missing, repeated or charged free miner");
        }
        std::puts("PASS refinery exit: held 16 ticks, free miner delivered once, no charge or build credit.");
        return;
    }

    const int Tank = Type("MTNK"), Vehicle = Type("FV");
    const int Balance = 5000 - Data.Rules[Tank].Cost;
    const int Final = Balance - Data.Rules[Vehicle].Cost;
    for (int I = 0; I < 1000 && (Q.empty() || Q.front().Step != 54); ++I) Step();
    S->Require(Q.size() == 2 && Q.front().Step == 54, "paid queue not ready");
    const int Sequence = Q.front().Sequence;
    const int Ready = V.Frame;
    S->FillBay = Line == ELine::Occupied;
    do
    {
        Step();
        S->Require(Q.size() == 2 && Q.front().Type == Tank && Q.front().Step == 54 &&
                       Q.front().Paid == Data.Rules[Tank].Cost && Q.front().Sequence == Sequence &&
                       Q.back().Type == Vehicle && !Q.back().Step && !Q.back().Paid, "held queue changed");
        S->Require(H.Cash == Balance && !H.Constructed && !Count(Tank) && !Count(Vehicle),
                   "blocked job was credited, refunded or billed twice");
        S->Require(V.Frame - Ready < 300, "door did not close");
    } while (Line == ELine::Occupied ? V.Actors.front().Bay.Vehicle != 0 : V.Frame - Ready < 16);
    const int Delay = V.Frame - Ready;
    S->Require(Delay >= 16, "prior vehicle did not hold the factory");
    S->OpenGate = Line == ELine::Sealed;
    Step();
    S->Require(H.Cash == Balance && H.Constructed == 1 && Count(Tank) == 1 && !Count(Vehicle) &&
                   Q.size() == 1 && Q.front().Type == Vehicle && Q.front().Sequence == Sequence &&
                   !Q.front().Step && !Q.front().Paid && Q.front().Left > 0, "handoff to second job");
    for (int I = 0; I < 1000 && !Q.empty(); ++I) Step();
    for (int I = 0; I < 16; ++I) Step();
    S->Require(Q.empty() && H.Cash == Final && H.Constructed == 2 && Count(Tank) == 1 && Count(Vehicle) == 1,
               "second job did not complete exactly once");
    std::printf("PASS %s: held paid order %d ticks, two deliveries, two credits, spent %d.\n",
                S->Name.c_str(), Delay, 5000 - Final);
}

void VerifyProductionExit(const FCatalog& Data)
{
    // Use paid production in an ordinary fixed-step session as well. Only
    // the opposing commander is idle; no actors or structures are injected.
    constexpr auto Observer = R"lua(
        Maho.GameplayFeature {
            Name="Observer", Order=10, Before={"Battle"}, OnFixedTick=function(ctx) end
        }
    )lua";
    FSession Game(Data, {.Country = 7, .Enemy = 8, .Units = 0, .Crates = false, .Seed = 1}, Observer);
    const auto& V = Game.View();
    const auto& H = V.Houses[0];
    const auto Check = [&](bool Pass, const char* What) {
        if (!Pass) throw std::runtime_error("exit session frame " + std::to_string(V.Frame) + " " + What);
    };
    const auto Type = [&](std::string_view Id) { return int(&Data.Rule(Id) - Data.Rules.data()); };
    const auto Advance = [&](int Count) {
        for (int I = 0; I < Count; ++I) Game.Step();
    };
    const auto Find = [&](std::string_view Id) -> const FActor& {
        const int Index = Type(Id);
        for (const auto& A : V.Actors)
            if (!A.Team && A.Type == Index) return A;
        throw std::runtime_error("exit session missing " + std::string(Id));
    };
    const auto Order = [&](std::string_view Id) {
        const auto& R = Data.Rule(Id);
        Game.Send({EAction::Order, 0, 0, Type(Id)});
        Advance(H.Interval(Data, R) * 54);
        const auto& Lane = H.Queues[R.Lane];
        Check(Lane.size() == 1 && Lane.front().Step == 54 && Lane.front().Paid == R.Cost, "paid before delivery");
    };
    const auto Build = [&](std::string_view Id, int X, int Y) {
        Order(Id);
        Game.Send({EAction::Place, 0, 0, Type(Id), X, Y});
        Advance(Data.Rule(Id).BuildUp);
        Check(H.Tech.contains(Id), "technology");
    };
    Game.Send({EAction::Deploy, 0, H.Home});
    Advance(54);
    Build("CAPOWR", 31, 56);
    Build("CAREFN", 24, 54);
    Build("CAHAND", 31, 59);
    Build("CAWEAP", 30, 53);
    const int Purchases = H.Constructed;
    Order("SENGINEER");
    Game.Step();
    const int Infantry = V.Frame;
    const auto& Foot = Find("SENGINEER");
    Check(Foot.SpawnFrame == Infantry && Foot.Egress.Plant == Find("CAHAND").Serial &&
              !Foot.Egress.Started && !Foot.Moving && H.Queues[2].empty(), "barracks delivery");
    Game.Step();
    Check(Find("SENGINEER").Egress.Started, "no infantry departure");
    for (int I = 0; I < 240 && Find("SENGINEER").Egress.Plant; ++I) Game.Step();
    Check(!Find("SENGINEER").Egress.Plant, "infantry stuck");
    const int FootTime = V.Frame - Infantry;

    const int Factory = Find("CAWEAP").Serial;
    Game.Send({EAction::Rally, 0, Factory, 0, 38, 59});
    Order("LTNK");
    Game.Step();
    const int Vehicle = V.Frame;
    const auto& Tank = Find("LTNK");
    const int Id = Tank.Serial;
    Check(Tank.SpawnFrame == Vehicle && Tank.PlantRally == Factory && Tank.Egress.Track &&
              Find("CAWEAP").Bay.Vehicle == Id && !Tank.Moving && H.Queues[3].empty(), "vehicle delivery");
    const float X = Tank.X, Y = Tank.Y;
    Game.Send({EAction::Move, 0, Id, 0, 38, 53});
    Game.Step();
    Check(!Find("LTNK").PlantRally && Find("CAWEAP").Bay.Phase == 1, "rally override or door");
    int Released = 0;
    bool Moved = false;
    for (int I = 0; I < 320; ++I)
    {
        const auto& A = Find("LTNK");
        const auto& Bay = Find("CAWEAP").Bay;
        if (Bay.Vehicle && Bay.Phase < 3)
            Check(A.X == X && A.Y == Y && A.Egress.Track, "drove through closed door");
        if (!A.Egress.Plant && !Released)
        {
            Released = V.Frame;
            const auto It = V.PlayerOrders.find(Id);
            Check(It != V.PlayerOrders.end() && It->second.X == 38 && It->second.Y == 53, "lost explicit order");
        }
        if (Released && A.X > 34) Moved = true;
        if (Moved && !Bay.Vehicle) break;
        Game.Step();
    }
    Check(Released && Moved && !Find("CAWEAP").Bay.Vehicle, "vehicle release and door close");
    Check(H.Constructed == Purchases + 2, "repeated production credit");
    std::printf("PASS exits: infantry released in %d ticks, tank in %d, move replaced rally, door closed.\n",
                FootTime, Released - Vehicle);
}
} // namespace

void TestDeparture(const FCatalog& Data, const std::filesystem::path& Content)
{
    std::ifstream In(Content / "departure.tsv");
    std::set<std::string> Cases;
    int Ticks{}, Samples{}, Events{};
    std::string Tag;
    while (In >> Tag)
    {
        TGameplayFramework<ESpaceDimType::Space2D, FMatchTraits> Game;
        auto* S = Game.AddFeature<FDepartureScenario>(Data);
        if (!S) throw std::runtime_error("departure scenario unavailable");
        std::string Factory;
        int Last{}, Count{};
        In >> S->Name >> S->Seed >> S->Country >> Factory >> S->X >> S->Y >> Last >> Count;
        S->Require(In && Tag == "case" && Cases.insert(S->Name).second && S->Country >= 0 && S->Country < 9 &&
                       Data.Cell(S->X, S->Y) && Last > 0 && Last <= 3000 && Count > 0 && Count <= 512, "header");
        S->Plant = int(&Data.Rule(Factory) - Data.Rules.data());
        for (int I = 0; I < Count; ++I)
        {
            std::string Id;
            auto& O = S->Events.emplace_back();
            In >> Tag >> O.Frame >> O.Op >> Id >> O.X >> O.Y;
            S->Require(In && Tag == "order" && O.Frame >= 1 && O.Frame <= Last, "order");
            if (O.Op == "produce" || O.Op == "spawn")
                O.Id = int(&Data.Rule(Id) - Data.Rules.data());
            else if (O.Op == "move" || O.Op == "hp")
                O.Id = std::stoi(Id);
            else S->Require(O.Op == "rally" && Id == "-", "unknown operation");
            if (O.Op == "produce") S->Require(O.X == 0 || O.X == 1, "delivery flag");
            else if (O.Op != "hp") S->Require(Data.Cell(O.X, O.Y) != nullptr, "order cell");
            ++Events;
        }
        S->Require(Game.Initialize({.WorldName = "Departure"}), "init");
        for (int I = 1; I <= Last; ++I)
        {
            S->Require(Game.Tick({.FrameNumber = std::uint64_t(I), .DeltaTime = FMatchTraits::DefaultFixedDt}) ==
                           EGameplayTickResult::Success, "fixed tick");
            Samples += S->Check(In, I);
            ++Ticks;
        }
        S->CheckRandom(In);
    }
    if (!In.eof() || Cases.size() != 23 || Ticks != 2030 || Samples != 2352 || Events != 78)
        throw std::runtime_error("departure coverage");
    std::printf("PASS departure: %zu Web cases, %d events, %d ticks, %d unit visits and next random values.\n",
                Cases.size(), Events, Ticks, Samples);
    VerifyProductionExit(Data);
    for (const auto Line : {FDepartureScenario::ELine::Occupied, FDepartureScenario::ELine::Sealed,
                            FDepartureScenario::ELine::Gift})
        VerifyBlockedProduction(Data, Line);
}
} // namespace Maho::Skirmish
