#include "Gameplay/Battle.h"
#include "Tests/Smoke.h"

#include <algorithm>
#include <cstdio>
#include <fstream>
#include <stdexcept>

namespace Maho::Skirmish
{
namespace
{
void Check(bool OK, const std::string& Message)
{
    if (!OK) throw std::runtime_error("auto repair: " + Message);
}

void VerifyCommander(const FCatalog& Data, const std::string& Script)
{
    // Shorten the approach with a tank and a standing enemy yard. Leave
    // damage, house activation, payment and the repair clock to gameplay.
    auto Land = Data;
    Land.LoadMap(0);
    Land.Starts = {*Land.Cell(27, 57), *Land.Cell(32, 57)};
    Land.Factions[0].Mcv = "MTNK";
    Land.Factions[1].Mcv = "GACNST";
    const FOptions Options{.Country = 7, .Enemy = 0, .Units = 0, .Crates = false, .Seed = 16, .Fast = false};
    FSession Game(Land, Options, Script);
    const auto& V = Game.View();
    const auto& Enemy = V.Houses[1];
    const int Id = Enemy.Home, Tank = V.Houses[0].Home;
    const auto Yard = [&]() -> const FActor& {
        const auto* A = Actor(V, Id);
        Check(A && Land.Rules[A->Type].Id == "GACNST", "missing computer yard");
        return *A;
    };
    const auto& Rule = Land.Rule("GACNST");
    Game.Send({EAction::Attack, 0, Tank, 0, int(Yard().X), int(Yard().Y), Id});
    for (int I = 0; I < 120 && Yard().HP == Rule.Strength; ++I) Game.Step();
    const int Hit = V.Frame, HP = Yard().HP;
    Check(Enemy.Computer && !V.Houses[0].Computer && HP < Rule.Strength, "commander damage fixture");
    Game.Send({EAction::Stop, 0, Tank});
    Game.Step();
    Check(Enemy.RepairThrough >= V.Frame && Yard().Repair, "AI did not start repair after hit");
    const int Lock = Enemy.RepairThrough;
    while (V.Frame % Land.RepairInterval != 0) Game.Step();
    Check(Yard().HP == std::min(Rule.Strength, HP + Land.RepairStep) && Enemy.RepairThrough == Lock,
          "payment blocked while second activation locked");
    std::printf("PASS Lua repair: yard damaged on frame %d, lock through %d, HP %d -> %d on frame %d.\n",
                Hit, Lock, HP, Yard().HP, V.Frame);
}
} // namespace

void VerifyAutoRepair(const FCatalog& Data, const std::filesystem::path& Content, const std::string& Script)
{
    std::ifstream Input(Content / "auto-repair.tsv");
    Check(bool(Input), "missing auto-repair.tsv");
    int Cases{}, Steps{}, Checks{};
    std::string Tag, Label;
    while (Input >> Tag)
    {
        FHouse H;
        unsigned Seed{};
        int Level{}, Start{}, Count{}, Sites{};
        Check(Tag == "case" && (Input >> Label >> Level >> H.Computer >> H.Cash >> Seed >>
                               H.RepairThrough >> Start >> Count >> Sites) &&
                  Level >= 1 && Level <= 3 && Count > 0 && Sites > 0 && Sites <= 10,
              "invalid case");
        const int Team = H.Computer ? 1 : 0;
        FScenarioRandom Random;
        Random.Seed(Seed);
        std::vector<FActor> Actors(Sites);
        for (auto& A : Actors)
        {
            std::string Id;
            int Cost{};
            Check((Input >> Tag >> Id >> A.HP >> A.Repair >> A.Build >> A.Selling >> Cost) &&
                      Tag == "site", "site input");
            A.Team = Team;
            const auto& R = Data.Rule(Id);
            A.Type = int(&R - Data.Rules.data());
            Check(R.RepairCost == Cost, "fee for " + Id);
        }
        for (int Frame = Start; Frame < Start + Count; ++Frame)
        {
            int At{}, Cash{}, Through{};
            Check((Input >> Tag >> At >> Cash >> Through) && Tag == "step" && At == Frame, "step input");
            const std::string Name = Label + " seed " + std::to_string(Seed) + " frame " + std::to_string(At);
            for (auto& A : Actors)
            {
                VisitBuildingRepair(Data, Random, H, Team, Level, Frame, A);
                int HP{};
                bool Active{};
                Check((Input >> HP >> Active) && A.HP == HP && A.Repair == Active, Name + " " + Data.Rules[A.Type].Id);
                ++Checks;
            }
            Check(H.Cash == Cash && H.RepairThrough == Through, Name + " cash or activation deadline");
            ++Steps;
        }
        int Next{};
        Check((Input >> Tag >> Next) && Tag == "next" && Random.Draw(65536) == Next, Label + " random stream");
        ++Cases;
    }
    Check(Cases == 25 && Steps == 2067 && Checks == 6093, "incomplete repair coverage");
    std::printf("PASS Web repairs: %d cases, %d ticks, %d site checks, interval %d, credit reserve %d.\n",
                Cases, Steps, Checks, Data.RepairInterval, Data.CreditReserve);
    VerifyCommander(Data, Script);
}
} // namespace Maho::Skirmish
