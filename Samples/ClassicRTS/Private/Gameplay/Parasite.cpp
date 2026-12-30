#include "Gameplay/Battle.h"
#include "Gameplay/Scoring.h"

#include <algorithm>
#include <cmath>

namespace Maho::Skirmish
{
void FBattleFeature::AttachParasite(int Id, int HostId, const FWeapon& Weapon)
{
    auto& A = Get(Id);
    auto& Host = Get(HostId);
    if (Host.Parasite || Type(Host).Building) return;
    if (!Weapon.Report.empty() && World.Visible(Data, Host))
        World.Effects.push_back({Host.X, Host.Y, 0, "report", Weapon.Report, 0, 0, 4, Id});
    if (Type(Host).Foot)
    {
        ApplyDamage(HostId, A.Team, Id, Weapon, 2 * Type(Host).Strength);
        return;
    }
    // Unlike a passenger, the attacking actor consumes no transport slot,
    // keeps its team and can be killed separately at a service facility.
    Orders(Id) = {};
    Routes.erase(Id);
    Waypoints.erase(Id);
    A.Moving = false;
    A.Clearance = -1;
    A.Riding = HostId;
    Host.Parasite = Id;
    Host.BiteAt = World.Frame + Weapon.Reload;
    if (Weapon.Culling) Host.Moving = false;
    World.Effects.push_back({Host.X, Host.Y, 0, "hit", "", 0, 0, 10});
}

void FBattleFeature::DetachParasite(int HostId, bool Destroy)
{
    auto& Host = Get(HostId);
    const int Id = Host.Parasite;
    Host.Parasite = Host.BiteAt = 0;
    if (!Id || !Live.contains(Id)) return;
    auto& A = Get(Id);
    const auto* Exit = Destroy || A.HP <= 0 ? nullptr : FreeExit(A, Host, 3);
    A.Riding = 0;
    if (!Exit)
    {
        if (A.Team >= 0) CreditLoss(World.Houses[A.Team], Type(A));
        A.HP = 0;
        A.Consumed = true;
        World.Effects.push_back({Host.X, Host.Y, 0, "blast", "", 0, 0, 17});
        return;
    }
    A.X = float(Exit->X);
    A.Y = float(Exit->Y);
    A.LastSightCell = -1;
    A.Moving = false;
    Orders(Id) = {};
    Routes.erase(Id);
    Waypoints.erase(Id);
    if (const auto* W = Data.Weapon(Type(A).Primary)) A.Cooldown = W->Reload;
}

bool FBattleFeature::VisitParasite(int HostId)
{
    auto& Host = Get(HostId);
    const int Id = Host.Parasite;
    auto& A = Get(Id);
    // The first delay is the weapon actually fired. Later bites always use
    // the base weapon, even if the attacker has been promoted.
    const auto* W = Data.Weapon(Type(A).Primary);
    if (!W || A.HP <= 0 || World.Houses[A.Team].DefeatFrame)
    {
        DetachParasite(HostId, true);
        return false;
    }
    A.X = Host.X;
    A.Y = Host.Y;
    if (World.Frame >= Host.BiteAt)
    {
        Host.BiteAt = World.Frame + W->Reload;
        ApplyDamage(HostId, A.Team, Id, *W, W->Damage);
        World.Effects.push_back({Host.X, Host.Y, 0, "hit", "", 0, 0, 10});
    }
    return Host.HP <= 0 || W->Paralyzes;
}

void FBattleFeature::AdvanceWave(const FImpact& Shot)
{
    if (!Live.contains(Shot.Source) || World.Frame - Shot.Wave.Start > 101) return;
    const auto& Source = Get(Shot.Source);
    if (Source.HP <= 0 || Source.Riding) return;
    auto Next = Shot;
    auto& W = Next.Wave;
    const auto& Order = Orders(Shot.Source);
    const auto Route = Routes.find(Shot.Source);
    const int Lock = Order.Target ? Order.Target : Route == Routes.end() ? 0 : Route->second.Focus;
    const auto* Target = Live.contains(Shot.Target) ? &Get(Shot.Target) : nullptr;
    const auto* Primary = Data.Weapon(Type(Source).Primary);
    const bool Tracking = Shot.GroundPoint ? Order.Force && !Order.Target && Order.X == W.EndX && Order.Y == W.EndY :
                          Target && Target->HP > 0 && !Target->Riding && Target->Serial == Lock;
    const float X = Target ? Target->X : W.EndX, Y = Target ? Target->Y : W.EndY;
    if (!Tracking || !Primary ||
        std::hypot(Source.X - X, Source.Y - Y) > Primary->Range + (Target ? Type(*Target).Radius : 0.f))
        W.Released = true;

    // Web uses a float stride, accumulated in double precision. The second
    // step is just greater than 0.1, which starts the trailing edge.
    constexpr double Step = double(.05f);
    if (W.Head - W.Tail > .1 || W.Released) W.Draining = true;
    if (!W.Released)
    {
        W.X = Source.X;
        W.Y = Source.Y;
        W.EndX = X;
        W.EndY = Y;
        if (W.Head < 1) W.Head += Step;
        if (W.Head > .98) W.Head = 1;
    }
    if (W.Draining && (W.Tail += Step) >= W.Head) return;
    const auto PX = [&](double F) { return W.X + (double(W.EndX) - W.X) * F; };
    const auto PY = [&](double F) { return W.Y + (double(W.EndY) - W.Y) * F; };
    World.Effects.push_back({float(PX(W.Tail)), float(PY(W.Tail)), 0, "wave", "",
                             float(PX(W.Head)), float(PY(W.Head)), 1, Shot.Source, Shot.Target});

    // The visible segment is short, but a locked wave resamples its entire
    // path. Apply each cell once, in order, so an ejected unit can be hit
    // at a later cell exactly as in the Web combat visit.
    const auto Cell = [&](double F) { return Data.Cell(int(std::floor(PX(F) + .5)), int(std::floor(PY(F) + .5))); };
    const FCell* Previous = Cell(0);
    std::vector<const FCell*> Cells;
    for (double F = W.Released ? W.Tail : Step; F <= W.Head + Step * .5; F += Step)
    {
        const auto* C = Cell(F);
        if (C && C != Previous && std::find(Cells.begin(), Cells.end(), C) == Cells.end()) Cells.push_back(C);
        Previous = C;
    }
    for (const auto* C : Cells)
    {
        const int Building = GroundVictim(C->X, C->Y);
        if (Building && Type(Get(Building)).Building)
            ApplyDamage(Building, Source.Team, Shot.Source, *Shot.Weapon, Shot.Damage);
        for (const auto& [Id, Entity] : Live)
        {
            const auto& A = Get(Id);
            if (Id == Shot.Source || A.HP <= 0 || A.Riding || Type(A).Building || Type(A).Air) continue;
            if (int(std::round(A.X)) == C->X && int(std::round(A.Y)) == C->Y)
                ApplyDamage(Id, Source.Team, Shot.Source, *Shot.Weapon, Shot.Damage);
        }
    }
    Next.Due = World.Frame + 1;
    Impacts.push_back(Next);
}
} // namespace Maho::Skirmish
