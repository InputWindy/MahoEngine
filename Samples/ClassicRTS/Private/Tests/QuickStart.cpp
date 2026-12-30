#include "Gameplay/Session.h"

#include <algorithm>
#include <cstdio>
#include <stdexcept>

namespace Maho::Skirmish
{
// The sample uses the same grid, visibility index and production rules as a
// loaded match. All terrain and object definitions below are local to this demo.
FCatalog FCatalog::QuickStart()
{
    FCatalog Data;
    constexpr int Side = 20;
    Data.Stride = Data.Rows = Side;
    Data.Width = Side * 60;
    Data.Height = Side * 30 + 150;
    Data.Bounds = {0, 0, Data.Width, Data.Height};
    Data.Maps.push_back({"PLAIN", "Wind Plateau", "Grass", 2, Data.Width, Data.Height});
    auto Sight = std::make_shared<FSightIndex>();
    for (int Y = 0; Y < Side; ++Y)
        for (int X = 0; X < Side; ++X)
        {
            FCell Cell;
            Cell.X = X;
            Cell.Y = Y;
            Cell.Px = Data.Width / 2 + (X - Y) * 30;
            Cell.Py = 75 + (X + Y) * 15;
            Cell.Inside = Cell.Walk = Cell.Build = true;
            const int Index = int(Data.Cells.size());
            Data.Grid.push_back(Index);
            Data.Cells.push_back(Cell);
            Sight->emplace_back(SightKey(Cell), Index);
        }
    std::sort(Sight->begin(), Sight->end());
    Data.SightIndex = std::move(Sight);
    Data.Starts = {*Data.Cell(4, 5), *Data.Cell(15, 14)};

    // The mobile base uses the engine's MCV suffix. The two mobile roster
    // entries also give the normal opening budget a well-defined price pool.
    const auto Add = [&](const char* Id, char Kind, int Cost, int Size) -> FRule& {
        Data.RuleIndices.emplace(Id, Data.Rules.size());
        auto& R = Data.Rules.emplace_back();
        R.Id = R.Name = Id;
        R.Kind = Kind;
        R.Cost = Cost;
        R.Strength = 300;
        R.Building = R.BaseNormal = Kind == 'B';
        R.Foot = Kind == 'I';
        R.Width = R.Height = Size;
        R.Radius = Size * .5f;
        R.Sight = 6;
        R.Adjacent = 2;
        R.BuildUp = R.Building ? 3 : 0;
        R.CountryMask = R.OwnerMask = 3;
        return R;
    };
    Add("PIONEER_MCV", 'V', 360, 1).DeploysInto = "OUTPOST";
    auto& Outpost = Add("OUTPOST", 'B', 360, 3);
    Outpost.Factory = "BuildingType";
    Outpost.UndeploysInto = "PIONEER_MCV";
    auto& Dynamo = Add("WIND_DYNAMO", 'B', 180, 2);
    Dynamo.Power = 45;
    Dynamo.Prerequisites = {"OUTPOST"};
    Data.Groups["POWER"] = {Dynamo.Id};
    Add("SURVEYOR", 'I', 60, 1);
    Add("ROVER", 'V', 120, 1);
    Data.Factions.fill({"OUTPOST", "PIONEER_MCV", "SURVEYOR", "ROVER", "WIND_DYNAMO"});
    Data.BaseUnits = {"PIONEER_MCV"};
    for (int Country : {0, 1})
    {
        Data.BasePlan[Country] = {"WIND_DYNAMO"};
        Data.ProductionOrder[Country][0] = {int(Data.RuleIndices.at("WIND_DYNAMO"))};
    }
    Data.InitialCash = 720;
    Data.AutoDeployDelay.fill(2);
    Data.TeamDelay.fill(40);
    Data.ComputerBuildTime.fill(1.);
    Data.RepairInterval = 12;
    Data.VeteranRatio = 2;
    Data.BuildSpeed = .5;
    Data.MinSpeed = .5;
    Data.MaxSpeed = Data.PowerPenalty = Data.MultipleFactory = Data.WallMultiplier = 1.;
    return Data;
}

namespace
{
void Require(bool Pass, const char* What)
{
    if (!Pass) throw std::runtime_error(std::string("quick start: ") + What);
}

struct FDemoResult
{
    int StartX, StartY, ReadyFrame, Frame, Cash, Power, RivalCash, RivalPower;
    bool operator==(const FDemoResult&) const = default;
};

FDemoResult PlayDemo(const FCatalog& Data, std::string_view Script)
{
    FSession Game(Data, {.Country = 0, .Enemy = 1, .Cash = Data.InitialCash, .Units = 0,
                         .Super = false, .Crates = false, .Seed = 407, .Fast = false}, Script);
    const auto& View = Game.View();
    const auto& Player = View.Houses[0];
    const auto& Rival = View.Houses[1];
    const auto& Queue = Player.Queues[0];
    const auto& Dynamo = Data.Rule("WIND_DYNAMO");
    const int Type = int(&Dynamo - Data.Rules.data());
    const int X = Player.StartX, Y = Player.StartY;
    const FCommand Order{EAction::Order, 0, 0, Type};
    Game.Send(Order);
    Game.Step();
    Require(Queue.empty() && Player.Cash == Data.InitialCash, "ordered before deployment");
    Require(Rival.Computer, "Commander.lua did not activate the second seat");

    Game.Send({EAction::Deploy, 0, Player.Home});
    for (int I = 0; I < Data.Rule("OUTPOST").BuildUp; ++I) Game.Step();
    Require(Player.Tech.contains("OUTPOST") && Rival.Tech.contains("OUTPOST"), "deployment");
    Game.Send(Order);
    Game.Step();
    Require(Queue.size() == 1 && Queue.front().Paid > 0 && Queue.front().Paid < Dynamo.Cost,
            "production did not debit in steps");
    while (!Queue.empty() && Queue.front().Step < 54 && View.Frame < 128 && View.Winner < 0) Game.Step();
    const int Ready = View.Frame;
    const int Balance = Data.InitialCash - Dynamo.Cost;
    Require(Queue.size() == 1 && Queue.front().Step == 54 && Queue.front().Paid == Dynamo.Cost &&
                Player.Cash == Balance, "production or payment");

    Game.Send({EAction::Place, 0, 0, Type, X, Y});
    Game.Step();
    Require(Queue.size() == 1 && !Player.Constructed && Player.Cash == Balance, "overlap consumed order");
    Game.Send({EAction::Place, 0, 0, Type, X + 3, Y});
    Game.Step();
    Require(Queue.empty() && Player.Constructed == 1, "placement");
    // Recount accounts for power on placement, then registers prerequisites
    // only after the build-up animation finishes.
    Require(Player.Capacity == Dynamo.Power && !Player.Tech.contains(Dynamo.Id), "construction state");
    for (int I = 1; I < Dynamo.BuildUp; ++I) Game.Step();
    Require(Player.Capacity == Dynamo.Power && Player.Tech.contains(Dynamo.Id) && Player.Cash == Balance,
            "completed dynamo");
    // Let the Lua commander finish its own construction through the same
    // command validation and production queue as the player's order.
    while (View.Frame < 96 && View.Winner < 0) Game.Step();
    Require(View.Winner < 0 && Rival.Constructed == 1 && Rival.Capacity == Dynamo.Power && Rival.Cash == Balance,
            "computer construction");
    return {X, Y, Ready, View.Frame, Player.Cash, Player.Capacity, Rival.Cash, Rival.Capacity};
}
} // namespace

void RunQuickStart(std::string_view Script)
{
    const auto Data = FCatalog::QuickStart();
    const auto First = PlayDemo(Data, Script);
    Require(First == PlayDemo(Data, Script), "fixed-seed runs diverged");
    std::printf("PASS ClassicRTS quick start | Wind Plateau 20x20 | outpost (%d,%d) | ready at tick %d\n"
                "  Placement: overlap refused, paid order retained, dynamo commissioned.\n"
                "  Credits: %d -> %d | power: +%d | Commander.lua: %d credits, +%d power\n"
                "  Two fixed-seed sessions matched at tick %d.\n",
                First.StartX, First.StartY, First.ReadyFrame, Data.InitialCash, First.Cash, First.Power,
                First.RivalCash, First.RivalPower, First.Frame);
}
} // namespace Maho::Skirmish
