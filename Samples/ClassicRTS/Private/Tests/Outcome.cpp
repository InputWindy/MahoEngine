#include "Tests/Smoke.h"

#include <algorithm>
#include <cstdio>
#include <stdexcept>

namespace Maho::Skirmish
{
void VerifyOutcome(const FCatalog& Data)
{
    constexpr auto Observer = R"lua(
        Maho.GameplayFeature {Name="Observer", Order=10, Before={"Battle"}, OnFixedTick=function(ctx) end}
    )lua";
    const auto Check = [](bool OK, const char* Message) {
        if (!OK) throw std::runtime_error(std::string("elimination: ") + Message);
    };
    const auto Advance = [&](FSession& Game, int Frame) {
        while (Game.View().Frame < Frame && Game.View().Winner < 0) Game.Step();
        Check(Game.View().Frame == Frame, "unexpected early stop");
    };
    Check(Data.SavourDelay == 90, "wrong verdict delay");
    // Deploy over frames 1..31 and sell over 32..56. House checks precede
    // building updates, so survivors disappear on frame 57 in fast mode.
    for (bool Fast : {true, false})
    {
        FSession Match(Data, {.Country = 7, .Enemy = 0, .Units = 2, .Crates = false, .Fast = Fast}, Observer);
        const auto& V = Match.View();
        const int Home = V.Houses[0].Home;
        Match.Send({EAction::Deploy, 0, Home});
        Advance(Match, 31);
        Check(Actor(V, Home) && Data.Rules[Actor(V, Home)->Type].Id == "CACNST" && !Actor(V, Home)->Build,
              "deploy first");
        Match.Send({EAction::Sell, 0, Home});
        Advance(Match, 55);
        Check(Actor(V, Home) && Actor(V, Home)->Selling == 1, "sale deadline");
        Match.Step();
        Check(!Actor(V, Home) && !V.Houses[0].DefeatFrame && V.Winner == -1, "early result");
        const auto Friendly = [](const auto& A) { return A.Team == 0; };
        Check(std::any_of(V.Actors.begin(), V.Actors.end(), Friendly), "no surviving troops");
        Match.Step();
        Check(V.Houses[0].DefeatFrame == (Fast ? 57 : 0) && V.Winner < 0, "wrong fast-game condition");
        Check(std::none_of(V.Actors.begin(), V.Actors.end(), Friendly) == Fast, "remove defeated army");
        Advance(Match, 146);
        Check(V.Winner < 0, "loss delay ended early");
        Match.Step();
        Check(V.Winner == (Fast ? 1 : -1), "wrong delayed loss");
    }
    // A factory loss cancels its head in the production phase. Until that
    // phase the allocated structure still sustains a player without a base.
    {
        FCatalog Land = Data;
        Land.Factions[0].Mcv = "CACNST";
        std::erase(Land.BaseUnits, "CMCV");
        FSession Game(Land, {.Country = 7, .Enemy = 0, .Units = 0, .Crates = false}, Observer);
        const auto& V = Game.View();
        const int Power = int(&Land.Rule(Land.Factions[0].Power) - Land.Rules.data());
        Game.Send({EAction::Order, 0, 0, Power});
        Game.Step();
        Check(!V.Houses[0].Queues[0].empty(), "factory head fixture");
        Game.Send({EAction::Deploy, 0, V.Houses[0].Home});
        Game.Step();
        Check(V.Houses[0].Queues[0].empty() && !V.Houses[0].DefeatFrame, "factory head lifetime");
        Game.Step();
        Check(V.Houses[0].DefeatFrame == 3, "factory head cancellation");
    }
    // These single-object starts exercise rare end states without mutating
    // the running simulation or its live ECS components.
    const auto Finish = [&](const char* Player, const char* Rival, bool Fast, int Expected) {
        FCatalog Land = Data;
        Land.Factions[0].Mcv = Player;
        Land.Factions[1].Mcv = Rival;
        FSession Game(Land, {.Country = 7, .Enemy = 0, .Units = 0, .Crates = false, .Fast = Fast}, Observer);
        const auto& V = Game.View();
        Game.Step();
        Check(V.Frame == 1 && V.Winner < 0, "first frame must not finish");
        Check(V.Houses[0].DefeatFrame == int(Expected == 1), "wrong player elimination");
        if (Expected == 0)
        {
            const auto* Former = Actor(V, V.Houses[1].Home);
            const auto& R = Land.Rule(Rival);
            Check(V.Houses[1].DefeatFrame == 1, Rival);
            Check((R.Civic || R.NeedsEngineer) ? Former && Former->Team == -1 : !Former, "defeated side cleanup");
        }
        Advance(Game, 90);
        Check(V.Winner < 0, "early verdict");
        Game.Step();
        Check(V.Winner == Expected, Rival);
    };
    Finish("CMCV", "E1", true, 0);
    Finish("CMCV", "E1", false, -1);
    Finish("CMCV", "GAWALL", false, 0);
    Finish("CMCV", "CAMIAM04", true, 0);
    Finish("CMCV", "CAOILD", false, 0);
    Finish("CMCV", "DMTK", true, 0);
    Finish("CMCV", "DMTK", false, -1);
    Finish("CMCV", "SMCV", true, 0);
    Finish("CMCV", "AMCV", true, -1);
    Finish("PLA", "E1", true, 1);
    // The local player may lose during a pending victory. A later opponent
    // defeat must not reset a pending local loss.
    {
        FCatalog Land = Data;
        Land.Factions[0].Mcv = "CACNST";
        Land.Factions[1].Mcv = "E1";
        FSession Game(Land, {.Country = 7, .Enemy = 0, .Units = 0, .Crates = false}, Observer);
        const auto& V = Game.View();
        Game.Step();
        Check(V.Houses[1].DefeatFrame == 1, "pending victory");
        Game.Send({EAction::Sell, 0, V.Houses[0].Home});
        Advance(Game, 27);
        Check(V.Houses[0].DefeatFrame == 27, "second defeat");
        Advance(Game, 116);
        Check(V.Winner < 0, "premature loss after second defeat");
        Game.Step();
        Check(V.Winner == 1, "loss replaces pending victory");
    }
    {
        constexpr auto Deploy = R"lua(
            Maho.GameplayFeature {Name="Observer", Order=10, Before={"Battle"},
                Access={Commands={"Issue"}},
                OnFixedTick=function(ctx) ctx:Command("Issue",0,{role="deploy"}) end}
        )lua";
        FCatalog Land = Data;
        Land.Factions[0].Mcv = "PLA";
        for (auto& R : Land.Rules)
            if (R.Id == "GACNST") R.Insignificant = true;
        FSession Game(Land, {.Country = 7, .Enemy = 0, .Units = 0, .Crates = false}, Deploy);
        const auto& V = Game.View();
        Game.Step();
        Check(V.Houses[0].DefeatFrame == 1 && !V.Houses[1].DefeatFrame, "pending loss");
        Game.Step();
        Check(V.Houses[1].DefeatFrame == 2, "rival loses next");
        Advance(Game, 91);
        Check(V.Winner == 1, "pending loss retains deadline");
    }
    std::puts("PASS outcome: per-frame checks, factory head, MCV ownership, cleanup, 90-tick delay and loss priority.");
}
} // namespace Maho::Skirmish
