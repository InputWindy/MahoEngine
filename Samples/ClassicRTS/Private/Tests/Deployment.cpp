#include "Gameplay/Deployment.h"
#include "Gameplay/Session.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <stdexcept>

namespace Maho::Skirmish
{
namespace
{
// Drive a tank onto the MCV footprint, try to
// deploy, clear the obstruction and retry using the same live actors.
void VerifyDeploymentRetry(const FCatalog& Data, std::string_view Observer)
{
    const auto Check = [](bool Ok, const char* What) {
        if (!Ok) throw std::runtime_error(std::string("deployment retry: ") + What);
    };
    FSession Game(Data, {.Country = 0, .Enemy = 8, .Units = 1, .Crates = false,
                         .Seed = 1, .Fast = false}, Observer);
    const auto& V = Game.View();
    const auto& H = V.Houses[0];
    const int Home = H.Home, X = H.StartX, Y = H.StartY, Cash = H.Cash;
    const auto Count = V.Actors.size();
    const auto Unit = [&](int Id) -> const FActor& {
        const auto* A = Actor(V, Id);
        Check(A != nullptr && A->Team == 0, "lost player unit");
        return *A;
    };
    const auto It = std::find_if(V.Actors.begin(), V.Actors.end(), [&](const FActor& A) {
        return A.Team == 0 && Data.Rules[A.Type].Id == "MTNK";
    });
    Check(It != V.Actors.end() && Data.Rules[Unit(Home).Type].Id == "AMCV", "initial force");
    const int Tank = It->Serial;
    const auto Drive = [&](int TX, int TY) {
        Game.Send({EAction::Move, 0, Tank, 0, TX, TY});
        for (int N = 0; N < 400; ++N)
        {
            Game.Step();
            const auto& A = Unit(Tank);
            if (!A.Moving && std::hypot(A.X - TX, A.Y - TY) <= .08f) return;
        }
        Check(false, "tank never arrived");
    };
    const auto Sound = [&](int Id) {
        return std::count_if(V.Effects.begin(), V.Effects.end(), [&](const FEffect& E) {
            return E.Source == Id && E.Sound == "uplace" && !E.Age;
        });
    };
    const auto Refuse = [&](int Id, std::string_view Reason) {
        const auto Before = Unit(Id);
        Game.Send({EAction::Deploy, 0, Id});
        Game.Step();
        const auto& After = Unit(Id);
        Check(V.Message == Reason && V.MessageUntil > V.Frame && !Sound(Id), "wrong refusal feedback");
        Check(After.Type == Before.Type && After.HP == Before.HP && !After.Build &&
                  After.X == Before.X && After.Y == Before.Y, "refusal consumed or moved vehicle");
        Check(H.Home == Home && V.Actors.size() == Count && H.Cash == Cash && !H.Constructed && !H.Losses,
              "refusal changed economy or roster");
    };
    Drive(X + 1, Y);
    Refuse(Home, "有部隊擋住地基");

    const FCell* Ore = nullptr;
    for (const auto& C : Data.Cells)
        if (C.Inside && C.Walk && V.Minerals.contains(Key(C.X, C.Y)) &&
            (!Ore || std::hypot(C.X - X, C.Y - Y) < std::hypot(Ore->X - X, Ore->Y - Y)))
            Ore = &C;
    Check(Ore != nullptr, "missing nearby ore");
    Drive(Ore->X, Ore->Y);
    Refuse(Tank, "礦區無法建造");
    Drive(X + 3, Y);
    Game.Send({EAction::Deploy, 0, Home});
    Game.Send({EAction::Deploy, 0, Tank});
    Game.Step();
    Check(Data.Rules[Unit(Home).Type].Id == "GACNST" && Unit(Home).Build && Sound(Home) == 1,
          "MCV retry after clearing foundation");
    Check(Data.Rules[Unit(Tank).Type].Id == "DMTK" && Unit(Tank).Build && Sound(Tank) == 1,
          "armor retry after leaving ore");
    Check(H.Home == Home && H.Cash == Cash && !H.Constructed && !H.Losses && V.Actors.size() == Count,
          "retry duplicated a unit or charged for conversion");
    std::printf("PASS deployment retry: blocked MCV, ore under tank, two retries, cash %d unchanged.\n", Cash);
}
} // namespace

void VerifyDeployment(const FCatalog& Data, const std::filesystem::path& Content)
{
    const auto Type = [&](std::string_view Name) { return int(&Data.Rule(Name) - Data.Rules.data()); };
    std::ifstream Input(Content / "deployment.tsv");
    int N = 0, Success = 0;
    std::string Mode, From, To;
    const auto Check = [&](bool Ok, const std::string& What) {
        if (!Ok) throw std::runtime_error("deployment " + Mode + " row " + std::to_string(N) + " " + What);
    };
    while (Input >> Mode >> From)
    {
        ++N;
        int Team, X, Y, HP, Dir, OutX, OutY, Health, Heading, Time, Cooldown, Shield, OldHP;
        double XP, Experience;
        bool OK, Force, Target, Attack;
        Check(bool(Input >> Team >> X >> Y >> HP >> XP >> Dir >> OK >> To >> OutX >> OutY >> Health >>
                   Experience >> Heading >> Time >> Cooldown >> Shield >> Force >> Target >> Attack >> OldHP),
              "incomplete sample");
        FActor A{1, Team, Type(From), HP};
        A.X = X * .25f;
        A.Y = Y * .25f;
        A.Experience = XP;
        A.Direction = AtlasHeading(Dir);
        A.Cooldown = 17;
        A.Shield = 81;
        A.ArmorBonus = 1.5f;
        A.PowerBonus = 2.f;
        A.SpeedBonus = 1.25f;
        if (Mode == "build") A.Build = 13;
        if (Mode == "selling") A.Selling = 5;
        if (Mode == "riding") A.Riding = 17;
        FView V;
        V.Frame = 37;
        V.Actors.push_back(A);
        FOrders Order{};
        const int K = Key(X / 4, Y / 4);
        if (Mode == "crate") V.Crates[K] = 90;
        if (Mode == "ore") V.Minerals[K] = Data.Cell(X / 4, Y / 4)->Ore;
        if (Mode == "lock") Order = {.Target = 2, .X = 31, .Y = 56, .Force = true};
        if (Mode == "lock" || Mode == "unit" || Mode == "air" || Mode == "building")
        {
            FActor B{2, 1 - Team, Type(Mode == "building" ? "GAPILL" : Mode == "air" ? "ORCA2" : "E1"), 100};
            B.X = Mode == "lock" ? 31.f : A.X;
            B.Y = Mode == "lock" ? 56.f : A.Y;
            V.Actors.push_back(B);
        }
        if (OK && From == "MTNK")
        {
            auto Host = A;
            auto Before = Order;
            Host.Parasite = 3;
            Check(!TransformArmor(Data, V, Host, Before) && Host.Type == A.Type && Host.Parasite == 3,
                  "infested armor must not transform");
        }
        const bool Converted = TransformArmor(Data, V, A, Order);
        Check(Converted == OK && A.Type == Type(To) && A.Serial == 1 && A.Team == Team, "conversion");
        Check(A.X * 4 == OutX && A.Y * 4 == OutY && A.Build == Time, "coordinates or buildup");
        Check(A.HP == Health && (Converted ? 0 : A.HP) == OldHP && std::abs(A.Experience - Experience) < 1.e-8,
              "strength or experience");
        Check(A.Direction == AtlasHeading(Heading) && A.Shield == Shield && A.Cooldown == Cooldown &&
              A.ArmorBonus == 1.5f && A.SpeedBonus == 1.25f && A.PowerBonus == 2.f, "retained attributes");
        Check(Order.Force == Force && (Order.Target == 2) == Target && Order.Assault == Attack, "retained target");
        if (Converted) ++Success;
    }
    Check(N == 827 && Success == 813, "coverage");
    Mode = "live";
    FCatalog Land = Data;
    Land.CivicSites.clear();
    Land.Starts = {*Land.Cell(27, 57), *Land.Cell(31, 57)};
    Land.Factions[1].Mcv = "MTNK";
    Land.Factions[2].Mcv = "HTNK";
    constexpr auto Observer = R"lua(
        Maho.GameplayFeature{Name="Observer",Order=10,Before={"Battle"},OnFixedTick=function(ctx) end}
    )lua";
    VerifyDeploymentRetry(Data, Observer);
    FSession Game(Land, {.Country = 0, .Enemy = 8, .Units = 0, .Crates = false,
                         .Seed = 1, .Fast = false, .Redeploy = false}, Observer);
    const auto& V = Game.View();
    const int Id = V.Houses[0].Home;
    const auto Tank = [&]() -> const FActor& {
        const auto* A = Actor(V, Id);
        Check(A != nullptr, "vehicle lost");
        return *A;
    };
    const int Foe = V.Houses[1].Home;
    const auto* Rival = Actor(V, Foe);
    Check(Rival && V.Visible(Land, *Rival), "enemy not visible");
    Game.Send({EAction::Attack, 0, Id, 0, int(Rival->X), int(Rival->Y), Foe});
    Game.Step();
    const int Delay = Tank().Cooldown;
    Check(Delay > 0, "did not fire");
    Game.Send({EAction::Deploy, 0, Id});
    Game.Step();
    Check(Tank().Type == Type("DMTK") && Tank().Build == Data.Rule("DMTK").BuildUp - 1 &&
          V.PlayerOrders.at(Id).Target == Foe && Tank().Cooldown == Delay, "deploy with live lock");
    Game.Send({EAction::Deploy, 0, Id});
    for (int I = 1; I < Data.Rule("DMTK").BuildUp; ++I) Game.Step();
    Check(!Tank().Build && Tank().Type == Type("DMTK") && Tank().Cooldown == Delay &&
          Tank().HP < Data.Rule("DMTK").Strength && !V.Houses[0].Tech.contains("DMTK"), "buildup and incoming hit");
    Game.Send({EAction::Repair, 0, Id});
    Game.Send({EAction::Sell, 0, Id});
    Game.Step();
    Check(!Tank().Repair && !Tank().Selling, "turret sold or repaired");
    Game.Send({EAction::Deploy, 0, Id});
    Game.Step();
    Check(Tank().Type == Type("MTNK") && V.PlayerOrders.at(Id).Target == Foe, "pack with lock");
    // Test the reserve check in isolation. An idle tank needs a detected
    // vehicle in range. Replacing that contact with infantry changes the decision.
    const auto Guarded = [&](std::string_view Contact) {
        Land.Factions[2].Mcv = Contact;
        FSession Guard(Land, {.Country = 8, .Enemy = 0, .Units = 0, .Crates = false,
                              .Seed = 1, .Fast = false}, R"lua(
            Maho.GameplayFeature {
                Name="Reserve", Order=10, Before={"Battle"}, Access={Commands={"Issue"}},
                OnFixedTick=function(ctx)
                    if ctx.Input.frame==24 then ctx:Command("Issue",0,{role="guardArmor"}) end
                end
            }
        )lua");
        for (int I = 0; I < 25; ++I) Guard.Step();
        const auto* A = Actor(Guard.View(), Guard.View().Houses[1].Home);
        Check(A && A->Cooldown, "no reserve gunner");
        return A->Type == Type("DMTK") && A->Build;
    };
    Check(Guarded("HTNK") && !Guarded("E2"), "automatic reserve deployment");
    std::printf("PASS deployment: %d Web cases, %d conversions, %d refusals, HP, XP, orders and incoming fire.\n",
                N, Success, N - Success);
}
} // namespace Maho::Skirmish
