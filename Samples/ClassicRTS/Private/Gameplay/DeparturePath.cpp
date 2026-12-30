#include "Gameplay/Battle.h"

#include <algorithm>
#include <cmath>
#include <numbers>
#include <unordered_map>

namespace Maho::Skirmish
{
namespace
{
struct FSpot
{
    float X, Y;
};
struct FClaim
{
    std::vector<FSpot> Spots;
    bool Full{};
};
using FClaims = std::unordered_map<int, FClaim>;
using FPrevious = std::unordered_map<const FCell*, const FCell*>;

int Tile(float Value)
{
    return int(std::floor(double(Value) + .5));
}

// The Web client truncates the significand after every cost addition.
double Chop24(double Value)
{
    int Exponent{};
    const double Fraction = std::frexp(Value, &Exponent);
    return std::ldexp(std::trunc(std::ldexp(Fraction, 24)), Exponent - 24);
}

bool FootSpot(FScenarioRandom& Random, const FActor& Unit, const FCell& Cell, const FClaim& Claim, FSpot& Out)
{
    constexpr FSpot Slots[] = {{.25f, -.25f}, {-.25f, .25f}, {.25f, .25f}};
    constexpr int Preference[][3] = {{0, 2, 1}, {1, 2, 0}, {2, 0, 1}};
    int Slot = -1;
    for (int I = 0; I < 3; ++I)
        if (Unit.X - Tile(Unit.X) == Slots[I].X && Unit.Y - Tile(Unit.Y) == Slots[I].Y) Slot = I;
    // A previous quarter-cell slot is preferred without consuming a draw.
    // The random rotation has a fourth, unused entry at its start.
    const int Row = Slot < 0 ? Random.Draw(4) : 0;
    for (int I = 0; I < (Slot < 0 ? 4 : 3); ++I)
    {
        const int Index = Slot < 0 ? (Row + I) % 4 - 1 : Preference[Slot][I];
        if (Index < 0) continue;
        Out = {float(Cell.X) + Slots[Index].X, float(Cell.Y) + Slots[Index].Y};
        if (std::none_of(Claim.Spots.begin(), Claim.Spots.end(), [&](FSpot P) {
                return std::hypot(double(P.X) - Out.X, double(P.Y) - Out.Y) <= .28;
            }))
            return true;
    }
    return false;
}

template <class Allowed>
const FCell* RingSite(const FCatalog& Data, const FCell& Origin, int Frame, Allowed&& Accept)
{
    for (int Radius = 1; Radius < 32; ++Radius)
    {
        const FCell* Options[24];
        int Count = 0;
        const auto Visit = [&](int DX, int DY) {
            if (Count == 24) return;
            const auto* C = Data.Cell(Origin.X + DX, Origin.Y + DY);
            if (C && Accept(C)) Options[Count++] = C;
        };
        for (int I = -Radius; I <= Radius; ++I)
        {
            Visit(I, -Radius);
            Visit(I, Radius);
        }
        for (int I = 1 - Radius; I < Radius; ++I)
        {
            Visit(-Radius, I);
            Visit(Radius, I);
        }
        if (Count) return Options[Frame % Count];
    }
    return nullptr;
}

// Infantry can cross a partially occupied tile. Preserve first-discovery
// parents and insertion order for equal scores, including diagonal ties.
template <class Link>
bool WalkOutPath(const FCatalog& Data, const FCell* Start, const FCell* Goal, Link&& CanCross,
                 std::vector<int>& Path)
{
    struct FNode
    {
        const FCell* Cell;
        double Cost, Priority;
    };
    constexpr int Directions[][3] = {{0, -1, 1}, {1, -1, 5}, {1, 0, 2}, {1, 1, 6},
                                     {0, 1, 3},  {-1, 1, 7}, {-1, 0, 4}, {-1, -1, 8}};
    FPrevious Prior{{Start, nullptr}};
    std::vector<FNode> Open{{Start, 0, 0}};
    while (!Open.empty() && Prior.size() < 256)
    {
        const auto Best = std::min_element(Open.begin(), Open.end(),
                                           [](const auto& A, const auto& B) { return A.Priority < B.Priority; });
        const auto Node = *Best;
        Open.erase(Best);
        if (Node.Cell == Goal)
        {
            std::vector<const FCell*> Steps;
            for (auto* C = Goal; C != Start; C = Prior.at(C)) Steps.push_back(C);
            for (int I = int(Steps.size()) - 1; I > 0; --I)
            {
                const auto* A = I + 1 == int(Steps.size()) ? Start : Steps[I + 1];
                const auto* B = Steps[I];
                const auto* D = Steps[I - 1];
                if (A->X == B->X || A->Y == B->Y || (A->X != D->X && A->Y != D->Y) ||
                    std::abs(A->X - D->X) + std::abs(A->Y - D->Y) != 2)
                    continue;
                const auto* Mid = Data.Cell((A->X + D->X) / 2, (A->Y + D->Y) / 2);
                if (Mid && CanCross(A, Mid) && CanCross(Mid, D)) Steps[I] = Mid;
            }
            for (const auto* C : Steps) Path.push_back(Key(C->X, C->Y));
            return true;
        }
        for (const auto& [DX, DY, Weight] : Directions)
        {
            const auto* C = Data.Cell(Node.Cell->X + DX, Node.Cell->Y + DY);
            if (!C || Prior.contains(C) || !CanCross(Node.Cell, C)) continue;
            const double Cost = Chop24(Node.Cost + Chop24(1.0 + float(Weight / 1000.0)));
            const double Distance = Chop24(std::hypot(C->X - Goal->X, C->Y - Goal->Y));
            Prior.emplace(C, Node.Cell);
            Open.push_back({C, Cost, Chop24(Cost + Distance)});
        }
    }
    return false;
}
} // namespace

void FBattleFeature::NextDepartureStep(int Id)
{
    auto& A = Get(Id);
    auto& E = A.Egress;
    auto& Path = DeparturePaths[Id];
    if (Path.empty() && E.Retry > World.Frame) return;
    const auto& R = Type(A);
    const auto* Origin = Data.Cell(Tile(A.X), Tile(A.Y));
    const auto Retry = [&](int Delay) {
        Path.clear();
        E.Retry = World.Frame + Delay;
        A.Moving = false;
    };
    if (!Origin) return Retry(12);

    // Reserve only the immediately pending step of another departure.
    // On subsequent infantry steps the Web client rechecks ground occupants.
    FClaims Claims;
    if (Path.empty() || R.Foot)
        for (const auto& [OtherId, Entity] : Live)
        {
            const auto& B = Get(OtherId);
            if (OtherId == Id || B.HP <= 0 || B.Riding || Type(B).Building ||
                Type(B).Air != (Path.empty() && R.Air))
                continue;
            const auto& Other = B.Egress;
            const auto Spot = Other.HasStep ? FSpot{Other.StepX, Other.StepY} : FSpot{B.X, B.Y};
            const int K = Key(Tile(Spot.X), Tile(Spot.Y));
            if (!Path.empty() && K != Path.back()) continue;
            auto& Claim = Claims[K];
            Claim.Spots.push_back(Spot);
            Claim.Full = Claim.Full || !Type(B).Foot || Claim.Spots.size() >= 3;
        }

    if (Path.empty())
    {
        int ApronX = -1;
        if (!E.AtRally && !R.Air && !R.Foot && Live.contains(E.Plant))
        {
            const auto& Plant = Get(E.Plant);
            ApronX = Tile(Plant.X) + Type(Plant).Width / 2;
        }
        const auto Open = [&](const FCell* C) {
            return PlantOpen(R, C->X, C->Y) && (!R.Air || !PlantAt(C->X, C->Y));
        };
        FPrevious Prev{{Origin, nullptr}};
        std::vector<const FCell*> Pending{Origin};
        std::size_t Cursor = 0;
        // Expand one connectivity search lazily as the ring visits each
        // candidate. The fallback reuses that exact discovery order.
        const auto Reach = [&](const FCell* Goal) {
            while (Cursor < Pending.size() && !Prev.contains(Goal))
            {
                const auto* From = Pending[Cursor++];
                for (int X = From->X - 1; X <= From->X + 1; ++X)
                    for (int Y = From->Y - 1; Y <= From->Y + 1; ++Y)
                    {
                        const auto* C = Data.Cell(X, Y);
                        if (!C || !C->Inside || Prev.contains(C) || std::abs(X - Origin->X) > 31 ||
                            std::abs(Y - Origin->Y) > 31)
                            continue;
                        const bool Apron = X == ApronX && PlantAt(X, Y) == E.Plant;
                        // Land links already test ground occupancy. Air links
                        // ignore buildings, but parking paths cannot do so.
                        if (!Apron && (!PlantLink(R, From->X, From->Y, X, Y) || (R.Air && PlantAt(X, Y))))
                            continue;
                        Prev.emplace(C, From);
                        Pending.push_back(C);
                    }
            }
            return Prev.contains(Goal);
        };
        const auto* Goal = RingSite(Data, *Origin, World.Frame, [&](const FCell* C) {
            const int K = Key(C->X, C->Y);
            return !Claims.contains(K) && !World.Minerals.contains(K) && Open(C) && Reach(C);
        });
        if (!Goal)
            for (const auto* C : Pending)
                if (C != Origin && Open(C) && !Claims.contains(Key(C->X, C->Y)))
                {
                    Goal = C;
                    break;
                }
        if (!Goal) return Retry(12);
        const auto CanCross = [&](const FCell* From, const FCell* To) {
            const auto It = Claims.find(Key(To->X, To->Y));
            return (It == Claims.end() || !It->second.Full) && PlantLink(R, From->X, From->Y, To->X, To->Y);
        };
        if (!R.Foot || R.Air || !WalkOutPath(Data, Origin, Goal, CanCross, Path))
            for (const auto* C = Goal; C != Origin; C = Prev.at(C)) Path.push_back(Key(C->X, C->Y));
    }

    if (Path.empty()) return Retry(12);
    const int K = Path.back();
    const auto* C = Data.Cell(K % 512, K / 512);
    if (!C || (!R.Air && PlantAt(C->X, C->Y) != E.Plant && !PlantLink(R, Origin->X, Origin->Y, C->X, C->Y)))
    {
        Path.clear();
        return;
    }
    FSpot Step{float(C->X), float(C->Y)};
    if (R.Foot && !FootSpot(Random, A, *C, Claims[K], Step)) return Retry(4);
    E.HasStep = true;
    E.StepX = Step.X;
    E.StepY = Step.Y;
    const double DX = Step.X - A.X, DY = Step.Y - A.Y;
    const double Angle = std::atan2((DY + DX) * .5, DX - DY);
    A.Direction = AtlasHeading(int(std::floor(Angle * 8 / std::numbers::pi + .5)) + 16);
    A.Moving = true;
}
} // namespace Maho::Skirmish
