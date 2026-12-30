#include "UI/Controller.h"
#include <algorithm>
#include <set>

namespace Maho::Skirmish
{
using K = HAL::EKey;

void FController::Hint(std::string Message)
{
    S.NavigationHint = std::move(Message);
    S.HintUntil = S.UISeconds + 2;
}

std::vector<int> FController::MembersOf(int Index) const
{
    // Resolve in actor order. Hidden passengers retain a binding but cannot be recalled.
    const auto& Group = Groups.at(Index);
    std::vector<int> Result;
    if (Group.empty()) return Result;
    const std::set<int> Members(Group.begin(), Group.end());
    for (const auto& Unit : View().Actors)
        if (Members.contains(Unit.Serial) && Selectable(Unit)) Result.push_back(Unit.Serial);
    return Result;
}

void FController::AssignGroup(int Index)
{
    const std::set<int> Selection(S.Selected.begin(), S.Selected.end());
    std::set<int> Keep;
    std::vector<int> Assigned;
    for (const auto& A : View().Actors)
    {
        if (A.HP <= 0) continue;
        if (Selection.contains(A.Serial) && Selectable(A))
            Assigned.push_back(A.Serial);
        else
            Keep.insert(A.Serial);
        Keep.insert(A.Passengers.begin(), A.Passengers.end());
    }
    for (auto& Other : Groups)
        std::erase_if(Other, [&](int Id) { return !Keep.contains(Id); });
    Groups.at(Index) = std::move(Assigned);
}

bool FController::Guardable(const FActor& Unit) const
{
    const auto& R = Data.Rules[Unit.Type];
    return !Unit.Team && Unit.HP > 0 && !Unit.Riding && !R.Building && !R.Payload && !R.AirportBound &&
           !R.Miner && R.HasPrimaryEntry && R.Primary != "DefuseKit" && R.Primary != "MakeupKit" &&
           R.Primary != "none";
}

bool FController::CanAssault() const
{
    for (int Id : S.Selected)
        if (const auto* Unit = Actor(View(), Id))
        {
            const auto& R = Data.Rules[Unit->Type];
            if (R.Building || R.Kind == 'A' || !R.HasPrimaryEntry || R.PreventAttackMove) return false;
        }
    return true;
}

void FController::DeploySelection()
{
    bool Eligible = false;
    for (int Id : S.Selected)
    {
        const auto* Unit = Actor(View(), Id);
        if (!Unit || Unit->Team || Unit->HP <= 0) continue;
        const auto& R = Data.Rules[Unit->Type];
        if (!R.DeployTank && !R.Id.ends_with("MCV") && !R.Id.ends_with("CNST") && Unit->Passengers.empty() &&
            !(R.DeployFire && R.Secondary == "PsiWave") &&
            !(R.Foot && (R.Deployable || R.Id == "E1" || R.Id == "PLA" || R.Id == "DESO"))) continue;
        Eligible = true;
        if (Unit->Build || Unit->Selling || Unit->Riding || Unit->Egress.Plant) continue;
        Session->Send({EAction::Deploy, 0, Id});
    }
    if (!Eligible) return Hint("請選擇可部署單位");
    // The fixed step emits the deployment result. A failed attempt must not change tabs.
    ResetMode();
    S.HintUntil = 0;
}

void FController::Footer(int Id, bool Right)
{
    if (S.Page != EPage::Battle || View().Winner >= 0 || (S.Route.Active() && Id != 9)) return;
    const auto Either = [&](K Left, K Other) { return HeldKeys[unsigned(Left)] || HeldKeys[unsigned(Other)]; };
    const auto AnySelected = [&](auto Test) {
        return std::any_of(S.Selected.begin(), S.Selected.end(), [&](int Serial) {
            const auto* A = Actor(View(), Serial);
            return A && Test(*A);
        });
    };
    if (Id == 0 || Id == 1)
    {
        const auto Team = MembersOf(Id);
        const auto Name = "第 " + std::to_string(Id + 1) + " 隊";
        if (Right)
        {
            Groups[Id].clear();
            if (!Team.empty()) Hint("已解除" + Name + "編組");
            return;
        }
        ResetMode();
        if (Team.empty() || Either(K::LeftControl, K::RightControl))
        {
            if (!AnySelected([&](const auto& A) { return Selectable(A); })) return Hint("請先選擇單位");
            AssignGroup(Id);
            Hint("已編成" + Name);
        }
        else if (!Either(K::LeftShift, K::RightShift) && std::all_of(Team.begin(), Team.end(), [&](int Serial) {
                     return std::find(S.Selected.begin(), S.Selected.end(), Serial) != S.Selected.end();
                 }))
            CameraOn(Team.front());
        else
            NumberGroup(Id, false, true);
        return;
    }
    if (Right) return;
    switch (Id)
    {
    case 3:
        if (!AnySelected([&](const auto& A) { return !Data.Rules[A.Type].Building; })) return Hint("請先選擇部隊");
        ResetMode();
        ExpandSelection(K::T, false);
        break;
    case 4:
        DeploySelection();
        break;
    case 6:
        if (!AnySelected([&](const auto& A) { return Guardable(A); })) return Hint("請先選擇可警戒部隊");
        KeyPress(K::G);
        break;
    case 9:
        if (S.Route.Active()) return FinishRoute(true);
        if (!S.Assault) ResetMode();
        Navigation.TypeDown = -1;
        RouteKey(K::Z);
        S.ButtonDraft = S.Route.Active();
        if (!S.ButtonDraft) Hint("請先選擇可移動單位");
        break;
    default:
        break;
    }
}
} // namespace Maho::Skirmish
