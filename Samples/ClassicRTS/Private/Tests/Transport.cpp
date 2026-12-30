#include "Gameplay/Session.h"

#include <cmath>
#include <cstdio>
#include <stdexcept>

namespace Maho::Skirmish
{
void VerifyTransport(const FCatalog& Data)
{
    // A small isolated fixture puts the supplied chassis, infantry and a
    // garrisonable building in sight. All actions below go through the game.
    FCatalog Fixture = Data;
    Fixture.Factions[0].Tank = "BGGY";
    Fixture.CivicSites = {{"CAMIAM04", 32, 59, 0, 256}, {"CAMIAM04", 32, 57, 0, 128}};
    constexpr auto Observer = R"lua(
        Maho.GameplayFeature {
            Name="Observer", Order=10, Before={"Battle"},
            OnFixedTick=function(ctx) end
        }
    )lua";
    // world.js, seed 16: budget 850 buys a BGGY and three PLA. Use
    // the closest infantry rather than relying on the final spawn ID.
    FSession Game(Fixture, {.Country = 7, .Enemy = 8, .Units = 2, .Crates = false, .Seed = 16}, Observer);
    const auto& V = Game.View();
    const auto Check = [&](bool Ok, std::string_view Reason) {
        if (!Ok) throw std::runtime_error("transport frame " + std::to_string(V.Frame) + " " + std::string(Reason));
    };
    const auto Lookup = [&](int Serial) -> const FActor& {
        const auto* A = Actor(V, Serial);
        Check(A != nullptr, "missing actor");
        return *A;
    };
    int Vehicle = 0, Soldier = 0, Hut = 0, Damaged = 0;
    for (const auto& A : V.Actors)
    {
        const auto& R = Fixture.Rules[A.Type];
        if (!A.Team && R.Id == "BGGY") Vehicle = A.Serial;
        if (R.Civic && A.HP == R.Strength) Hut = A.Serial;
        if (R.Civic && A.HP < R.Strength) Damaged = A.Serial;
    }
    Check(Vehicle && Hut && Damaged, "fixture deployment");
    const auto& Carrier = Lookup(Vehicle);
    float Best = 4.f;
    for (const auto& A : V.Actors)
    {
        if (A.Team || Fixture.Rules[A.Type].Id != "PLA") continue;
        const auto Distance = std::hypot(A.X - Carrier.X, A.Y - Carrier.Y);
        if (Distance >= Best) continue;
        Best = Distance;
        Soldier = A.Serial;
    }
    Check(Soldier != 0, "infantry near transport");
    const auto Weapon = [&] { return TurretWeapon(Fixture.Rule("BGGY"), Lookup(Vehicle), false); };
    const auto Board = [&](int Target) {
        const auto& A = Lookup(Target);
        Game.Send({EAction::Attack, 0, Soldier, 0, int(A.X), int(A.Y), Target});
        for (int I = 0; I < 320 && Actor(V, Soldier); ++I) Game.Step();
        Check(!Actor(V, Soldier) && Lookup(Target).Passengers.size() == 1 &&
                  Lookup(Target).Passengers[0] == Soldier, "boarding");
    };
    const auto Unload = [&](int Target) {
        Game.Send({EAction::Deploy, 0, Target});
        Game.Step();
        Check(Actor(V, Soldier) && !Lookup(Soldier).Riding && Lookup(Target).Passengers.empty(), "unloading");
    };
    Check(!CanInteract(Fixture, Lookup(Soldier), Lookup(Damaged)), "half-health structure");
    Check(CanInteract(Fixture, Lookup(Soldier), Lookup(Vehicle)) && Weapon() == "HoverMissile", "empty IFV");
    Game.Send({EAction::Deploy, 0, Soldier});
    Game.Step();
    Check(Lookup(Soldier).Stance && Lookup(Soldier).DeployAt == V.Frame, "infantry deployment");
    Board(Vehicle);
    Check(Weapon() == "CRM60" && Lookup(Vehicle).Taken == 1, "first passenger selects turret");
    Game.Send({EAction::Move, 0, Vehicle, 0, 32, 61});
    for (int I = 0; I < 120; ++I) Game.Step();
    Check(std::hypot(Lookup(Vehicle).X - 32, Lookup(Vehicle).Y - 61) < .2f, "vehicle moved with passengers");
    Unload(Vehicle);
    Check(Weapon() == "HoverMissile" && !Lookup(Soldier).Stance, "turret reset");
    Board(Hut);
    Check(Lookup(Hut).Team == 0 && Lookup(Hut).CivicImage == 0, "garrison");
    Unload(Hut);
    Check(Lookup(Hut).Team == -1, "neutral after evacuation");

    FActor Engineer = Lookup(Soldier);
    Engineer.Type = int(&Fixture.Rule("SENGINEER") - Fixture.Rules.data());
    auto Chassis = Lookup(Vehicle);
    Chassis.IFVMode = Fixture.Rule("SENGINEER").IFVMode;
    Check(TurretWeapon(Fixture.Rule("BGGY"), Chassis, true) == "RepairBullet", "engineer IFV");
    Check(CanInteract(Fixture, Engineer, Lookup(Damaged)), "restore civic structure");
    Chassis.Taken = Fixture.Rule("BGGY").Passengers;
    Check(!CanInteract(Fixture, Engineer, Chassis), "capacity");
    std::puts("PASS transport: infantry stance, boarding, IFV weapon, unload, civilian garrison and limits.");
    FCatalog RadMap = Data;
    RadMap.Factions[0].Inf = "DESO";
    FSession Radiation(RadMap, {.Country = 7, .Enemy = 8, .Units = 2, .Crates = false, .Seed = 1}, Observer);
    const auto& State = Radiation.View();
    int Desolator = 0, Tank = 0;
    for (const auto& A : State.Actors)
    {
        if (A.Team) continue;
        if (RadMap.Rules[A.Type].Id == "DESO") Desolator = A.Serial;
        if (RadMap.Rules[A.Type].Id == "LTNK") Tank = A.Serial;
    }
    const auto HP = [&](int Id) { return Actor(State, Id) ? Actor(State, Id)->HP : 0; };
    Check(Desolator && Tank, "radiation fixture");
    // The ring places the tank 3.758 cells away, where the first pulse
    // would round to zero. Drive one tile closer via a normal move order.
    const auto* Unit = Actor(State, Tank);
    const auto* Source = Actor(State, Desolator);
    Check(Unit && Source && Unit->X == 31 && Unit->Y == 53 && Source->X == 31.25f && Source->Y == 56.75f,
          "Web radiation starting positions");
    Radiation.Send({EAction::Move, 0, Tank, 0, 31, 54});
    Radiation.Send({EAction::Deploy, 0, Desolator});
    for (int I = 0; I < 15; ++I) Radiation.Step();
    Check(State.Radiation.size() == 1 && State.Radiation[0].Radius == 4 &&
              State.Radiation[0].End == 501 && HP(Tank) == RadMap.Rule("LTNK").Strength,
          "pollution area before first pulse");
    Radiation.Step();
    Check(HP(Tank) == RadMap.Rule("LTNK").Strength - 2 && HP(Desolator) == RadMap.Rule("DESO").Strength,
          "pollution damage and immunity");
    while (State.Frame < 61 && State.Winner < 0) Radiation.Step();
    Check(State.Radiation.size() == 1 && State.Radiation[0].End == 561, "same-site renewal");
    Radiation.Send({EAction::Deploy, 0, Desolator});
    while (State.Frame < 561 && State.Winner < 0) Radiation.Step();
    Check(State.Radiation.empty(), "pollution expiration");
    std::puts("PASS radiation: deployment, delay, damage, immunity, refresh and expiration.");
}
} // namespace Maho::Skirmish
