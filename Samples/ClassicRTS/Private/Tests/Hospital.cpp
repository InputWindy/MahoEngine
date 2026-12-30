#include "Gameplay/Session.h"

#include <cmath>
#include <cstdio>
#include <fstream>
#include <sstream>
#include <stdexcept>

namespace Maho::Skirmish
{
namespace
{
void Check(bool Valid, const std::string& Why)
{
    if (!Valid) throw std::runtime_error("hospital: " + Why);
}

void TreatmentOrders(const FCatalog& Data)
{
    // Deliberately short distances and a mixed opening lineup. Injury,
    // capture, contact, interruption and recovery go through real commands.
    auto Land = Data;
    Land.LoadMap(0);
    Land.CivicSites = {{"CATHOSP", 37, 57, 0, 192}};
    Land.Factions[0].Tank = "ENGINEER";
    Land.Factions[0].Inf = "E1";
    constexpr auto Observer = R"lua(
        Maho.GameplayFeature {
            Name="Observer", Order=10, Before={"Battle"},
            OnFixedTick=function(ctx) end
        }
    )lua";
    FSession Game(Land, {.Country = 7, .Enemy = 8, .Cash = 0, .Units = 10, .Crates = false,
                        .Seed = 16, .Fast = false}, Observer);
    const auto& V = Game.View();
    int Facility{}, Soldier{};
    std::vector<int> Engineers;
    for (const auto& A : V.Actors)
    {
        const auto& R = Land.Rules[A.Type];
        if (A.Team == -1 && R.Hospital) Facility = A.Serial;
        if (!A.Team && R.Engineer) Engineers.push_back(A.Serial);
        if (!A.Team && R.Id == "E1") Soldier = A.Serial;
    }
    Check(Facility && Soldier && Engineers.size() >= 2, "initial units");
    const auto Lookup = [&](int Id) -> const FActor& {
        const auto* A = Actor(V, Id);
        Check(A != nullptr, "missing unit " + std::to_string(Id) + " at tick " + std::to_string(V.Frame));
        return *A;
    };
    const auto Send = [&](EAction Action, int Unit, int Target) {
        const auto& T = Lookup(Target);
        Game.Send({Action, 0, Unit, 0, int(std::round(T.X)), int(std::round(T.Y)), Target});
    };
    const int Patient = Engineers[1], Full = Lookup(Patient).HP;
    const int Before = Lookup(Facility).HP;
    Game.Send({EAction::Move, 0, Engineers[0], 0, 34, 57});
    for (int I = 0; I < 360 && !V.Visible(Land, Lookup(Facility)); ++I) Game.Step();
    Check(V.Visible(Land, Lookup(Facility)), "approach reveals hospital");
    Send(EAction::Attack, Engineers[0], Facility);
    for (int I = 0; I < 360 && Lookup(Facility).Team < 0; ++I) Game.Step();
    Check(!Lookup(Facility).Team && !Actor(V, Engineers[0]), "capture");
    Send(EAction::ForceAttack, Soldier, Patient);
    for (int I = 0; I < 360 && Lookup(Patient).HP == Full; ++I) Game.Step();
    Game.Send({EAction::Stop, 0, Soldier});
    Game.Step();
    const int Hurt = Lookup(Patient).HP;
    Check(Hurt > 0 && Hurt < Full, "wound engineer");
    Send(EAction::Attack, Patient, Facility);
    const auto AtContact = [&]() {
        const auto It = V.PlayerOrders.find(Patient);
        return It != V.PlayerOrders.end() && It->second.Interact && It->second.Wait == 1;
    };
    for (int I = 0; I < 360 && !AtContact(); ++I) Game.Step();
    Check(AtContact() && Lookup(Patient).HP == Hurt, "admission before first heal");
    Game.Send({EAction::Stop, 0, Patient});
    for (int I = 0; I < 4; ++I) Game.Step();
    Check(!AtContact() && Lookup(Patient).HP == Hurt, "stop during treatment");
    Send(EAction::Attack, Patient, Facility);
    Game.Step();
    Check(AtContact() && Lookup(Patient).HP == Hurt, "readmission starts a new timer");
    for (int I = 0; I < 80 && Lookup(Patient).HP < Full; ++I) Game.Step();
    Check(Lookup(Patient).HP == Full && !Lookup(Patient).Riding && Lookup(Facility).HP == Before &&
          V.Houses[0].Cash == 0 && !AtContact(), "free treatment, not engineer repair");
    std::printf("PASS hospital orders: capture, interrupt, readmit, engineer %d -> %d, building %d, cash 0.\n",
                Hurt, Full, Before);
}
} // namespace

void VerifyHospital(const FCatalog& Data, const std::filesystem::path& Content)
{
    std::ifstream Input(Content / "hospital.tsv");
    Check(bool(Input), "missing hospital.tsv");
    int Cases{}, Contacts{}, Accepted{};
    std::string Line;
    while (std::getline(Input, Line))
    {
        std::istringstream Row(Line);
        std::string Facility, Patient, Extra;
        FActor A{1, 0}, B{2};
        FOrders O{};
        int Cash{}, Steps{};
        bool Eligible{};
        Check(bool(Row >> Facility >> Patient >> B.Team >> B.HP >> A.HP >> Cash >> Eligible >> Steps), Line);
        B.Type = int(&Data.Rule(Facility) - Data.Rules.data());
        A.Type = int(&Data.Rule(Patient) - Data.Rules.data());
        Check(HospitalPatient(Data, A, B) == Eligible && Eligible == (Steps > 0), Line);
        if (Eligible) Check(CanInteract(Data, A, B), Line);
        ++Cases;
        Accepted += Eligible;
        for (int I = 0; I < Steps; ++I)
        {
            int HP{}, Wait{}, Balance{};
            const bool More = TreatPatient(Data, A, O, B);
            Check((Row >> HP >> Wait >> Balance) && HP == A.HP && Wait == O.Wait && Balance == Cash &&
                      More == (I + 1 < Steps), Line);
            ++Contacts;
        }
        Check(!(Row >> Extra), "extra columns");
    }
    Check(Cases == 20 && Accepted == 10 && Contacts == 38, "incomplete contact traces");
    std::printf("PASS hospitals: %d Web samples, %d admitted, %d treatment ticks.\n", Cases, Accepted, Contacts);
    TreatmentOrders(Data);
}
} // namespace Maho::Skirmish
