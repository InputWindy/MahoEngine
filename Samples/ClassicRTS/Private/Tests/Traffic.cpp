#include "Gameplay/Session.h"

#include <cmath>
#include <cstdio>
#include <stdexcept>
#include <vector>

namespace Maho::Skirmish
{
namespace
{
constexpr auto Observer = R"lua(
    Maho.GameplayFeature {
        Name="Observer", Order=10, Before={"Battle"},
        OnFixedTick=function(ctx) end
    }
)lua";

struct FTrafficMatch
{
    const FCatalog& Data;
    FSession Game;
    const FView& V;

    FTrafficMatch(const FCatalog& In, int Budget)
        : Data(In), Game(In, {.Country = 7, .Enemy = 8, .Units = Budget, .Crates = false, .Seed = 1}, Observer),
          V(Game.View())
    {
    }

    void Check(bool Pass, const char* Reason) const
    {
        if (!Pass) throw std::runtime_error("traffic frame " + std::to_string(V.Frame) + " " + Reason);
    }

    void Until(int Frame)
    {
        while (V.Frame < Frame && V.Winner < 0) Game.Step();
        Check(V.Frame == Frame, "match ended early");
    }

    const FActor& Unit(int Id) const
    {
        const auto* A = Actor(V, Id);
        Check(A != nullptr, "actor missing");
        return *A;
    }

    std::vector<int> Find(std::string_view Name, int X, int Y, std::size_t Count) const
    {
        std::vector<int> Result;
        for (const auto& A : V.Actors)
            if (!A.Team && Data.Rules[A.Type].Id == Name && std::round(A.X) == X && std::round(A.Y) == Y)
                Result.push_back(A.Serial);
        Check(Result.size() == Count, "unexpected opening force");
        return Result;
    }

    void At(int Id, int X, int Y) const
    {
        const auto& A = Unit(Id);
        Check(std::hypot(A.X - X, A.Y - Y) <= .08f && A.Clearance < 0 && !A.Moving, "resting position");
    }
};
} // namespace

void VerifyTraffic(const FCatalog& Data)
{
    // These scenarios reproduce orders.js settleTraffic on MP14T2 using
    // only opening-force options and player orders, never position edits.
    for (bool Deployed : {false, true})
    {
        FTrafficMatch M(Data, 8);
        const auto Squad = M.Find("PLA", 27, 61, 3);
        const int Tank = M.Find("LTNK", 31, 61, 1).front();
        if (Deployed) M.Game.Send({EAction::Deploy, 0, Squad[0]});
        M.Game.Send({EAction::Move, 0, Tank, 0, 27, 61});
        M.Until(63);
        for (int Id : Squad)
            M.Check(M.Unit(Id).Clearance < 0 && !M.Unit(Id).Moving, "three spaced infantry can share one cell");
        M.Until(64);
        if (Deployed)
        {
            M.Check(M.Unit(Tank).Clearance == Key(26, 60), "deployed infantry has priority");
            M.Until(128);
            M.At(Tank, 26, 60);
            M.Check(M.Find("PLA", 27, 61, 3) == Squad && M.Unit(Squad[0]).Stance, "stationary squad");
        }
        else
        {
            for (int I = 0; I < 3; ++I)
            {
                const auto& A = M.Unit(Squad[I]);
                M.Check(A.Clearance == Key(26, 60 + I) && A.ClearUntil == 214, "unique reservations in map order");
                M.Check(std::round(A.X) == 27 && std::round(A.Y) == 61, "reservation must not teleport");
            }
            const auto Before = M.Unit(Squad[0]);
            M.Until(65);
            const auto& After = M.Unit(Squad[0]);
            const float Step = std::hypot(After.X - Before.X, After.Y - Before.Y);
            M.Check(After.Moving && std::abs(Step - Data.Rule("PLA").Speed) < .0001f, "normal walking speed");
            M.Until(128);
            M.At(Tank, 27, 61);
            for (int I = 0; I < 3; ++I) M.At(Squad[I], 26, 60 + I);
        }
    }

    {
        FTrafficMatch M(Data, 2);
        const auto Pair = M.Find("PLA", 31, 57, 2);
        M.Game.Send({EAction::Move, 0, Pair[0], 0, 31, 57});
        M.Until(7);
        M.Game.Send({EAction::Move, 0, Pair[1], 0, 31, 57});
        M.Until(15);
        M.Check(M.Unit(Pair[1]).Clearance < 0, "separation cadence");
        M.Until(16);
        M.Check(M.Unit(Pair[1]).Clearance == Key(30, 56), "overlapping infantry must separate");
        M.Until(48);
        M.At(Pair[0], 31, 57);
        M.At(Pair[1], 30, 56);
    }

    for (bool Force : {false, true})
    {
        FTrafficMatch M(Data, 3);
        const int Tank = M.Find("LTNK", 31, 57, 1).front();
        M.Game.Send({EAction::Move, 0, Tank, 0, 31, 53});
        M.Until(63);
        if (Force) M.Game.Send({EAction::ForceAttack, 0, Tank, 0, 36, 53});
        M.Until(64);
        M.Check(M.Unit(Tank).Clearance == (Force ? Key(31, 52) : Key(30, 52)), "retain fire range");
        if (!Force) M.Game.Send({EAction::Move, 0, Tank, 0, 33, 54});
        M.Until(65);
        M.Check((M.Unit(Tank).Clearance >= 0) == Force, "a new move cancels clearance");
        M.Until(128);
        if (Force)
        {
            M.At(Tank, 31, 52);
            const auto It = M.V.PlayerOrders.find(Tank);
            M.Check(It != M.V.PlayerOrders.end() && It->second.Force && It->second.X == 36 && It->second.Y == 53,
                    "forced attack was overwritten");
        }
        else
            M.At(Tank, 33, 54);
    }
    std::puts("PASS traffic: three infantry slots, spacing, reservations, deployment priority, force and override.");
}
} // namespace Maho::Skirmish
