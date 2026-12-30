#include "Gameplay/Session.h"

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <set>
#include <sstream>
#include <stdexcept>

namespace Maho::Skirmish
{
void VerifyForce(const FCatalog& Data, const std::filesystem::path& Content)
{
    std::ifstream Input(Content / "force.tsv");
    if (!Input) throw std::runtime_error("missing force.tsv");
    constexpr auto Observer = R"lua(
        Maho.GameplayFeature {
            Name="Observer", Order=10, Before={"Battle"},
            OnFixedTick=function(ctx) end
        }
    )lua";
    const FOptions Options{.Country = 7, .Enemy = 0, .Units = 10, .Crates = false, .Seed = 1};
    FCatalog Golden = Data;
    Golden.LoadMap(0);
    std::unique_ptr<FSession> Game;
    std::set<std::string> Cases;
    std::map<int, int> InitialHP;
    std::string Line, Name;
    int Source{}, End{}, Commands{}, Shots{}, Frames{};
    const auto Check = [&](bool OK, const std::string& Reason) {
        if (!OK) throw std::runtime_error("force " + Name + " " + Reason + " [" + Line + "]");
    };
    while (std::getline(Input, Line))
    {
        std::istringstream Row(Line);
        std::string Tag, Extra;
        Row >> Tag;
        if (Tag == "case")
        {
            Check(!Game || Game->View().Frame == End, "incomplete scenario");
            std::string Id;
            int X4{}, Y4{};
            Check(bool(Row >> Name >> Source >> Id >> X4 >> Y4 >> End) && End > 0 && Cases.insert(Name).second,
                  "invalid case");
            Game.reset();
            Game = std::make_unique<FSession>(Golden, Options, Observer);
            const auto& V = Game->View();
            const auto* Unit = Actor(V, Source);
            Check(Unit && !Unit->Team && Golden.Rules[Unit->Type].Id == Id && Unit->X * 4 == X4 &&
                      Unit->Y * 4 == Y4 && V.Crates.empty(), "opening actor or settings");
            InitialHP.clear();
            for (const auto& A : V.Actors) InitialHP.emplace(A.Serial, A.HP);
        }
        else if (Tag == "order")
        {
            int Frame{}, X{}, Y{}, Target{};
            std::string Kind;
            Check(Game && (Row >> Frame >> Kind >> X >> Y >> Target) && Frame == Game->View().Frame + 1 &&
                      Golden.Cell(X, Y) && (Kind == "force" || Kind == "queue" || Kind == "stop"),
                  "invalid order");
            const auto Action = Kind == "stop" ? EAction::Stop
                                : Kind == "queue" ? EAction::QueueForceAttack : EAction::ForceAttack;
            Game->Send({Action, 0, Source, 0, X, Y, Target});
            ++Commands;
        }
        else if (Tag == "tick")
        {
            int Frame{}, Cooldown{}, Target{}, Point{}, Travel{}, Aim{}, Kills{}, XP{};
            bool Force{};
            std::string Waypoints, Damage;
            Check(Game && (Row >> Frame >> Cooldown >> Force >> Target >> Point >> Waypoints >> Travel >>
                           Aim >> Kills >> XP >> Damage) && Frame == Game->View().Frame + 1 && Frame <= End,
                  "invalid tick");
            Game->Step();
            ++Frames;
            const auto& V = Game->View();
            const auto* Unit = Actor(V, Source);
            Check(Unit && !Unit->Moving && V.Frame == Frame && V.Winner < 0, "actor or clock");
            Check(Unit->Cooldown == Cooldown, "cooldown=" + std::to_string(Unit->Cooldown));
            Check(V.Houses[0].Kills == Kills && Unit->Experience == XP, "friendly fire rewards");

            FOrders Order{};
            if (const auto It = V.PlayerOrders.find(Source); It != V.PlayerOrders.end()) Order = It->second;
            const int Ground = Order.Force && !Order.Target ? Key(Order.X, Order.Y) : -1;
            Check(Order.Force == Force && Order.Target == Target && Ground == Point,
                  "force/target/cell=" + std::to_string(Order.Force) + "/" + std::to_string(Order.Target) +
                  "/" + std::to_string(Ground));
            std::string Queue;
            if (const auto It = V.Waypoints.find(Source); It != V.Waypoints.end())
                for (const int Cell : It->second)
                {
                    if (!Queue.empty()) Queue += ',';
                    Queue += std::to_string(Cell);
                }
            if (Queue.empty()) Queue = "-";
            Check(Queue == Waypoints, "waypoints=" + Queue);

            // Follow the shell independently of the actor's current order.
            // Changing targets or stopping cannot redirect a projectile in flight.
            int Remaining = 0, ProjectileTarget = 0;
            for (const auto& E : V.Effects)
                if (E.Name == "shot" && E.Source == Source && E.Age >= 0)
                {
                    Check(!Remaining && E.Duration > E.Age, "unexpected live projectile");
                    Remaining = E.Duration - E.Age;
                    ProjectileTarget = E.Target;
                    if (E.Age == 0) ++Shots;
                }
            Check(Remaining == Travel && ProjectileTarget == Aim,
                  "flight/target=" + std::to_string(Remaining) + "/" + std::to_string(ProjectileTarget));
            std::string Changed;
            for (const auto& [Id, Before] : InitialHP)
            {
                const auto* A = Actor(V, Id);
                const int HP = A ? A->HP : 0;
                if (HP == Before) continue;
                if (!Changed.empty()) Changed += ',';
                Changed += std::to_string(Id) + ":" + std::to_string(HP);
            }
            if (Changed.empty()) Changed = "-";
            Check(Changed == Damage, "changed HP=" + Changed);
        }
        else Check(false, "unexpected record");
        Check(!(Row >> Extra), "extra fields");
    }
    Check(Input.eof() && Game && Game->View().Frame == End && Cases.size() == 17 && Commands == 26 &&
              Frames == 1292 && Shots == 33, "incomplete reference");
    std::printf("PASS Web force attack: %zu cases, %d orders, %d frames, %d projectiles, friendly damage and queues.\n",
                Cases.size(), Commands, Frames, Shots);

    // The first command kills #7 before a queued order to that same
    // target can run. Test both an empty tail and a valid order after it.
    for (bool Tail : {false, true})
    {
        FSession Session(Golden, Options, Observer);
        Session.Send({EAction::ForceAttack, 0, 8, 0, 31, 53, 7});
        Session.Step();
        Session.Send({EAction::QueueForceAttack, 0, 8, 0, 31, 53, 7});
        if (Tail) Session.Send({EAction::QueueForceAttack, 0, 8, 0, 29, 57});
        Session.Step();
        Check(Session.View().Waypoints.at(8).size() == (Tail ? 2 : 1), "stale target not queued");
        while (Session.View().Frame < 272) Session.Step();
        const auto& V = Session.View();
        Check(!Actor(V, 7) && !V.Waypoints.contains(8), "retained stale target");
        Check(V.PlayerOrders.contains(8) == Tail, "unexpected orders after target removal");
        if (Tail)
        {
            const auto& O = V.PlayerOrders.at(8);
            Check(O.Force && !O.Target && O.X == 29 && O.Y == 57, "lost valid tail");
        }
        Session.Send({EAction::Guard, 0, 8});
        Session.Send({EAction::QueueMove, 0, 8, 0, 29, 57});
        for (int I = 0; I < 40; ++I) Session.Step();
        Check(V.PlayerOrders.at(8).Guard && V.Waypoints.at(8).size() == 1, "queued move interrupted guard");
        Session.Send({EAction::Stop, 0, 8});
        Session.Step();
        Check(!V.PlayerOrders.contains(8) && !V.Waypoints.contains(8), "stop left a queued order");
    }
    std::puts("PASS queues: expired target with and without a tail, guard retention, explicit stop.");
}
} // namespace Maho::Skirmish
