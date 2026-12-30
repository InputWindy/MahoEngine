#include "Model/Match.h"

#include <algorithm>
#include <cmath>

namespace Maho::Skirmish
{
bool FView::Known(const FCatalog& Data, const FCell& Cell) const
{
    if (Revealed) return true;
    const auto* Canonical = Data.Cell(Cell.X, Cell.Y);
    if (!Canonical) return false;
    const auto Index = static_cast<std::size_t>(Canonical - Data.Cells.data());
    return Index < Explored.size() && Explored[Index] != 0;
}

bool FView::Visible(const FCatalog& Data, const FActor& A) const
{
    // orders.js seen: a visible silhouette need not be a valid target.
    return VisibleTerrain(Data, A) && Detected(Data, A, 0);
}

const FActor* Actor(const FView& View, int Serial)
{
    for (const auto& A : View.Actors)
        if (A.Serial == Serial && A.HP > 0) return &A;
    return nullptr;
}

std::string_view TurretWeapon(const FRule& R, const FActor& A, bool Elite)
{
    if (R.Weapons.empty()) return {};
    const auto Slot = std::size_t(A.IFVMode);
    if (Elite && Slot < R.EliteWeapons.size() && !R.EliteWeapons[Slot].empty()) return R.EliteWeapons[Slot];
    if (Slot < R.Weapons.size() && !R.Weapons[Slot].empty()) return R.Weapons[Slot];
    return R.Weapons.front();
}

bool BareBeach(const FCell& Cell)
{
    // Both an intact low road and a bridge deck suppress the land type.
    return Cell.Land == 10 && !Cell.Bridge;
}

bool Traversable(const FRule& Unit, const FCell* Cell)
{
    if (!Cell || !Cell->Inside) return false;
    if (Unit.Air) return true;
    if (Unit.Amphibious) return Cell->Walk || Cell->Water;
    if (BareBeach(*Cell)) return false;
    return Unit.Boat ? Cell->Water : Cell->Walk;
}

bool HospitalPatient(const FCatalog& Data, const FActor& A, const FActor& B)
{
    const auto& R = Data.Rules[A.Type];
    const auto& T = Data.Rules[B.Type];
    return A.Team >= 0 && A.Team == B.Team && T.Hospital && B.HP > 0 && !B.Selling && !B.Build &&
           R.Foot && !R.Air && !A.Riding && A.HP > 0 && A.HP < R.Strength && (!T.Ammo || B.Ammo != 0);
}

bool ServicePair(const FCatalog& Data, const FActor& A, const FActor& B)
{
    const auto& R = Data.Rules[A.Type];
    const auto& T = Data.Rules[B.Type];
    return R.Kind == 'V' && !R.Air && !R.BalloonHover && T.UnitRepair &&
           (R.ServiceAmphibious || R.Boat == T.Boat);
}

bool CanRedeem(const FCatalog& Data, const FActor& A, const FOrders& Job, const FActor* Facility)
{
    // Job.Moving describes the order, whereas A.Moving records actual motion.
    // A positive contact timer belongs only to the vehicle admitted for service.
    if (!Job.Interact || Job.Wait <= 0 || !Job.Target || !Facility || Job.Target != Facility->Serial ||
        A.Team < 0 || A.HP <= 0 || A.Riding || A.Moving || A.Build || A.Selling ||
        Facility->Team != A.Team || Facility->HP <= 0 || Facility->Riding || Facility->Build || Facility->Selling)
        return false;
    return ServicePair(Data, A, *Facility) &&
           std::hypot(A.X - Facility->X, A.Y - Facility->Y) <= Data.Rules[Facility->Type].Radius + .98f;
}

bool CanSell(const FCatalog& Data, const FView& View, const FActor& A)
{
    if (A.Team != 0 || A.HP <= 0 || A.Riding) return false;
    const auto& R = Data.Rules[A.Type];
    if (R.Building) return R.Sellable && !A.Build && !A.Selling;
    const auto It = View.PlayerOrders.find(A.Serial);
    if (It == View.PlayerOrders.end()) return false;
    return CanRedeem(Data, A, It->second, Actor(View, It->second.Target));
}

bool CanMend(const FCatalog& Data, const FActor& A, const FActor& B)
{
    const auto& R = Data.Rules[A.Type];
    const auto& T = Data.Rules[B.Type];
    if (R.Weapons.empty() || R.Building || T.Building || T.Kind != 'V' || T.Air || T.Organic || T.Boat ||
        A.Team < 0 || A.Team != B.Team || A.Serial == B.Serial || A.Riding || B.Riding || B.Build ||
        A.HP <= 0 || B.HP <= 0 || (B.HP >= T.Strength && !B.Parasite))
        return false;
    const int Step = R.Cost * Data.VeteranRatio;
    return TurretWeapon(R, A, Step > 0 && A.Experience >= 2 * Step) == "RepairBullet";
}

bool CanReleaseByWave(const FCatalog& Data, const FActor& A, const FActor& B)
{
    if (!B.Parasite || A.Team < 0 || A.Team != B.Team || A.Serial == B.Serial ||
        A.HP <= 0 || B.HP <= 0 || A.Riding || B.Riding || Data.Rules[A.Type].Building)
        return false;
    const auto* W = Data.Weapon(Data.Rules[A.Type].Primary);
    return W && W->Sonic;
}

bool CanInteract(const FCatalog& Data, const FActor& A, const FActor& B)
{
    if (A.Serial == B.Serial || A.HP <= 0 || B.HP <= 0 || A.Riding || B.Riding || B.Build)
        return false;
    const auto& R = Data.Rules[A.Type];
    const auto& T = Data.Rules[B.Type];
    if (R.Building || A.Team < 0) return false;
    if (CanReleaseByWave(Data, A, B) || CanMend(Data, A, B)) return true;
    // A selling coil skips its own combat visit but can still be targeted
    // by a charger until the sale removes it (orders.js friendlyRole).
    if (R.Secondary == "AssaultBolt" && T.Overpowerable && A.Team == B.Team) return true;
    if (B.Selling) return false;
    if (T.CanBeOccupied && R.Occupier && (B.Team < 0 || B.Team == A.Team))
        return B.HP * 2 > T.Strength && B.Passengers.size() < T.MaxOccupants;
    if (HospitalPatient(Data, A, B)) return true;
    if (R.Engineer && T.Building && !T.Wall)
    {
        if (T.CanBeOccupied) return (B.Team < 0 || A.Team == B.Team) && B.HP < T.Strength;
        return B.Team == A.Team ? B.HP < T.Strength : T.Capturable;
    }
    if (A.Team != B.Team) return false;
    if (ServicePair(Data, A, B)) return A.HP < R.Strength || A.Parasite;
    return !R.Air && !R.Boat && A.Passengers.empty() &&
           R.Size <= T.SizeLimit && R.Size + B.Taken <= T.Passengers;
}

bool Available(const FCatalog& Data, const FView& V, const FOptions& Options, int Team, int Type)
{
    if (Type < 0 || Type >= static_cast<int>(Data.Rules.size())) return false;
    const auto& R = Data.Rules[Type];
    const auto& H = V.Houses[Team];
    if (R.Cost <= 0 || R.TechLevel < 0 || !R.Allows(H.Country) || R.Disabled ||
        (R.StolenAllied && !H.Espionage[1]) || (R.StolenSoviet && !H.Espionage[2]))
        return false;
    if (R.Building && std::none_of(Data.Factions.begin(), Data.Factions.end(),
                                   [&](const auto& Side) { return H.Tech.contains(Side.Yard); }))
        return false;
    if (R.Foot && !H.Tech.contains("BARRACKS")) return false;
    if (R.Kind == 'V' && !R.Boat && !H.Tech.contains("FACTORY")) return false;
    if (R.Kind == 'A' && !H.Tech.contains("RADAR")) return false;
    if (R.Boat && !R.Building && !H.Tech.contains("CAYARD") && !H.Tech.contains("GAYARD") &&
        !H.Tech.contains("NAYARD"))
        return false;
    // opponent.js aiGuardPermit is limited to the computer's construction yard.
    const bool ComputerPlant = Team != 0 && H.Computer && FactionIndex(H.Country) == 0 && R.Id == "NAPOWR" &&
                               H.Tech.contains(Data.Factions[0].Yard);
    if (!ComputerPlant)
        for (const auto& K : R.Prerequisites)
            if (!H.Tech.contains(K)) return false;
    const auto* Special = Data.Special(R.SuperWeapon);
    if (!Options.Super && Special && Special->Disableable) return false;
    if (R.BuildLimit > 0 || R.AirportBound)
    {
        const auto Counts = [&](int Id) { return R.AirportBound ? Data.Rules[Id].AirportBound : Id == Type; };
        int Count = 0;
        for (const auto& A : V.Actors)
            if (A.Team == Team && A.HP > 0 && Counts(A.Type)) ++Count;
        for (const auto& J : H.Queues.at(R.Lane))
            if (Counts(J.Type)) ++Count;
        if (Count >= (R.AirportBound ? H.Docks : R.BuildLimit)) return false;
    }
    return true;
}

std::vector<int> ProductionList(const FCatalog& Data, const FView& View, const FOptions& Options, int Team, int Tab)
{
    const auto& H = View.Houses.at(Team);
    std::vector<int> Result;
    for (const int Type : Data.ProductionOrder.at(H.Country).at(Tab))
    {
        const auto& Queue = H.Queues.at(Data.Rules[Type].Lane);
        // Queued items stay visible after a prerequisite is lost or the cap is reached.
        if (Available(Data, View, Options, Team, Type) ||
            std::any_of(Queue.begin(), Queue.end(), [Type](const FJob& Job) { return Job.Type == Type; }))
            Result.push_back(Type);
    }
    return Result;
}

namespace
{
bool NearShore(const FCatalog& Data, const FCell& Cell)
{
    for (int X = Cell.X - 1; X <= Cell.X + 1; ++X)
        for (int Y = Cell.Y - 1; Y <= Cell.Y + 1; ++Y)
        {
            if (X == Cell.X && Y == Cell.Y) continue;
            const auto* Other = Data.Cell(X, Y);
            if (Other && Other->Inside && Other->Walk && !Other->Water) return true;
        }
    return false;
}

std::string_view GroundIssue(const FView& V, const FRule& R, const FCell* C, int Height)
{
    if (!C || !C->Inside) return "超出地圖範圍";
    const int K = Key(C->X, C->Y);
    if (V.Crates.contains(K)) return "有工具箱擋住地基";
    if (R.Boat) return C->Water ? "" : "需要水面";
    if (V.Minerals.contains(K)) return "礦區無法建造";
    if (C->Water) return "需要陸地";
    // Imported Build excludes low roads and fences. A depleted ore cell can
    // become buildable while the catalog retains its opening mineral count.
    if (C->H != Height || (!C->Build && !(C->Ore && C->OreFloor))) return "需要平坦空地";
    return {};
}

// A null preview is the placement search used by the AI and deployment.
// It never allocates and can reject a plot at the first obstructed tile.
bool CheckFoundation(const FCatalog& Data, const FView& V, int Team, const FRule& R, int X, int Y,
                     int Ignore, std::vector<FPlotTile>* Preview)
{
    const auto* Center = Data.Cell(X, Y);
    if (!R.Building || !Center) return false;
    const int Left = X - (R.Width - 1) / 2, Top = Y - (R.Height - 1) / 2;
    const int Reach = R.Adjacent + 1;
    bool Clear = true, Linked = Ignore != 0, Shore = !R.Boat;
    if (Preview) Preview->reserve(R.Width * R.Height);
    // world.js footprint visits X first, retaining missing cells at the edge.
    for (int I = 0; I < R.Width; ++I)
        for (int J = 0; J < R.Height; ++J)
        {
            const auto* C = Data.Cell(Left + I, Top + J);
            const auto Reason = GroundIssue(V, R, C, Center->H);
            if (!Reason.empty())
            {
                if (!Preview) return false;
                Clear = false;
            }
            if (!Shore && C) Shore = NearShore(Data, *C);
            if (Preview) Preview->push_back({C, Reason});
        }
    if (!Shore && !Preview) return false;

    // Scan actors once for both the base link and occupied parts of the plot.
    // An overlap takes precedence over mobile units, crates and terrain.
    constexpr std::string_view Overlap = "與其他建築重疊";
    for (const auto& A : V.Actors)
    {
        if (A.HP <= 0 || A.Riding || (Ignore && A.Serial == Ignore)) continue;
        const auto& T = Data.Rules[A.Type];
        if (T.Air) continue;
        const int W = T.Building ? T.Width : 1, H = T.Building ? T.Height : 1;
        const int DX = int(std::round(A.X)) - (W - 1) / 2 - Left;
        const int DY = int(std::round(A.Y)) - (H - 1) / 2 - Top;
        const int Gap = std::max({DX - R.Width + 1, 1 - DX - W, DY - R.Height + 1, 1 - DY - H});
        if (!Linked && T.Building && !A.Build && T.BaseNormal && !T.Wall && A.Team == Team && Gap <= Reach &&
            std::hypot(A.X - X, A.Y - Y) < Reach + R.Radius + T.Radius + 2)
            Linked = true;
        if (Gap > 0) continue;
        if (!Preview) return false;
        Clear = false;
        for (int I = std::max(0, DX); I < std::min(R.Width, DX + W); ++I)
            for (int J = std::max(0, DY); J < std::min(R.Height, DY + H); ++J)
            {
                auto& Tile = (*Preview)[I * R.Height + J];
                if (Tile.Cell && Tile.Cell->Inside && Tile.Reason != Overlap)
                    Tile.Reason = T.Building ? Overlap : "有部隊擋住地基";
            }
    }
    if (Preview && (!Linked || !Shore))
        for (auto& Tile : *Preview) Tile.Reason = !Linked ? "離基地太遠" : "需要靠近海岸";
    return Clear && Linked && Shore;
}

template <class Emit>
void ExtendWall(const FCatalog& Data, const FView& View, int Team, int Type, int X, int Y, int Ignore, Emit Add)
{
    const auto& Wall = Data.Rules[Type];
    const int Height = Data.Cell(X, Y)->H;
    constexpr int Directions[4][2] = {{0, -1}, {1, 0}, {0, 1}, {-1, 0}};
    for (const auto& [DX, DY] : Directions)
        for (int I = 1; I <= Wall.GuardRange; ++I)
        {
            const auto* C = Data.Cell(X + I * DX, Y + I * DY);
            if (!C || !C->Inside || C->H != Height) break;
            if (std::any_of(View.Actors.begin(), View.Actors.end(), [&](const FActor& A) {
                    return A.Team == Team && A.Type == Type && A.HP > 0 && !A.Selling && !A.Riding &&
                           A.X == C->X && A.Y == C->Y;
                }))
            {
                // Commit a span only when it actually joins a matching wall.
                for (int J = 1; J < I; ++J) Add(Data.Cell(X + J * DX, Y + J * DY));
                break;
            }
            // Only the purchased endpoint needs a link to a base.
            if (!CheckFoundation(Data, View, Team, Wall, C->X, C->Y, Ignore ? Ignore : -1, nullptr)) break;
        }
}
} // namespace

std::vector<FPlotTile> InspectPlot(const FCatalog& Data, const FView& View, int Team, int Type, int X, int Y,
                                  int Ignore)
{
    std::vector<FPlotTile> Preview;
    const auto& R = Data.Rules.at(Type);
    if (CheckFoundation(Data, View, Team, R, X, Y, Ignore, &Preview) && R.Wall)
        ExtendWall(Data, View, Team, Type, X, Y, Ignore, [&](const FCell* C) { Preview.push_back({C, {}}); });
    return Preview;
}

bool CanPlace(const FCatalog& Data, const FView& View, int Team, int Type, int X, int Y, int Ignore)
{
    return CheckFoundation(Data, View, Team, Data.Rules.at(Type), X, Y, Ignore, nullptr);
}

std::vector<const FCell*> WallSpan(const FCatalog& Data, const FView& View, int Team, int Type, int X, int Y)
{
    std::vector<const FCell*> Span;
    if (Data.Rules.at(Type).Wall && CanPlace(Data, View, Team, Type, X, Y))
        ExtendWall(Data, View, Team, Type, X, Y, 0, [&](const FCell* C) { Span.push_back(C); });
    return Span;
}
} // namespace Maho::Skirmish
