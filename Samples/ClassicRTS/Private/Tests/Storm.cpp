#include "Tests/Smoke.h"

#include <cstdio>
#include <stdexcept>

namespace Maho::Skirmish
{
void VerifyStorm(const FCatalog& Data)
{
    // Both sides start with the default cash and only their construction vehicle.
    // Keep the enemy yard as a stationary target with no other damage sources.
    const FOptions Options{.Country = 7, .Enemy = 8, .Units = 0, .Crates = false};
    FSession Game(Data, Options, R"lua(
        Maho.GameplayFeature {
            Name="DeployOnly", Order=10, Before={"Battle"}, Access={Commands={"Issue"}},
            OnFixedTick=function(ctx)
                if ctx.Input.frame==0 then ctx:Command("Issue",0,{role="deploy"}) end
            end
        }
    )lua");
    const auto Check = [&](bool Ok, const std::string& What) {
        if (!Ok) throw std::runtime_error("storm frame " + std::to_string(Game.View().Frame) + " " + What);
    };
    const auto Advance = [&](int N) {
        for (int I = 0; I < N; ++I)
            Game.Step();
    };
    const auto& View = Game.View();
    const auto& House = View.Houses[0];
    Game.Send({EAction::Deploy, 0, View.Houses[0].Home});
    Advance(54);
    Check(House.Tech.contains("CACNST") && View.Houses[1].Tech.contains("NACNST"), "deployment");
    Check(Actor(View, View.Houses[1].Home) != nullptr, "opponent home");
    const FActor Enemy = *Actor(View, View.Houses[1].Home);
    Check(Enemy.Team == 1 && Data.Rules.at(Enemy.Type).Id == "NACNST", "enemy target");

    const auto Build = [&](const std::string& Id, int X, int Y) {
        const auto& R = Data.Rule(Id);
        const int Type = int(&R - Data.Rules.data());
        Check(Available(Data, View, Options, 0, Type), "locked " + Id);
        Game.Send({EAction::Order, 0, 0, Type});
        const auto& Queue = House.Queues.at(R.Lane);
        for (int I = 0; I < 15000 && (Queue.empty() || Queue.front().Step < 54); ++I)
            Game.Step();
        Check(!Queue.empty() && Queue.front().Type == Type && Queue.front().Step == 54, "production " + Id);
        Check(CanPlace(Data, View, 0, Type, X, Y), "plot " + Id);
        Game.Send({EAction::Place, 0, 0, Type, X, Y});
        Advance(R.BuildUp);
        for (const auto& A : View.Actors)
            if (!A.Team && A.Type == Type && A.X == X && A.Y == Y && !A.Build) return A.Serial;
        throw std::runtime_error("storm incomplete " + Id);
    };
    // Keep the west side of the refinery open to the local ore field.
    Build("CAPOWR", 31, 56);
    Build("CAREFN", 24, 54);
    Build("CAHAND", 31, 59);
    Build("CAWEAP", 30, 53);
    Build("CARADR", 35, 56);
    Build("CAPOWR", 35, 59);
    Build("CATECH", 35, 53);
    const int Power = Build("CAPOWR", 35, 63);
    const int Launcher = Build("CAWEAT", 30, 63);
    const auto& Key = Data.Rule("CAWEAT").SuperWeapon;
    const auto& Storm = Data.Specials.at(Key);
    const auto Charge = [&] { return House.Charge.at(Key); };
    Check(Charge() == 0, "new building charged too early");
    Advance(90);
    Check(House.Income > 0 && House.Powered() && Charge() == 90, "charging");
    const int Balance = House.Cash - House.Income;
    Game.Send({EAction::Sell, 0, Power});
    Advance(Data.Rule("CAPOWR").SaleDuration - 1);
    const auto* Selling = Actor(View, Power);
    Check(Selling && Selling->Selling == 1 && House.Powered() && House.Cash - House.Income == Balance, "sale timing");
    Game.Step();
    Check(!Actor(View, Power) && House.Cash - House.Income == Balance + Data.Rule("CAPOWR").SellValue,
          "refund at sale completion");
    const int Held = Charge();
    Advance(90);
    Check(!House.Powered() && House.Suspended.contains(Key) && Charge() == Held, "low power did not pause charging");
    Build("CAPOWR", 35, 63);
    Check(House.Powered() && !House.Suspended.contains(Key) && Charge() == Held + Data.Rule("CAPOWR").BuildUp,
          "power and charging restored on placement");
    Advance(Storm.Recharge - Charge());
    Check(Charge() == Storm.Recharge, "not ready");

    const auto EnemyHP = [&] {
        const auto* A = Actor(View, Enemy.Serial);
        return A ? A->HP : 0;
    };
    Check(EnemyHP() == Enemy.HP, "early damage");
    Game.Send({EAction::Strike, 0, 0, 0, int(Enemy.X), int(Enemy.Y), 0, Key});
    Game.Step();
    // Execute consumes the charge before Produce credits the first new tick.
    Check(Charge() == 1, "strike did not consume charge");
    const auto* Source = Actor(View, Launcher);
    Check(Source && Source->LastUsed == View.Frame, "strike animation trigger");
    Advance(Storm.Delay);
    Check(EnemyHP() == Enemy.HP, "damage before storm activation");
    Advance(Storm.Duration + 60);
    Check(EnemyHP() < Enemy.HP, "no strike damage");
    std::printf("PASS storm: frame=%d income=%d held=%d target HP=%d->%d\n", View.Frame, House.Income, Held,
                Enemy.HP, EnemyHP());

    // Damage our own weather station via a second legitimate launch. Check
    // repair on the global cadence without modifying any simulation state.
    Advance(Storm.Recharge - Charge());
    Game.Send({EAction::Strike, 0, 0, 0, 30, 63, 0, Key});
    Advance(Storm.Delay + Storm.Duration + 60);
    const auto& Rule = Data.Rule("CAWEAT");
    const auto* Damaged = Actor(View, Launcher);
    Check(Damaged && Damaged->HP < Rule.Strength, "damaged building for repair");
    const int StartHP = Damaged->HP;
    const int Net = House.Cash - House.Income;
    const int Steps = (Rule.Strength - StartHP + Data.RepairStep - 1) / Data.RepairStep;
    Game.Send({EAction::Repair, 0, Launcher});
    Advance(Data.RepairInterval - View.Frame % Data.RepairInterval);
    const auto* First = Actor(View, Launcher);
    Check(First && First->HP == StartHP + Data.RepairStep && House.Cash - House.Income == Net - Rule.RepairCost,
          "first repair debit");
    Advance(Steps * Data.RepairInterval);
    const auto* Done = Actor(View, Launcher);
    Check(Done && Done->HP == Rule.Strength && !Done->Repair &&
              House.Cash - House.Income == Net - Steps * Rule.RepairCost,
          "repair ended and stopped debiting");
    std::printf("PASS repair: HP=%d->%d steps=%d paid=%d\n", StartHP, Done->HP, Steps, Steps * Rule.RepairCost);
}
} // namespace Maho::Skirmish
