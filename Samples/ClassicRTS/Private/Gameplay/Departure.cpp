#include "Gameplay/Battle.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <numbers>
#include <utility>

namespace Maho::Skirmish
{
namespace
{
// departure.js truncates each intermediate to 24 significant bits, including
// negative displacements. A cast to float would round to nearest instead.
double Chop24(double Value)
{
    if (!Value) return 0;
    const int Shift = 23 - std::ilogb(std::abs(Value));
    return std::ldexp(std::trunc(std::ldexp(Value, Shift)), -Shift);
}

int WalkHeading(double DX, double DY)
{
    constexpr double Step = .024413354694843292;
    static const auto Angles = [] {
        std::array<double, 4097> Table{};
        double Tangent = 0;
        for (std::size_t I = 1; I < Table.size(); ++I)
        {
            Tangent = Chop24(Tangent + Step);
            Table[I] = Chop24(std::atan(Tangent));
        }
        return Table;
    }();
    const double Index = DX ? std::abs(DY / DX) / Step : 4097;
    double Angle = Index < 4097 ? Angles[std::size_t(Index)] : 1.5707963705062866;
    if (DX < 0) Angle = std::numbers::pi - Angle;
    if (DY > 0) Angle = -Angle;
    return std::int16_t(int((Angle - std::numbers::pi / 2) * -10430.060040584269));
}

double WalkComponent(int Heading, bool Cosine)
{
    const double Angle = (Heading - 16383) * -9.587672516830327e-5;
    const int K = int(Angle * 2607.594482421875);
    int I = ((K / 2) & 8191) + (Cosine ? 2048 : 0);
    if ((K & 1) && I < (Cosine ? 10239 : 8191)) ++I;
    return Chop24(std::sin(I * std::numbers::pi / 4096));
}

int Tile(double Value)
{
    // JS Math.round ties toward positive infinity, also below zero on the rail.
    return int(std::floor(Value + .5));
}

std::pair<int, int> RailPoint(int Index)
{
    return {10 * Index - 670 + (Index == 3 ? 1 : 0), Index - 68};
}

void DriveOut(FActor& Unit)
{
    auto& E = Unit.Egress;
    const int GoalX = E.Apron % 512, GoalY = E.Apron / 512;
    int X = int((Unit.X - float(GoalX)) * 256), Y = int((Unit.Y - float(GoalY)) * 256);
    E.Budget += E.Speed;
    // A budget of exactly seven still interpolates just short of the next
    // sample. Crossing the final sentinel hands motion back to local routing.
    while (E.Budget > 7)
    {
        E.Budget -= 7;
        if (E.Index == 68)
        {
            Unit.X = float(GoalX);
            Unit.Y = float(GoalY);
            E.Track = false;
            return;
        }
        const auto [RX, RY] = RailPoint(E.Index++);
        X = RX;
        Y = RY;
    }
    if (E.Budget && E.Index < 68)
    {
        const auto [DX, DY] = RailPoint(E.Index);
        const double K = E.Budget == 7 ? 1.0 - 0x1p-24 : Chop24(E.Budget / 7.0);
        const int NX = X + int(Chop24((DX - X) * K)), NY = Y + int(Chop24((DY - Y) * K));
        const auto SameCell = [&](int U, int V) {
            return Tile(U / 256.0) == Tile(NX / 256.0) && Tile(V / 256.0) == Tile(NY / 256.0);
        };
        if (SameCell(X, Y) || SameCell(DX, DY))
        {
            X = NX;
            Y = NY;
        }
        else if (E.Budget > 3)
        {
            X = DX;
            Y = DY;
        }
    }
    Unit.X = float(GoalX) + float(X) / 256.f;
    Unit.Y = float(GoalY) + float(Y) / 256.f;
    Unit.Moving = true;
}
} // namespace

void FBattleFeature::PollBay(int Id)
{
    auto& B = Get(Id).Bay;
    const int Now = World.Frame;
    if (!B.Vehicle || Now < B.Next) return;
    if (B.Phase == 0)
    {
        B.Phase = 1;
        B.Opened = Now;
        B.Ready = Now + 39;
    }
    else if (B.Phase == 1)
        B.Phase = 2;
    else if (B.Phase == 2 && Now >= B.Ready)
        B.Phase = 3;
    else if (B.Phase == 3 && (!Live.contains(B.Vehicle) || Get(B.Vehicle).HP <= 0 ||
                              Get(B.Vehicle).Riding || !Get(B.Vehicle).Egress.Track))
    {
        B.Phase = 4;
        B.Ready = Now + 39;
    }
    // The final closing visit still consumes a draw from the scenario stream.
    B.Next = Now + 14 + Draw(3);
    if (B.Phase == 4 && Now >= B.Ready) B = {};
}

bool FBattleFeature::LeavePlant(int Id)
{
    auto& A = Get(Id);
    auto& E = A.Egress;
    if (!E.Plant) return false;
    if (A.SpawnFrame == World.Frame) return true;
    if (E.Track)
    {
        if (Live.contains(E.Plant))
        {
            const auto& Plant = Get(E.Plant);
            if (Plant.HP > 0 && !Plant.Riding && Plant.Bay.Vehicle == Id && Plant.Bay.Phase < 3)
                return true;
        }
        DriveOut(A);
        if (E.Track) return true;
    }
    const auto& R = Type(A);
    if (!E.Started)
    {
        E.Started = true;
        if (R.Foot) Draw(5);
    }
    const int X = Tile(E.StepX), Y = Tile(E.StepY);
    if (E.HasStep && !R.Air && PlantAt(X, Y) != E.Plant && !PlantOpen(R, X, Y))
    {
        E.HasStep = false;
        DeparturePaths.erase(Id);
        A.Moving = false;
    }
    if (!E.HasStep)
    {
        NextDepartureStep(Id);
        return true;
    }
    const double DX = double(E.StepX) - A.X, DY = double(E.StepY) - A.Y;
    const double D = std::hypot(DX, DY);
    const int Step = std::max(1, R.SpeedRaw * 256 / 100);
    if (D * 256 < (R.Foot ? 17 : Step + 1))
    {
        A.X = E.StepX;
        A.Y = E.StepY;
        E.HasStep = false;
        auto Path = DeparturePaths.find(Id);
        if (Path != DeparturePaths.end() && !Path->second.empty()) Path->second.pop_back();
        if (Path == DeparturePaths.end() || Path->second.empty() || (E.Redirect && PlantAt(X, Y) != E.Plant))
        {
            DeparturePaths.erase(Id);
            E = {};
            A.Moving = false;
        }
    }
    else if (R.Foot)
    {
        const int Heading = WalkHeading(DX, DY);
        E.Heading = Heading & 65535;
        A.X += float(std::floor(Step * WalkComponent(Heading, true))) / 256.f;
        A.Y += float(std::floor(-Step * WalkComponent(Heading, false))) / 256.f;
        A.Moving = true;
    }
    else
    {
        A.X += float(std::trunc(Step * DX / D)) / 256.f;
        A.Y += float(std::trunc(Step * DY / D)) / 256.f;
        A.Moving = true;
    }
    return true;
}

void FBattleFeature::FinishPlantRally(int Id)
{
    auto& A = Get(Id);
    const int Plant = A.PlantRally;
    bool Crowded = false;
    if (Plant && (!Waypoints.contains(Id) || Waypoints.at(Id).empty()))
        for (const auto& [Serial, Entity] : Live)
        {
            const auto& B = Get(Serial);
            if (Serial == Id || B.HP <= 0 || B.Riding || B.Moving || Type(B).Building || Type(B).Air) continue;
            if (Tile(A.X) == Tile(B.X) && Tile(A.Y) == Tile(B.Y))
            {
                Crowded = true;
                break;
            }
        }
    A.PlantRally = 0;
    A.Moving = false;
    A.BurstStep = 0;
    A.Clearance = -1;
    Routes.erase(Id);
    Orders(Id) = {};
    NextOrder(Id);
    const auto& O = Orders(Id);
    if (Crowded && !O.Moving && !O.Target && !O.Force)
        A.Egress = {.Plant = Plant, .Started = true, .AtRally = true};
}
} // namespace Maho::Skirmish
