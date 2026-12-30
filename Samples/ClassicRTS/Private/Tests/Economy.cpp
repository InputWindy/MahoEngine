#include "Gameplay/Session.h"

#include <algorithm>
#include <cstdio>
#include <stdexcept>

namespace Maho::Skirmish
{
void VerifyEconomy(const FCatalog& Data)
{
    constexpr auto Observer = R"lua(
        Maho.GameplayFeature {
            Name="Observer", Order=10, Before={"Battle"},
            OnFixedTick=function(ctx) end
        }
    )lua";
    // Reference values from the supplied world.js game(), including the
    // rival-color draw and startingPositions() before beginBoxes().
    const auto CheckStart = [&](const FView& V, int Seed) {
        const auto* MCV = Actor(V, V.Houses[0].Home);
        if (!MCV || MCV->Team != 0 || Data.Rules[MCV->Type].Id != "CMCV" || MCV->X != 27 || MCV->Y != 57)
            throw std::runtime_error("unexpected China start on MP14T2, seed " + std::to_string(Seed));
    };
    {
        // Both boxes in the default game are on water. A land vehicle
        // cannot collect them, so verify their coordinates and timers here.
        FSession Default(Data, {.Country = 7, .Enemy = 8, .Units = 0, .Crates = true, .Seed = 1}, Observer);
        const auto& V = Default.View();
        CheckStart(V, 1);
        if (V.Crates != std::map<int, int>{{Key(38, 77), 2511}, {Key(42, 70), 4933}})
            throw std::runtime_error("MP14T2 initial water crates, seed 1");
    }
    {
        // The second Web scenario places a reachable box near the MCV.
        FSession Collect(Data, {.Country = 7, .Enemy = 8, .Units = 0, .Crates = true, .Seed = 8}, Observer);
        const auto& V = Collect.View();
        CheckStart(V, 8);
        const auto Total = [&] {
            int Amount = 0;
            for (const auto& [Cell, Count] : V.Minerals) Amount += Count;
            return Amount;
        };
        const int Initial = Total();
        const int Box = Key(32, 59);
        if (V.Crates != std::map<int, int>{{Box, 4152}, {Key(74, 95), 4494}})
            throw std::runtime_error("MP14T2 initial land crates, seed 8");
        Collect.Send({EAction::Move, 0, V.Houses[0].Home, 0, 32, 59});
        bool Collected = false, Animated = false;
        for (int Tick = 0; Tick < 500; ++Tick)
        {
            Collect.Step();
            if (!Collected && !V.Crates.contains(Box))
            {
                if (V.Frame != 102 || V.Houses[0].Cash != 12350 ||
                    V.Crates != std::map<int, int>{{Key(35, 59), 4320}, {Key(74, 95), 4494}} ||
                    !std::any_of(V.Effects.begin(), V.Effects.end(),
                                 [](const auto& E) { return E.Sound == "ubonus" && E.Name == "money"; }))
                    throw std::runtime_error("MP14T2 land crate reward or replacement, frame " +
                                             std::to_string(V.Frame) + ", cash " + std::to_string(V.Houses[0].Cash));
                Collected = true;
            }
            if (std::any_of(V.DepositFrames.begin(), V.DepositFrames.end(), [](int Frame) { return Frame > 0; }))
                Animated = true;
        }
        if (!Collected || !Animated || Total() <= Initial || V.DepositFrames.size() != Data.Deposits.size())
            throw std::runtime_error("crate pickup, replacement or ore growth");
    }
    const FOptions Options{.Country = 7, .Enemy = 8, .Units = 0, .Crates = false};
    FSession Game(Data, Options, Observer);
    const auto& View = Game.View();
    const auto& Player = View.Houses[0];
    const auto Check = [&](bool Ok, const std::string& Message) {
        if (!Ok) throw std::runtime_error("economy frame " + std::to_string(View.Frame) + " " + Message);
    };
    const auto Advance = [&](int Count) {
        for (int I = 0; I < Count; ++I) Game.Step();
    };
    const auto Type = [&](std::string_view Id) { return int(&Data.Rule(Id) - Data.Rules.data()); };
    const auto Expect = [&](int Tab, std::initializer_list<std::string_view> Ids) {
        const auto List = ProductionList(Data, View, Options, 0, Tab);
        Check(std::equal(List.begin(), List.end(), Ids.begin(), Ids.end(),
                         [&](int I, std::string_view Id) { return Data.Rules.at(I).Id == Id; }),
              "sidebar tab " + std::to_string(Tab));
    };
    const auto Order = [&](std::string_view Id) {
        Game.Send({EAction::Order, 0, 0, Type(Id)});
        Advance(Data.Rule(Id).Steps);
    };
    const auto Place = [&](std::string_view Id, int X, int Y) {
        const auto& Queue = Player.Queues[0];
        Check(!Queue.empty() && Queue.front().Type == Type(Id) && Queue.front().Step == 54, "building ready");
        Game.Send({EAction::Place, 0, 0, Type(Id), X, Y});
        Advance(Data.Rule(Id).BuildUp - 1);
        Check(Queue.empty(), "placement");
        if (Id == "CAHAND" && !Player.Tech.contains("BARRACKS")) Expect(2, {});
        Game.Step();
        Check(Player.Tech.contains(Id), "completed " + std::string(Id));
    };

    Check(View.Crates.empty(), "crate setting");
    Check(std::count_if(View.Actors.begin(), View.Actors.end(), [](const auto& A) { return A.Team < 0; }) ==
              int(Data.Sites.size()), "neutral technology buildings");
    CheckStart(View, 1);
    Game.Send({EAction::Deploy, 0, View.Houses[0].Home});
    Advance(54);
    Expect(0, {"CAPOWR"});
    // Debit and resume points from the Web factoryStep/order formulas at 45 Hz.
    const int Power = Type("CAPOWR");
    Game.Send({EAction::Order, 0, 0, Power});
    Check(Data.Rule("CAPOWR").Steps == 324, "single-precision build speed");
    Advance(5);
    Check(Player.Cash == 10000, "debit before first step");
    Advance(4);
    Check(Player.Cash == 9989, "first step");
    Game.Send({EAction::Hold, 0, 0, Power});
    Advance(10);
    Game.Send({EAction::Order, 0, 0, Power});
    Advance(5);
    Check(Player.Cash == 9989, "resume restarts the step clock");
    Advance(1 + 50 * 6);
    Check(Player.Cash == 9412, "step 52");
    Advance(6);
    Check(Player.Cash == 9400 && Player.Queues[0].at(0).Step == 53, "paid before ready");
    Advance(6);
    Place("CAPOWR", 31, 56);
    Expect(0, {"CAPOWR", "CAREFN", "CAHAND"});
    Order("CAREFN");
    Place("CAREFN", 24, 54);
    Expect(0, {"CAPOWR", "CAREFN", "CAHAND", "CAYARD", "CARADR"});
    Expect(2, {});
    Expect(3, {});
    Order("CAHAND");
    Place("CAHAND", 31, 59);
    Expect(1, {"CAWALL", "CAPILL"});
    Expect(2, {"PLA", "SENGINEER", "ADOG"});
    Order("CAWEAP");
    Place("CAWEAP", 30, 53);
    Expect(3, {"CHAR", "LTNK", "BGGY"});
    Order("CAHAND");
    Place("CAHAND", 35, 59);
    Check(Player.Facilities[2] == 2 && Player.Interval(Data, Data.Rule("SENGINEER")) == 2, "two barracks");
    Game.Send({EAction::Order, 0, 0, Type("SENGINEER")});
    Advance(107);
    Check(Player.Queues[2].at(0).Step == 53, "accelerated production");
    Game.Step();
    Check(Player.Queues[2].at(0).Step == 54, "ready before delivery");
    Game.Step();
    Check(Player.Queues[2].empty() && std::any_of(View.Actors.begin(), View.Actors.end(), [&](const auto& A) {
              return A.Team == 0 && A.Type == Type("SENGINEER");
          }), "engineer deployed");
    // Two paid endpoints generate three free sections. Selling a generated
    // section cannot create credits and walls cannot enter repair mode.
    const int Wall = Type("CAWALL");
    const auto Balance = [&] { return Player.Cash - Player.Income; };
    const int BeforeWall = Balance();
    const int BeforeEndpoints = Player.Constructed;
    for (int X : {31, 35})
    {
        Order("CAWALL");
        Game.Send({EAction::Place, 0, 0, Wall, X, 63});
        Game.Step();
        Check(Player.Queues[1].empty(), "wall endpoint");
    }
    Check(Player.Constructed == BeforeEndpoints + 2, "connecting wall sections counted as purchases");
    const auto FindAt = [&](int Index, int X, int Y) {
        for (const auto& A : View.Actors)
            if (A.Team == 0 && A.Type == Index && A.X == X && A.Y == Y) return A.Serial;
        throw std::runtime_error("missing " + Data.Rules.at(Index).Id + " at " + std::to_string(X) + "," +
                                 std::to_string(Y));
    };
    for (int X = 31; X <= 35; ++X)
        Check(Actor(View, FindAt(Wall, X, 63))->Span == (X > 31 && X < 35), "wall segment");
    const int Section = FindAt(Wall, 33, 63);
    Game.Send({EAction::Repair, 0, Section});
    Game.Step();
    Check(!Actor(View, Section)->Repair, "walls cannot be repaired");
    Game.Send({EAction::Sell, 0, Section});
    Game.Step();
    Check(!Actor(View, Section) && Balance() == BeforeWall - 300, "free wall section sale");

    const int SecondBarracks = FindAt(Type("CAHAND"), 35, 59);
    const auto Crew = [&] {
        return std::count_if(View.Actors.begin(), View.Actors.end(), [&](const auto& A) {
            return A.Team == 0 && Data.Rules.at(A.Type).Id == Data.SovietCrew;
        });
    };
    const auto BeforeCrew = Crew();
    const int BeforeSale = Balance();
    Game.Send({EAction::Sell, 0, SecondBarracks});
    Game.Step();
    Check(Crew() == BeforeCrew && Balance() == BeforeSale, "first sale step must not evacuate");
    Game.Step();
    Check(Crew() == BeforeCrew + 2 && Balance() == BeforeSale && Actor(View, SecondBarracks),
          "barracks crew must leave on sale step two");
    Advance(Data.Rule("CAHAND").SaleDuration - 3);
    Check(Balance() == BeforeSale && Player.Facilities[2] == 2, "premature sale");
    Game.Step();
    Check(Balance() == BeforeSale + 500 && Player.Facilities[2] == 1 && Crew() == BeforeCrew + 2,
          "refund without a second crew at sale completion");
    int Engineer = 0, Oil = 0;
    for (const auto& A : View.Actors)
    {
        if (A.Team == 0 && A.Type == Type("SENGINEER")) Engineer = A.Serial;
        if (A.Team < 0 && A.Type == Type("CAOILD") && A.X == 105 && A.Y == 111) Oil = A.Serial;
    }
    Check(Engineer && Oil && !View.Visible(Data, *Actor(View, Oil)), "undiscovered oil derrick");
    Game.Send({EAction::Attack, 0, Engineer, 0, 105, 111, Oil});
    Game.Step();
    Check(!View.PlayerOrders.contains(Engineer), "capture must respect exploration");
    Game.Send({EAction::Move, 0, Engineer, 0, 105, 111});
    for (int I = 0; I < 5500 && !View.Visible(Data, *Actor(View, Oil)); ++I) Game.Step();
    Check(View.Visible(Data, *Actor(View, Oil)), "engineer scouting");
    const int BeforeCapture = Balance();
    const int BeforeKills = Player.Kills, BeforeLosses = Player.Losses;
    Game.Send({EAction::Attack, 0, Engineer, 0, 105, 111, Oil});
    for (int I = 0; I < 180 && Actor(View, Engineer); ++I) Game.Step();
    Check(!Actor(View, Engineer) && Actor(View, Oil)->Team == 0 && Player.Tech.contains("CAOILD") &&
              Balance() == BeforeCapture + 1000, "capture and one-time payment");
    Check(Player.Kills == BeforeKills + 1 && Player.Losses == BeforeLosses,
          "capture must count once and the consumed engineer is not a casualty");
    // The refinery can also pay during this window, always in multiples
    // of 25. The captured oil derrick contributes exactly 20 per 100 ticks.
    const int BeforeIncome = Player.Income;
    Advance(100);
    Check((Player.Income - BeforeIncome) % 25 == 20 && Balance() == BeforeCapture + 1000, "oil income");
    std::puts("PASS economy: unlocks, debits, wall spans, sales, ore growth, crates, capture and oil payments.");
}
} // namespace Maho::Skirmish
