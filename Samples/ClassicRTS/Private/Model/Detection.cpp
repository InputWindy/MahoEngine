#include "Model/Match.h"

#include <algorithm>
#include <cmath>

namespace Maho::Skirmish
{
namespace
{
bool Alive(const FActor& A) { return A.HP > 0 && !A.Riding; }

double Distance(const FActor& X, const FActor& A)
{
    return std::hypot(double(X.X) - A.X, double(X.Y) - A.Y);
}

// intelligence.js stamps building and sonar ranges onto whole map cells.
// Their outer ring is excluded, unlike mobile sight and proximity tests.
bool WithinSensor(const FActor& X, const FActor& A, int Radius)
{
    const double DX = std::round(X.X) - std::round(A.X), DY = std::round(X.Y) - std::round(A.Y);
    return DX * DX + DY * DY < double(Radius) * Radius;
}

int Sight(const FCatalog& Data, const FActor& A)
{
    const auto& R = Data.Rules[A.Type];
    const int Step = R.Cost * Data.VeteranRatio;
    const int Rank = Step ? int(A.Experience / Step) : 0;
    const auto HasSight = [](const auto& List) { return std::find(List.begin(), List.end(), "SIGHT") != List.end(); };
    return Data.SightRadius(R, (Rank > 0 && HasSight(R.VeteranAbilities)) ||
                                   (Rank > 1 && HasSight(R.EliteAbilities)));
}
} // namespace

bool FView::Concealed(const FCatalog& Data, const FActor& A) const
{
    if (A.Team < 0 || A.Build || A.FlashUntil > Frame) return false;
    const auto& R = Data.Rules[A.Type];
    if (R.Agent) return A.DisguiseType >= 0;
    if (!R.Cloakable || A.ExposedUntil > Frame) return false;
    return !R.DisguiseWhenStill ||
           (!A.Moving && A.StillSince >= 0 && Frame - A.StillSince >= Data.CloakingStages);
}

bool FView::Detected(const FCatalog& Data, const FActor& A, int Team) const
{
    if (A.Team == Team || !Concealed(Data, A)) return true;
    if (Team < 0 || Team >= int(Houses.size())) return false;
    const auto& R = Data.Rules[A.Type];
    for (const auto& X : Actors)
    {
        if (X.Team != Team || !Alive(X) || X.Build || X.Selling) continue;
        const auto& Sensor = Data.Rules[X.Type];
        if (Sensor.Powered && !Houses[Team].Powered()) continue;
        if (R.Underwater)
        {
            if ((Sensor.Sensors || Sensor.SensorArray) && WithinSensor(X, A, Sensor.SensorsSight)) return true;
            continue;
        }
        if (!R.Agent && !Sensor.Building && Distance(X, A) <= 1.3) return true;
        if (!Sensor.DetectDisguise) continue;
        if (Sensor.Building ? WithinSensor(X, A, Sensor.DetectDisguiseRange) : Distance(X, A) <= Sight(Data, X))
            return true;
    }
    return false;
}

bool FView::Obscured(const FCatalog& Data, const FActor& A, int Team) const
{
    if (A.Team == Team || Gaps.empty()) return false;
    const bool Covered = std::any_of(Gaps.begin(), Gaps.end(), [&](int Serial) {
        const auto* X = Actor(*this, Serial);
        return X && X->Team != Team && X->Team >= 0 && X->Team < int(Houses.size()) && Alive(*X) &&
               Houses[X->Team].Powered() && Distance(*X, A) <= Data.Rules[X->Type].GapRadiusInCells;
    });
    return Covered && std::none_of(Actors.begin(), Actors.end(), [&](const FActor& X) {
        return X.Team == Team && Alive(X) && !X.Build && Distance(X, A) <= Sight(Data, X);
    });
}

bool FView::VisibleTerrain(const FCatalog& Data, const FActor& A) const
{
    if (A.Team == 0) return true;
    if (!Revealed)
    {
        const auto* C = Data.Cell(int(std::round(A.X)), int(std::round(A.Y)));
        if (!C || !Known(Data, *C)) return false;
    }
    return !Obscured(Data, A, 0);
}

bool FView::DisplayActor(const FCatalog& Data, const FActor& A) const
{
    return Alive(A) && VisibleTerrain(Data, A) &&
           (Detected(Data, A, 0) || A.DisguiseType >= 0 || Data.Rules[A.Type].DisguiseWhenStill);
}

int FView::RadarTeam(const FCatalog& Data, const FActor& A) const
{
    if (!Alive(A) || (A.Team != 0 && Data.Rules[A.Type].RadarInvisible) || !VisibleTerrain(Data, A)) return -2;
    if (Detected(Data, A, 0)) return A.Team;
    return A.DisguiseType >= 0 ? A.DisguiseTeam : -2;
}
} // namespace Maho::Skirmish
