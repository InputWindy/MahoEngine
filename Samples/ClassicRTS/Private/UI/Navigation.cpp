#include "UI/Controller.h"
#include <algorithm>
#include <cmath>
#include <iterator>

namespace Maho::Skirmish
{
namespace
{
using K = HAL::EKey;
constexpr std::size_t MaxReports = 8;
int Tile(float Position) { return int(std::round(Position)); }
} // namespace

void FController::CameraAt(int X, int Y)
{
    S.Following = 0;
    // screen.js center puts the focus slightly above the middle of the field.
    if (const auto* C = Data.Cell(X, Y))
        Pan(C->Px - 324 - S.CameraX, C->Py - 230 - S.CameraY);
}

void FController::CameraOn(int Serial)
{
    if (const auto* A = Actor(View(), Serial)) CameraAt(Tile(A->X), Tile(A->Y));
}

void FController::Follow()
{
    const int Id = S.Following;
    if (!Id) return;
    const auto* A = Actor(View(), Id);
    if (!A || A->Team || std::find(S.Selected.begin(), S.Selected.end(), Id) == S.Selected.end())
    {
        S.Following = 0;
        return;
    }
    CameraOn(Id);
    S.Following = Id;
}

void FController::MarkField()
{
    const auto* C = Data.Cell(S.CellX, S.CellY);
    if (!C || !C->Inside) return;
    S.Markers.push_back(Key(C->X, C->Y));
    if (S.Markers.size() > MaxReports) S.Markers.erase(S.Markers.begin());
    S.PingX = C->X;
    S.PingY = C->Y;
    S.PingUntil = View().Frame + 28;
    S.HostilePing = false;
    Play("ucommand");
    ResetMode();
}

void FController::RecordAlarms(std::span<const FEffect> Effects)
{
    // Web combat.js logHit applies RadarCombatFlashTime and the first
    // RadarEventSuppressionDistances entry to the most recent alarm only.
    for (const auto& E : Effects)
    {
        if (E.Age != 0 || E.Name != "alarm") continue;
        if (!S.Reports.empty())
        {
            const auto& Last = S.Reports.front();
            if (View().Frame - Last.Frame < 49 && std::hypot(E.X - Last.X, E.Y - Last.Y) < 8) continue;
        }
        S.Reports.insert(S.Reports.begin(), FAlarm{Tile(E.X), Tile(E.Y), View().Frame});
        if (S.Reports.size() > MaxReports) S.Reports.pop_back();
    }
}

bool FController::Selectable(const FActor& A) const
{
    const auto& R = Data.Rules[A.Type];
    return A.HP > 0 && !A.Team && !A.Riding && !R.Payload && R.Selectable;
}

std::vector<int> FController::ScreenTroops() const
{
    // navigation.js uses the visible unit rectangles in screen.js draw order.
    std::vector<std::pair<int, int>> Visible;
    for (const auto& A : View().Actors)
    {
        const auto& R = Data.Rules[A.Type];
        if (R.Building || !Selectable(A)) continue;
        const auto [X, Y] = Project(Data, S, A.X, A.Y);
        const int OriginY = Y - (R.Air ? 44 : 0);
        if (X >= 0 && X < FieldWidth && OriginY >= 0 && OriginY < FieldHeight)
            Visible.emplace_back(Y + (R.Air ? 600 : 0), A.Serial);
    }
    std::sort(Visible.begin(), Visible.end());
    std::vector<int> Result;
    for (const auto& Entry : Visible) Result.push_back(Entry.second);
    return Result;
}

void FController::SelectSubset(K Key, bool Extend)
{
    auto& N = Navigation;
    if (N.SubsetKey != Key || N.LastSubset != S.Selected)
    {
        N.SubsetKey = Key;
        N.SubsetPool = S.Selected.empty() ? ScreenTroops() : S.Selected;
        N.Cycle = 0;
        Extend = false;
    }
    else
        N.Cycle = (N.Cycle + 1) % 3;

    // Keep the source IDs, not a stale classification. Damage and rank
    // can change between presses; the cycle has no double-tap time limit.
    std::array<std::vector<int>, 3> Subsets;
    for (int Id : N.SubsetPool)
    {
        const auto* A = Actor(View(), Id);
        if (!A || !Selectable(*A)) continue;
        const auto& R = Data.Rules[A->Type];
        const int Step = R.Cost * Data.VeteranRatio;
        const int Rank = Step > 0 ? std::min(2, int(A->Experience / Step)) : 0;
        const int Damage = A->HP * 4 <= R.Strength ? 0 : A->HP * 2 <= R.Strength ? 1 : 2;
        Subsets[Key == K::U ? Damage : 2 - Rank].push_back(Id);
    }
    if (!S.Classic)
        for (int I = 0; I < 2 && Subsets[N.Cycle].empty(); ++I) N.Cycle = (N.Cycle + 1) % 3;
    if (!Extend) S.Selected.clear();
    std::set<int> Seen(S.Selected.begin(), S.Selected.end());
    for (int Id : Subsets[N.Cycle])
        if (Seen.insert(Id).second) S.Selected.push_back(Id);
    N.LastSubset = S.Selected;
    N.ExpandedKey = K::Unknown;
}

void FController::ExpandSelection(K Key, bool Extend)
{
    const bool Similar = Key == K::T;
    if (Similar && S.Selected.empty()) return;
    auto& N = Navigation;
    const std::set<int> Before(S.Selected.begin(), S.Selected.end());
    std::set<int> Types;
    if (Similar)
        for (const auto& A : View().Actors)
            if (Before.contains(A.Serial)) Types.insert(A.Type);
    const auto Eligible = [&](const FActor& A) {
        const auto& R = Data.Rules[A.Type];
        return Selectable(A) && !R.Building && (Similar ? Types.contains(A.Type) : R.SelectableCombatant);
    };
    auto Visible = ScreenTroops();
    std::erase_if(Visible, [&](int Id) { return !Eligible(*Actor(View(), Id)); });
    const bool All = (N.ExpandedKey == Key && N.Expanded == S.Selected) ||
                     std::all_of(Visible.begin(), Visible.end(), [&](int Id) { return Before.contains(Id); });
    if (Similar || Extend)
        std::erase_if(S.Selected, [&](int Id) {
            const auto* A = Actor(View(), Id);
            return !A || !Selectable(*A);
        });
    else
        S.Selected.clear();
    std::set<int> Seen(S.Selected.begin(), S.Selected.end());
    if (All)
    {
        for (const auto& A : View().Actors)
            if (Eligible(A) && Seen.insert(A.Serial).second) S.Selected.push_back(A.Serial);
    }
    else
        for (int Id : Visible)
            if (Seen.insert(Id).second) S.Selected.push_back(Id);
    N.ExpandedKey = All ? Key : K::Unknown;
    N.Expanded = S.Selected;
    N.SubsetKey = K::Unknown;
}

void FController::ReleaseType()
{
    const double Down = Navigation.TypeDown;
    Navigation.TypeDown = -1;
    if (Down < 0 || S.UISeconds - Down > .5 || S.Page != EPage::Battle || View().Winner >= 0) return;
    ExpandSelection(K::T, true);
    Layout();
}

bool FController::Navigate(K Pressed)
{
    const auto EitherKey = [&](K A, K B) { return HeldKeys[unsigned(A)] || HeldKeys[unsigned(B)]; };
    const bool Control = EitherKey(K::LeftControl, K::RightControl);
    const bool Shift = EitherKey(K::LeftShift, K::RightShift);
    auto& N = Navigation;
    const bool Repeated = Pressed == N.Previous && S.UISeconds - N.LastKey < .5;
    N.Previous = Pressed;
    N.LastKey = S.UISeconds;

    if ((Pressed == K::Enter && EitherKey(K::LeftAlt, K::RightAlt)) ||
        (Pressed == K::F && (Control || !S.Classic)))
    {
        CancelPointer();
        if (ToggleFullscreen && !ToggleFullscreen()) Hint("無法切換全螢幕");
        return true;
    }
    if (Pressed >= K::Digit1 && Pressed <= K::Digit0)
    {
        NumberGroup(int(Pressed) - int(K::Digit1), Repeated, true);
        return true;
    }
    if (Pressed >= K::F1 && Pressed <= K::F4)
    {
        const int Index = int(Pressed) - int(K::F1);
        if (!S.Classic && !Control)
        {
            Activate({EButton::Tab, 0, 0, 0, 0, Index});
            return true;
        }
        auto& B = S.Bookmarks[Index];
        if (Control)
            B = {S.CameraX, S.CameraY, true};
        else if (B.Set)
        {
            S.Following = 0;
            Pan(B.X - S.CameraX, B.Y - S.CameraY);
            return true;
        }
        S.NavigationHint = (Control ? "設定書籤 " : "尚未設定書籤 ") + std::to_string(Index + 1);
        S.HintUntil = S.UISeconds + 2.0;
        return true;
    }
    switch (Pressed)
    {
    case K::PageUp:
    case K::PageDown:
    case K::Home:
    case K::End:
        S.Scroll += (Pressed == K::Home || Pressed == K::PageUp ? -1 : 1) * (Shift ? 6 : 1);
        break;
    case K::Keypad5:
        if (!S.Selected.empty()) CameraOn(S.Selected.front());
        break;
    case K::H:
        S.Following = 0;
        for (auto Suffix : {"CNST", "MCV"})
            for (const auto& A : View().Actors)
                if (!A.Team && Data.Rules[A.Type].Id.ends_with(Suffix))
                {
                    CameraOn(A.Serial);
                    return true;
                }
        Center();
        break;
    case K::N:
    case K::M: {
        if (Pressed == K::M && (Control || !S.Classic))
        {
            S.Muted = !S.Muted;
            break;
        }
        std::vector<int> Units;
        for (const auto& A : View().Actors)
        {
            const auto& R = Data.Rules[A.Type];
            if (!R.Building && Selectable(A)) Units.push_back(A.Serial);
        }
        if (Units.empty()) break;
        const int Current = S.Selected.empty() ? 0 : S.Selected.front();
        const auto It = std::find(Units.begin(), Units.end(), Current);
        const auto Count = Units.size();
        const bool Next = Pressed == K::N;
        const auto Index = It == Units.end() ? (Next ? 0 : Count - 1)
                                             : (std::size_t(It - Units.begin()) + (Next ? 1 : Count - 1)) % Count;
        ResetMode();
        N.SubsetKey = N.ExpandedKey = K::Unknown;
        S.Selected = {Units[Index]};
        CameraOn(S.Selected.front());
        Play("ucommand");
        break;
    }
    case K::U:
    case K::Y:
        SelectSubset(Pressed, Shift);
        break;
    case K::T:
        N.TypeDown = S.UISeconds;
        break;
    case K::F:
        S.Following = S.Following || S.Selected.empty() ? 0 : S.Selected.front();
        Follow();
        break;
    case K::B: {
        if (Control || !S.Classic)
            S.AlwaysBars = !S.AlwaysBars;
        else
        {
            const bool Previous = S.Marking;
            ResetMode();
            S.Marking = !Previous;
        }
        break;
    }
    case K::Delete:
        if (!S.Markers.empty())
        {
            auto Which = std::prev(S.Markers.end());
            if (S.CellX >= 0)
            {
                const auto Distance = [&](int Id) { return std::hypot(Id % 512 - S.CellX, Id / 512 - S.CellY); };
                Which = std::min_element(S.Markers.begin(), S.Markers.end(),
                                         [&](int A, int B) { return Distance(A) < Distance(B); });
            }
            S.Markers.erase(Which);
        }
        break;
    case K::Space: {
        if (!S.Classic || Shift || S.Reports.empty()) return false;
        N.AlarmIndex = S.UISeconds - N.LastAlarm < 1.6 ? (N.AlarmIndex + 1) % S.Reports.size() : 0;
        N.LastAlarm = S.UISeconds;
        const auto& Report = S.Reports[N.AlarmIndex];
        CameraAt(Report.X, Report.Y);
        break;
    }
    case K::C:
        S.CheerUntil = View().Frame + 55;
        break;
    default:
        return false;
    }
    Layout();
    return true;
}
} // namespace Maho::Skirmish
