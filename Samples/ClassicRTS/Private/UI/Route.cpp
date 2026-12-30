#include "UI/Controller.h"
#include <algorithm>

namespace Maho::Skirmish
{
bool FController::RouteKey(HAL::EKey Key)
{
    using K = HAL::EKey;
    auto& Draft = S.Route;
    if (!Draft.Active())
    {
        if (Key != K::Z || S.Placing >= 0 || !S.Targeting.empty() || S.Repairing || S.Selling || S.Marking)
            return false;
        // The selection can change during editing. A route belongs to the
        // mobile units selected when Z went down, including for radar clicks.
        for (int Id : S.Selected)
            if (const auto* Unit = Actor(View(), Id);
                Unit && !Unit->Team && !Unit->Riding && !Data.Rules[Unit->Type].Building)
                Draft.Members.push_back(Id);
        return true;
    }
    if (Key >= K::Digit1 && Key <= K::Digit0 &&
        (HeldKeys[unsigned(K::LeftShift)] || HeldKeys[unsigned(K::RightShift)]) &&
        !HeldKeys[unsigned(K::LeftControl)] && !HeldKeys[unsigned(K::RightControl)] &&
        !HeldKeys[unsigned(K::LeftAlt)] && !HeldKeys[unsigned(K::RightAlt)])
    {
        const int Index = int(Key) - int(K::Digit1);
        const auto Before = Draft.Members.size();
        for (int Id : MembersOf(Index))
        {
            const auto* Unit = Actor(View(), Id);
            if (!Unit || Data.Rules[Unit->Type].Building || Unit->Riding ||
                std::find(Draft.Members.begin(), Draft.Members.end(), Id) != Draft.Members.end() ||
                std::any_of(Draft.Points.begin(), Draft.Points.end(), [Id](const auto& P) { return P.Target == Id; }))
                continue;
            Draft.Members.push_back(Id);
        }
        if (Before != Draft.Members.size())
        {
            S.Selected = Draft.Members;
            Hint("第 " + std::to_string((Index + 1) % 10) + " 隊加入路徑，共 " +
                 std::to_string(S.Selected.size()) + " 個單位");
        }
        return true;
    }
    switch (Key)
    {
    case K::Escape:
        FinishRoute(false);
        return true;
    case K::Delete:
    case K::Backspace:
        UndoRoutePoint();
        return true;
    case K::LeftShift:
    case K::RightShift:
    case K::LeftControl:
    case K::RightControl:
    case K::LeftAlt:
    case K::RightAlt:
    case K::A:
    case K::H:
    case K::Pause:
    case K::Space:
    case K::Up:
    case K::Down:
    case K::Left:
    case K::Right:
        return false;
    default:
        return true;
    }
}

void FController::UndoRoutePoint()
{
    auto& Draft = S.Route;
    if (Draft.Loop >= 0) Draft.Loop = -1;
    else if (!Draft.Points.empty()) Draft.Points.pop_back();
}

void FController::StageRoute(const FCell& Cell, const FActor* Target, EAction Mode)
{
    auto& Draft = S.Route;
    auto& Points = Draft.Points;
    if (!Cell.Inside || Draft.Loop >= 0 || (!Points.empty() && Points.back().Terminal)) return;
    if (!Target)
    {
        // Repeating the tail is a no-op. Revisiting an earlier empty cell
        // closes a loop, even when all sixteen slots are already in use.
        const auto It = std::find_if(Points.begin(), Points.end(), [&](const FRoutePoint& P) {
            return !P.Target && P.X == Cell.X && P.Y == Cell.Y;
        });
        if (It != Points.end())
        {
            if (&*It != &Points.back()) Draft.Loop = int(It - Points.begin());
            return;
        }
    }
    if (Points.size() >= FRouteDraft::Limit)
    {
        S.NavigationHint = "最多 16 個路徑點";
        S.HintUntil = S.UISeconds + 2;
        return;
    }
    if (Target && std::find(Draft.Members.begin(), Draft.Members.end(), Target->Serial) != Draft.Members.end())
        return;
    const auto EndsAtObject = [&](int Id) {
        const auto* Unit = Actor(View(), Id);
        if (!Unit) return false;
        const auto& R = Data.Rules[Unit->Type];
        return R.Engineer || R.Agent || (R.Occupier && Data.Rules[Target->Type].CanBeOccupied &&
                                              CanInteract(Data, *Unit, *Target));
    };
    const bool Force = Mode == EAction::ForceAttack;
    const bool Terminal = Target ? Target->Team == 0 ||
                                    std::any_of(Draft.Members.begin(), Draft.Members.end(), EndsAtObject)
                                 : Force;
    const auto Action = Force ? EAction::QueueForceAttack : Target ? EAction::QueueAttack :
                        Mode == EAction::AttackMove ? EAction::QueueAttackMove : EAction::QueueMove;
    Points.push_back({Cell.X, Cell.Y, Target ? Target->Serial : 0, Action, Terminal});
    Play("ucommand");
}

void FController::FinishRoute(bool Commit)
{
    S.ButtonDraft = SnapshotRoute = false;
    if (!S.Route.Active()) return;
    // A half-click belongs to the draft even if Z or Esc ends it before mouse-up.
    CancelPointer();
    const auto Plan = std::move(S.Route);
    S.Route = {};
    ResetMode();
    if (!Commit || !Session || S.Page != EPage::Battle || View().Winner >= 0) return;
    for (int Id : Plan.Members)
    {
        const auto* Unit = Actor(View(), Id);
        if (!Unit || Unit->Team || Unit->Riding || Data.Rules[Unit->Type].Building) continue;
        bool First = true;
        for (int I = 0; I < int(Plan.Points.size()); ++I)
        {
            const auto& P = Plan.Points[I];
            if (P.Target && !Actor(View(), P.Target)) continue;
            if (P.Action == EAction::QueueForceAttack && !CanForceAttack(Data.Rules[Unit->Type])) continue;
            FCommand C{P.Action, 0, Id, 0, P.X, P.Y, P.Target};
            C.Planned = true;
            C.RouteStart = First;
            C.Loop = Plan.Loop >= 0 && I >= Plan.Loop;
            Session->Send(std::move(C));
            First = false;
        }
    }
}
} // namespace Maho::Skirmish
