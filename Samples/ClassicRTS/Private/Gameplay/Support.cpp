#include "Gameplay/Battle.h"

#include <algorithm>
#include <cmath>

namespace Maho::Skirmish
{
namespace
{
// flight.js strategicDistance uses 256 map units per cell and retains
// thirteen fraction bits of the squared distance before taking its root.
int RelayDistance(const FCatalog& Data, const FActor& A, const FActor& B)
{
    const auto Height = [&](const FActor& U) {
        const auto* C = Data.Cell(int(std::floor(U.X + .5f)), int(std::floor(U.Y + .5f)));
        return C ? C->H : 0;
    };
    const double X = std::floor((double(A.X) - B.X) * 256 + .5);
    const double Y = std::floor((double(A.Y) - B.Y) * 256 + .5);
    const double Z = (Height(A) - Height(B)) * 104;
    const double Squared = X * X + Y * Y + Z * Z;
    if (!Squared) return 0;
    const double Unit = std::ldexp(1.0, std::ilogb(Squared) - 13);
    return int(std::sqrt(std::floor(Squared / Unit) * Unit));
}
} // namespace

void FBattleFeature::Beam(const FActor& Source, float EndX, float EndY, int Duration, std::string_view Kind)
{
    const auto* Pulse = !World.Visible(Data, Source) ? nullptr : Kind == "charge" ? Data.Weapon("AssaultBolt") :
                        Kind == "mend" ? Data.Weapon("RepairBullet") : nullptr;
    World.Effects.push_back({Source.X, Source.Y, 0, std::string(Kind), Pulse ? Pulse->Report : "",
                             EndX, EndY, Duration, Source.Serial});
}

void FBattleFeature::PollPrism(FActor& Tower, int Target, float X, float Y)
{
    auto& Charge = Tower.Prism;
    if (!Charge.Active) Charge = {.Target = Target, .X = X, .Y = Y, .Active = true};
    const auto& Rule = Type(Tower);
    const auto* Secondary = Data.Weapon(Rule.Secondary);
    FActor* Relay = nullptr;
    if (Rule.Id == Data.PrismType && Secondary && Charge.Providers < Data.PrismSupportMax)
    {
        int Best = int(Secondary->Range * 256) + 1;
        const auto Alive = [&](int Serial) {
            return Serial && Live.contains(Serial) && Get(Serial).HP > 0 && !Get(Serial).Riding;
        };
        for (const auto& [Id, Entity] : Live)
        {
            auto& A = Get(Id);
            if (Id == Tower.Serial || A.Team != Tower.Team || A.Type != Tower.Type ||
                A.HP <= 0 || A.Riding || A.Build || A.Selling || A.Cooldown || A.Prism.Active) continue;
            const auto& O = Orders(Id);
            const auto Route = Routes.find(Id);
            if (O.Target || O.Force || (Route != Routes.end() && Alive(Route->second.Focus))) continue;
            const int D = RelayDistance(Data, Tower, A);
            if (D >= Best) continue;
            Best = D;
            Relay = &A;
        }
    }
    // One request per visit. A relay appearing later in the actor order
    // will consume its first countdown step during this same tick.
    if (Relay)
    {
        ++Charge.Providers;
        Relay->Prism = {.Left = Data.PrismDelay, .X = Tower.X, .Y = Tower.Y, .Active = true, .Relay = true};
    }
    else Charge.Left = Data.PrismDelay;
}

int FBattleFeature::VisitPrism(FActor& Tower, const FActor* Target, const FCell* Point)
{
    auto& Charge = Tower.Prism;
    if (Charge.Relay)
    {
        if (--Charge.Left == 0)
        {
            Beam(Tower, Charge.X, Charge.Y, Data.PrismSupportDuration, "support");
            Tower.Cooldown = Data.PrismSupportDelay;
            Tower.FiringUntil = World.Frame + Data.PrismSupportDuration;
            Charge = {};
        }
        return 0;
    }
    const auto* W = WeaponFor(Tower, Target, Point);
    const bool Same = Target ? Target->Serial == Charge.Target :
        Point && !Charge.Target && Point->X == Charge.X && Point->Y == Charge.Y;
    const float X = Target ? Target->X : Charge.X, Y = Target ? Target->Y : Charge.Y;
    if (!Same || !W || W->Id != "PrismShot" ||
        std::hypot(X - Tower.X, Y - Tower.Y) > W->Range + (Target ? Type(*Target).Radius : 0.f))
    {
        Charge = {};
        return 0;
    }
    if (!Charge.Left)
    {
        PollPrism(Tower, Charge.Target, X, Y);
        return 0;
    }
    if (--Charge.Left > 0) return 0;
    const int Factor = int(256 * (1 + Data.PrismSupportModifier * Charge.Providers));
    Charge = {};
    return Factor;
}

void FBattleFeature::SplitBeam(const FImpact& Shot, float X, float Y)
{
    const auto& W = *Shot.Weapon;
    if (!W.ShrapnelCount || Shot.Depth >= 2 || (!Shot.Target && !Shot.GroundPoint)) return;
    const auto* Child = Data.Weapon(W.ShrapnelWeapon);
    if (!Child) return;
    std::vector<std::pair<double, int>> Choices;
    const int Team = Live.contains(Shot.Source) ? Get(Shot.Source).Team : Shot.Team;
    for (const auto& [Id, Entity] : Live)
    {
        const auto& A = Get(Id);
        const auto& R = Type(A);
        if (Id == Shot.Target || A.Team < 0 || A.Team == Team || A.HP <= 0 || A.Riding ||
            R.Air || Child->Versus(R.Armor) <= 0) continue;
        const double D = std::hypot(double(A.X) - X, double(A.Y) - Y);
        if (D <= double(Child->Range) + R.Radius) Choices.emplace_back(D, Id);
    }
    std::sort(Choices.begin(), Choices.end());
    FActor Origin;
    Origin.Serial = Shot.Target;
    Origin.X = X;
    Origin.Y = Y;
    for (int I = 0; I < std::min(W.ShrapnelCount, int(Choices.size())); ++I)
    {
        const auto& To = Get(Choices[I].second);
        if (Child->LaserDuration > 0) Beam(Origin, To.X, To.Y, Child->LaserDuration, "split");
        Impacts.push_back({World.Frame + 1, Team, Shot.Source, To.Serial, To.X, To.Y, Child,
                           Child->Damage, -1, false, Shot.Depth + 1});
    }
}
} // namespace Maho::Skirmish
