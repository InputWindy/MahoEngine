#include "Gameplay/Battle.h"
#include "Gameplay/Formation.h"

namespace Maho::Skirmish
{
// A route is published on key release and delivered at the next fixed step.
// Ordinary commands issued in the same input frame already took effect by
// then. A second submission supersedes only the affected members' drafts.
void FBattleFeature::DeliverRoutes()
{
    if (World.Houses[0].DefeatFrame || Commands.empty()) return;
    std::map<int, std::deque<FCommand>> Plans;
    for (auto C : Commands)
    {
        const int Id = C.Subject;
        if (C.Team || !Live.contains(Id)) continue;
        if (!C.Planned)
        {
            if (C.Action == EAction::Stop || C.Action == EAction::Move || C.Action == EAction::AttackMove ||
                C.Action == EAction::Attack || C.Action == EAction::ForceAttack || C.Action == EAction::Guard)
                Plans.erase(Id);
            continue;
        }
        const auto& A = Get(Id);
        if (A.Team || A.HP <= 0 || A.Riding || Type(A).Building) continue;
        switch (C.Action)
        {
        case EAction::QueueForceAttack: C.Action = EAction::ForceAttack; break;
        case EAction::QueueAttack: C.Action = EAction::Attack; break;
        case EAction::QueueMove: C.Action = EAction::Move; break;
        case EAction::QueueAttackMove: C.Action = EAction::AttackMove; break;
        default: continue;
        }
        if (C.RouteStart) Plans[Id].clear();
        if (!Plans.contains(Id) || Plans.at(Id).size() >= 16) continue;
        C.Planned = C.RouteStart = false;
        Plans.at(Id).push_back(std::move(C));
    }
    if (Plans.empty()) return;
    // Assign every leg now. Staggered arrivals must not collapse the
    // formation onto a single cell on later legs or patrol cycles.
    std::map<std::pair<int, int>, std::vector<FCommand*>> Legs;
    for (auto& [Id, Plan] : Plans)
    {
        int Index = 0;
        for (auto& C : Plan)
        {
            const int Cell = Key(C.X, C.Y);
            if (!C.Target && C.Action != EAction::ForceAttack &&
                !(Type(Get(Id)).Miner && World.Minerals.contains(Cell)))
                Legs[{Index, Cell}].push_back(&C);
            ++Index;
        }
    }
    if (!Legs.empty()) MarkFoundations(Data, World, Blocked);
    for (const auto& [Leg, Members] : Legs)
    {
        FFormation Cells(Data, Blocked, Leg.second % 512, Leg.second / 512, Members.size());
        for (auto* C : Members) Cells.Assign(Type(Get(C->Subject)), C->X, C->Y);
    }
    for (auto& [Id, Plan] : Plans)
    {
        const auto& O = Orders(Id);
        if (O.Guard || (O.Force && !O.Target) || (!O.Moving && !O.Target))
        {
            Orders(Id) = {};
            Routes.erase(Id);
            Waypoints[Id] = std::move(Plan);
            NextOrder(Id);
        }
        else
        {
            auto& Tail = Waypoints[Id];
            Tail.insert(Tail.end(), Plan.begin(), Plan.end());
        }
    }
}

void FBattleFeature::NextOrder(int Id)
{
    // Execute may erase the actor's queue. Keep it detached while skipping
    // dead or invalid targets. Only a successfully begun node can repeat.
    auto Pending = Waypoints.extract(Id);
    if (Pending.empty()) return;
    auto& Queue = Pending.mapped();
    while (!Queue.empty())
    {
        auto Next = std::move(Queue.front());
        Queue.pop_front();
        if (Next.Target && (!Live.contains(Next.Target) || Get(Next.Target).HP <= 0)) continue;
        Execute(Next);
        const auto& O = Orders(Id);
        if (!O.Moving && !O.Target && !O.Force && !O.Guard) continue;
        if (Next.Loop) Queue.push_back(std::move(Next));
        break;
    }
    if (!Queue.empty()) Waypoints.insert(std::move(Pending));
}
} // namespace Maho::Skirmish
