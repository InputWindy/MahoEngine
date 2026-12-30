#include "Gameplay/Intelligence.h"
#include "Gameplay/Session.h"

#include <algorithm>
#include <cstdio>
#include <fstream>
#include <stdexcept>
#include <tuple>

namespace Maho::Skirmish
{
namespace
{
void Check(bool Ok, const std::string& Reason)
{
    if (!Ok) throw std::runtime_error("intelligence: " + Reason);
}
int Index(const FCatalog& Data, std::string_view Id)
{
    return int(&Data.Rule(Id) - Data.Rules.data());
}
void CheckWebCases(const FCatalog& Data, const std::filesystem::path& Content)
{
    std::ifstream Input(Content / "intelligence.tsv");
    constexpr std::array Powers{"MultiSpecial", "IronCurtainSpecial", "LightningStormSpecial",
                                 "ChronoSphereSpecial", "ParaDropSpecial", "AmericanParaDropSpecial"};
    std::set<std::tuple<std::string, int, int>> Cases;
    std::string Site;
    while (Input >> Site)
    {
        int Team, Country;
        std::array<int, 15> Expected{};
        Input >> Team >> Country;
        for (auto& Value : Expected) Input >> Value;
        Check(bool(Input) && Cases.emplace(Site, Team, Country).second, "bad Web sample " + Site);
        FView V;
        V.Frame = 37;
        V.Explored = {1}; // distant marker, outside the surviving assets' sight
        auto& P = V.Houses.at(Team);
        auto& Victim = V.Houses.at(1 - Team);
        P.Country = 0;
        P.Cash = 123;
        Victim.Country = Country;
        Victim.Cash = 10001;
        Victim.CrateVision = true;
        for (const auto* Name : Powers) Victim.Charge[Name] = 111;
        FActor Spy{1, Team, Index(Data, "SPY"), 100};
        FActor Building{2, 1 - Team, Index(Data, Site), 100};
        const auto Result = ApplyInfiltration(Data, V, Spy, Building);
        Check(Result.Success && Spy.Consumed && Result.ResetFog == !Expected[7], "commit " + Site);
        const int Mask = P.Espionage[0] + 2 * P.Espionage[1] + 4 * P.Espionage[2];
        std::array<int, 15> Actual{P.Cash, Victim.Cash, Mask, P.TrainedInfantry, P.TrainedVehicles,
                                   Victim.OutageUntil, Victim.CrateVision, V.Explored.front(), Spy.HP};
        for (std::size_t I = 0; I < Powers.size(); ++I) Actual[I + 9] = Victim.Charge.at(Powers[I]);
        for (std::size_t I = 0; I < Expected.size(); ++I)
            Check(Actual[I] == Expected[I], Site + " attacker " + std::to_string(Team) + " victim " +
                  std::to_string(Country) + " field " + std::to_string(I));
        Check(!ApplyInfiltration(Data, V, Spy, Building).Success && P.Cash == Expected[0], "duplicate credit");
        Spy = {1, Team, Index(Data, "SPY"), 100};
        Building.Team = Team;
        Check(!ApplyInfiltration(Data, V, Spy, Building).Success && Spy.HP, "friendly site");
        Building.Team = -1;
        Check(!ApplyInfiltration(Data, V, Spy, Building).Success && Spy.HP, "neutral site");
    }
    Check(Cases.size() == 156, "incomplete Web samples");
    for (const auto& R : Data.Rules)
        if (R.Spyable)
            for (int Team : {0, 1})
                for (int Country : {7, 0, 8})
                    Check(Cases.contains({R.Id, Team, Country}), "missing site " + R.Id);
}
void CheckStolenTech(const FCatalog& Data)
{
    int Count = 0;
    for (const auto& R : Data.Rules)
    {
        if (!R.StolenAllied && !R.StolenSoviet) continue;
        FView V;
        auto& P = V.Houses[0];
        P.Country = R.Allows(0) ? 0 : 8;
        P.Tech.emplace("BARRACKS");
        P.Tech.insert(R.Prerequisites.begin(), R.Prerequisites.end());
        const int Type = Index(Data, R.Id);
        const auto Listed = [&] {
            const auto List = ProductionList(Data, V, {}, 0, R.Tab);
            return std::find(List.begin(), List.end(), Type) != List.end();
        };
        P.Espionage[R.StolenAllied ? 2 : 1] = true;
        Check(!Listed(), "wrong stolen tech " + R.Id);
        P.Espionage[R.StolenAllied ? 1 : 2] = true;
        Check(Listed(), "missing stolen tech " + R.Id);
        P.Tech.erase("BARRACKS");
        Check(!Listed(), "no barracks " + R.Id);
        ++Count;
    }
    Check(Count == 4, "stolen technology coverage");
}

constexpr auto Observer = R"lua(
    Maho.GameplayFeature {
        Name="Observer", Order=10, Before={"Battle"},
        OnFixedTick=function(ctx) end
    }
)lua";

void CheckLive(FCatalog& Land, const std::string& Target)
{
    // Only the opening lineup and sight are adjusted. All commands, movement,
    // costs, fog updates, production and detection use a real fixed-step match.
    const bool Vehicle = Target == "GAWEAP";
    Land.Factions[0].Mcv = Vehicle ? "CAWEAP" : "CAHAND";
    Land.Factions[0].Tank = Land.Factions[0].Inf = "SPY";
    Land.Factions[1].Mcv = Target;
    Land.Factions[1].Tank = Land.Factions[1].Inf = "ENGINEER";
    Land.Rules[Index(Land, Land.Factions[0].Mcv)].Sight = 10;
    FSession Game(Land, {.Country = 7, .Enemy = 0, .Cash = 10001, .Units = 3, .Crates = false,
                         .Seed = 16, .Fast = false}, Observer);
    const auto& V = Game.View();
    const auto& P = V.Houses[0];
    const auto& Rival = V.Houses[1];
    const int Site = Rival.Home;
    int Spy = 0, Foot = 0;
    for (const auto& A : V.Actors)
    {
        const auto& R = Land.Rules[A.Type];
        if (!A.Team && R.Agent) Spy = A.Serial;
        if (A.Team == 1 && R.Foot && V.Visible(Land, A)) Foot = A.Serial;
    }
    const auto Unit = [&](int Serial) -> const FActor& {
        const auto* A = Actor(V, Serial);
        Check(A != nullptr, Target + " missing actor at " + std::to_string(V.Frame));
        return *A;
    };
    Check(Spy && Foot && V.Visible(Land, Unit(Site)), Target + " initial sight");
    const auto Click = [&](int Serial) {
        Game.Send({EAction::Attack, 0, Spy, 0, int(Unit(Serial).X), int(Unit(Serial).Y), Serial});
        Game.Step();
    };
    Click(Foot);
    Check(Unit(Spy).DisguiseType == Unit(Foot).Type && Unit(Spy).DisguiseTeam == 1 &&
          !V.Detected(Land, Unit(Spy), 1), Target + " copy disguise");
    Click(Site);
    Check(V.PlayerOrders.contains(Spy) && V.PlayerOrders.at(Spy).Infiltrate, Target + " approach");
    Game.Send({EAction::Stop, 0, Spy});
    Game.Step();
    Check(!V.PlayerOrders.contains(Spy) && P.Cash == 10001 && Rival.Cash == 10001, "cancel infiltration");
    Click(Site);
    for (int I = 0; I < 620 && Actor(V, Spy); ++I) Game.Step();
    Check(!Actor(V, Spy) && Unit(Site).Team == 1 && !P.Kills && !Rival.Kills, Target + " visit");
    Check(std::none_of(V.Effects.begin(), V.Effects.end(), [](const auto& E) { return E.Name == "death.SPY"; }),
          "consumed spy played a death");
    if (Target == "GAREFN")
        Check(P.Cash == 15001 && Rival.Cash == 5001 && !P.Income, "transfer odd balance");
    if (Target == "GAPOWR")
    {
        const int End = V.Frame + Land.SpyPowerBlackout;
        Check(!Rival.Powered() && Rival.OutageUntil == End, "outage start");
        while (V.Frame < End - 1 && V.Winner < 0) Game.Step();
        Check(!Rival.Powered() && V.Frame == End - 1, "early power recovery");
        Game.Step();
        Check(Rival.Powered() && !Rival.OutageUntil, "power did not recover");
    }
    if (Target == "GAPILE" || Vehicle)
    {
        const int Type = Index(Land, Vehicle ? "LTNK" : "PLA");
        Check(P.TrainedInfantry == !Vehicle && P.TrainedVehicles == Vehicle, "wrong branch trained");
        Check(Available(Land, V, Game.Settings(), 0, Type), "missing recruit prerequisites");
        Game.Send({EAction::Order, 0, 0, Type});
        for (int I = 0; I < 2300; ++I)
        {
            Game.Step();
            for (const auto& A : V.Actors)
                if (!A.Team && A.Type == Type)
                {
                    Check(A.Experience == Land.Rules[Type].Cost * Land.VeteranRatio, "recruit experience");
                    return;
                }
        }
        Check(false, "trained unit did not exit factory");
    }
}

void CheckAutoFire(FCatalog& Land)
{
    // Two identical starts. The target adopts the gunner's identity in
    // one match. Giving the same gunner a detector makes it shoot again.
    Land.Starts = {*Land.Cell(27, 57), *Land.Cell(31, 57)};
    Land.Factions[0].Mcv = "SPY";
    Land.Factions[1].Mcv = "E1";
    auto& Rifle = Land.Rules[Index(Land, "E1")];
    const auto Fired = [&](bool Disguise, bool Sensor) {
        Rifle.DetectDisguise = Sensor;
        FSession Game(Land, {.Country = 7, .Enemy = 0, .Units = 0, .Crates = false,
                             .Seed = 16, .Fast = false}, Observer);
        const auto& V = Game.View();
        const int Spy = V.Houses[0].Home, Rifleman = V.Houses[1].Home;
        const auto* Enemy = Actor(V, Rifleman);
        Check(Enemy && V.Visible(Land, *Enemy), "rifleman not in sight");
        if (Disguise) Game.Send({EAction::Attack, 0, Spy, 0, int(Enemy->X), int(Enemy->Y), Rifleman});
        for (int I = 0; I < 50; ++I)
        {
            Game.Step();
            const auto* Gunner = Actor(V, Rifleman);
            if (Gunner && Gunner->Cooldown) return true;
        }
        return false;
    };
    Check(Fired(false, false), "unmasked target not engaged");
    Check(!Fired(true, false), "autofire leaked disguise");
    Check(Fired(true, true), "detector did not restore autofire");
    Rifle.DetectDisguise = false;
}
} // namespace

void VerifyIntelligence(const FCatalog& Data, const std::filesystem::path& Content, const std::string&)
{
    CheckWebCases(Data, Content);
    CheckStolenTech(Data);
    FCatalog Land = Data;
    Land.LoadMap(0);
    Land.CivicSites.clear();
    Land.Starts = {*Land.Cell(27, 57), *Land.Cell(34, 57)};
    for (const auto* Site : {"GAREFN", "GAPOWR", "GAPILE", "GAWEAP"}) CheckLive(Land, Site);
    Land.Factions[0].Mcv = "MGTK";
    Land.Factions[1].Mcv = "GAGAP";
    Land.Rules[Index(Land, "GAGAP")].Power = 0;
    FSession Game(Land, {.Country = 7, .Enemy = 0, .Units = 0, .Crates = false, .Seed = 16, .Fast = false}, Observer);
    const auto& V = Game.View();
    const int Tank = V.Houses[0].Home;
    Check(V.Gaps == std::vector<int>{V.Houses[1].Home}, "gap not registered at start");
    for (int I = 0; I < Land.CloakingStages; ++I) Game.Step();
    Check(!V.Concealed(Land, *Actor(V, Tank)), "premature camouflage");
    Game.Step();
    Check(V.Concealed(Land, *Actor(V, Tank)) && !V.Detected(Land, *Actor(V, Tank), 1), "camouflage timer");
    Game.Send({EAction::Move, 0, Tank, 0, 30, 62});
    for (int I = 0; I < 40 && !Actor(V, Tank)->Moving; ++I) Game.Step();
    Check(Actor(V, Tank)->Moving && !V.Concealed(Land, *Actor(V, Tank)), "movement exposes tank");
    CheckAutoFire(Land);
    std::puts("PASS intelligence: 156 Web infiltrations, 4 unlocks, disguise, stop/retry, cash, power recovery, "
              "infantry and vehicle training, active gap, camouflage movement and autofire with/without detection.");
}
} // namespace Maho::Skirmish
