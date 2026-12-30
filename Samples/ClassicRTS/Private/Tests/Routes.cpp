#include "Gameplay/Session.h"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <stdexcept>

namespace Maho::Skirmish
{
void VerifyRoutes(const FCatalog& Data)
{
    const auto Check = [](bool OK, const char* Label) {
        if (!OK) throw std::runtime_error(std::string("route: ") + Label);
    };
    constexpr auto Observer = R"lua(
        Maho.GameplayFeature {Name="Observer",Order=10,Before={"Battle"},OnFixedTick=function(ctx) end}
    )lua";
    const FOptions Settings{.Country = 7, .Enemy = 0, .Units = 10, .Crates = false, .Seed = 1};
    FSession Session(Data, Settings, Observer);
    const auto& V = Session.View();
    const int Id = 8;
    const auto Node = [&](int Y, bool Start, bool Loop = false) {
        FCommand C{EAction::QueueMove, 0, Id, 0, 31, Y};
        C.Planned = true;
        C.RouteStart = Start;
        C.Loop = Loop;
        Session.Send(C);
    };
    Check(Actor(V, Id) && Actor(V, Id)->X == 31 && Actor(V, Id)->Y == 57, "opening tank");
    Session.Send({EAction::Guard, 0, Id});
    Node(58, true);
    Node(56, true);
    Node(55, false, true);
    Node(54, false, true);
    Check(V.PlayerOrders.empty() && V.Waypoints.empty(), "eager execution");
    Session.Step();
    Check(V.Waypoints.at(Id) == std::vector<int>{Key(31,55), Key(31,54)} &&
          V.PlayerOrders.at(Id).Y == 56, "latest plan replaces guard and previous plan");
    std::vector<int> Starts{56};
    for (int I = 0; I < 350 && Starts.size() < 7; ++I)
    {
        Session.Step();
        if (V.PlayerOrders.contains(Id))
        {
            const auto& O = V.PlayerOrders.at(Id);
            if (O.Moving && O.Y != Starts.back()) Starts.push_back(O.Y);
        }
    }
    Check(Starts == std::vector<int>{56,55,54,55,54,55,54} && V.Waypoints.at(Id).size() == 2,
          "loop should repeat only the suffix");
    Session.Send({EAction::Stop, 0, Id});
    Session.Step();
    Check(!V.PlayerOrders.contains(Id) && !V.Waypoints.contains(Id), "loop stopped");
    Node(56, true);
    Session.Send({EAction::Stop, 0, Id});
    Session.Step();
    Check(!V.PlayerOrders.contains(Id) && !V.Waypoints.contains(Id), "stop supersedes pending plan");
    Session.Send({EAction::Move, 0, Id, 0, 31, 58});
    Node(56, true);
    Session.Step();
    Check(V.PlayerOrders.at(Id).Y == 58 && V.Waypoints.at(Id) == std::vector<int>{Key(31,56)},
          "in-flight move lost");
    Session.Send({EAction::ForceAttack, 0, Id, 0, 31, 54});
    Session.Step();
    Node(57, true);
    Session.Step();
    Check(V.PlayerOrders.contains(Id) && !V.PlayerOrders.at(Id).Force &&
          V.PlayerOrders.at(Id).Y == 57, "point fire not replaced");
    std::puts("PASS delivery: replace, defer, append, stop before dispatch and three partial patrol cycles.");

    FSession Formation(Data, Settings, Observer);
    for (int Tank : {7, 8})
    {
        for (int Y : {56, 55})
        {
            FCommand C{EAction::QueueMove, 0, Tank, 0, 31, Y};
            C.Planned = true;
            C.RouteStart = Y == 56;
            Formation.Send(C);
        }
    }
    Formation.Step();
    const auto& F = Formation.View();
    const auto First = F.Waypoints.at(7).at(0), Second = F.Waypoints.at(8).at(0);
    Check(First == Key(31,55) && Second == Key(30,55), "stable assignment for the second leg");
    int Reached[2]{};
    for (int I = 0; I < 250 && (!Reached[0] || !Reached[1]); ++I)
    {
        Formation.Step();
        for (int N = 0; N < 2; ++N)
        {
            const auto* A = Actor(F, 7 + N);
            const int Destination = N ? Second : First;
            if (!Reached[N] && A && std::hypot(A->X - Destination % 512, A->Y - Destination / 512) < .1)
                Reached[N] = F.Frame;
        }
    }
    Check(Reached[0] && Reached[1] && Reached[0] != Reached[1], "individual arrival ticks");
    std::printf("PASS formation: distinct endpoints, arrivals on ticks %d and %d.\n", Reached[0], Reached[1]);

    // Give the test tank a two-round weapon. A stop between rounds must
    // leave the first shell in flight but prevent the second shot.
    FCatalog Land = Data;
    auto& R = Land.Rules.at(Actor(V, Id)->Type);
    auto& Weapon = Land.Weapons.at(R.Primary);
    Weapon.Burst = 2;
    R.BurstDelays[0] = 4;
    for (bool Stop : {false, true})
    {
        FSession Game(Land, Settings, Observer);
        Game.Send({EAction::ForceAttack, 0, Id, 0, 27, 57, 6});
        Game.Step();
        Check(Actor(Game.View(), Id)->Cooldown == 4, "per-round pause");
        if (Stop) Game.Send({EAction::Stop, 0, Id});
        for (int I = 0; I < 13; ++I) Game.Step();
        Check(Actor(Game.View(), 6)->HP == (Stop ? 910 : 820), "cancel a burst between rounds");
    }
    std::puts("PASS burst: first shell retained, second round requires a live firing order.");
}
} // namespace Maho::Skirmish
