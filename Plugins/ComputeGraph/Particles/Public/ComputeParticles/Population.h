// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <ComputeParticles/Simulation.h>

namespace Maho::ComputeParticles
{
// An outer identity is required because two simulations can generate the
// same local row key. Never reuse a world token while old work can arrive.
struct FEmitterId
{
    std::uint64_t World{}, Owner{}, Incarnation{};
    auto operator<=>(const FEmitterId&) const = default;
};

struct FEmitterTicket
{
    FEmitterId Id;
    FStepTicket At;
    bool operator==(const FEmitterTicket&) const = default;
};

struct FAdmission
{
    std::uint64_t Owner{};
    std::uint32_t Priority{};
    FSchedule Schedule{};
};

struct FPopulationBudget
{
    std::uint32_t Instances{}, Rows{}, SourcesPerStep{}, RequestsPerBatch{};
};

struct FReservations
{
    std::uint32_t Instances{}, Rows{}, SourcesPerStep{};
    bool operator==(const FReservations&) const = default;
};

// Single owner, one confirmed clock. A group contains compatible simulation
// schemas. Every scheduled emitter receives one update, even with no input.
// Reservations are conservative limits on logical counts, not allocator bytes.
template<class TEvent,class TData>
class TPopulation
{
public:
    using FState=TSimulation<TEvent,TData>;
    struct FBatch
    {
        FEmitterTicket Ticket;
        std::span<const TEvent> Events;
    };

    TPopulation(std::uint64_t InWorld,FPopulationBudget Limits,std::uint64_t InitialStep=0)
        : World(InWorld),Step(InitialStep),Budget(Limits) {}

    [[nodiscard]] std::uint64_t Now() const noexcept { return Step; }
    [[nodiscard]] FReservations Reserved() const noexcept { return Used; }
    [[nodiscard]] const FState* Find(FEmitterId Id) const noexcept
    {
        const auto It=Entries.find(Id.Owner);
        return It!=Entries.end() && It->second.Id==Id ? &It->second.State : nullptr;
    }
    [[nodiscard]] std::optional<FEmitterTicket> Ticket(FEmitterId Id) const noexcept
    {
        const auto It=Entries.find(Id.Owner);
        if (It==Entries.end() || It->second.Id!=Id || It->second.Draining ||
            Step==std::numeric_limits<std::uint64_t>::max()) return {};
        return FEmitterTicket{Id,It->second.State.Ticket(Step+1)};
    }

    // Higher priority, then lower owner ID wins. Existing reservations are
    // never evicted. Valid requests that do not fit are omitted from Accepted.
    // Malformed or duplicate requests reject the entire batch.
    [[nodiscard]] bool Admit(std::span<const FAdmission> Requests,std::vector<FEmitterId>& Accepted)
    {
        if (!World || Requests.size()>Budget.RequestsPerBatch ||
            Step==std::numeric_limits<std::uint64_t>::max()) return false;
        std::vector<FAdmission> Sorted(Requests.begin(),Requests.end());
        std::ranges::sort(Sorted,{},&FAdmission::Owner);
        std::uint64_t Last=0;
        for (const auto& R:Sorted)
        {
            if (!R.Owner || R.Owner==Last || !R.Schedule.Valid() || Entries.contains(R.Owner)) return false;
            Last=R.Owner;
        }
        std::ranges::sort(Sorted,[](const FAdmission& A,const FAdmission& B)
        {
            return A.Priority==B.Priority ? A.Owner<B.Owner : A.Priority>B.Priority;
        });
        auto Remaining=Used;
        auto Serial=LastIncarnation;
        std::vector<FEmitterId> Selected;
        std::map<std::uint64_t,FEntry> Added;
        for (const auto& R:Sorted)
        {
            if (Remaining.Instances>=Budget.Instances) break;
            if (R.Schedule.Capacity>Budget.Rows-Remaining.Rows ||
                R.Schedule.MaxPerStep>Budget.SourcesPerStep-Remaining.SourcesPerStep) continue;
            if (Serial==std::numeric_limits<std::uint64_t>::max()) return false;
            const FEmitterId Id{World,R.Owner,++Serial};
            Added.emplace(Id.Owner,FEntry{Id,R.Schedule,{},false});
            Selected.push_back(Id);
            Reserve(Remaining,R.Schedule);
        }
        Entries.merge(Added);
        LastIncarnation=Serial;
        Used=Remaining;
        Accepted=std::move(Selected);
        return true;
    }

    // Drain rejects new external input and lets existing particles and their
    // feedback finish. Use Remove to end an unbounded feedback chain.
    [[nodiscard]] bool Drain(FEmitterId Id)
    {
        const auto It=Entries.find(Id.Owner);
        if (It==Entries.end() || It->second.Id!=Id) return false;
        if (Finished(It->second.State)) return Remove(Id);
        It->second.Draining=true;
        return true;
    }
    [[nodiscard]] bool Remove(FEmitterId Id)
    {
        const auto It=Entries.find(Id.Owner);
        if (It==Entries.end() || It->second.Id!=Id) return false;
        --Used.Instances;
        Used.Rows-=It->second.Rules.Capacity;
        Used.SourcesPerStep-=It->second.Rules.MaxPerStep;
        Entries.erase(It);
        return true;
    }

    // One batch per externally driven emitter. All callbacks receive its
    // FEmitterId before the usual TSimulation parameters. The candidate may
    // alias this population. Any rejected emitter rolls back the whole step.
    template<class TCount,class TSpawn,class TUpdate>
    [[nodiscard]] bool Advance(std::uint64_t To,std::span<const FBatch> Inputs,TCount&& Count,
                               TSpawn&& Spawn,TUpdate&& Update,TPopulation& Out) const
    {
        if (!World || Step==std::numeric_limits<std::uint64_t>::max() ||
            To!=Step+1 || Inputs.size()>Entries.size()) return false;
        std::map<std::uint64_t,std::span<const TEvent>> Batches;
        for (const auto& B:Inputs)
        {
            if (Ticket(B.Ticket.Id)!=B.Ticket ||
                !Batches.emplace(B.Ticket.Id.Owner,B.Events).second) return false;
        }
        TPopulation Next(World,Budget,To);
        Next.LastIncarnation=LastIncarnation;
        for (const auto& [Owner,Entry]:Entries)
        {
            const auto It=Batches.find(Owner);
            const auto Events=It!=Batches.end() ? It->second : std::span<const TEvent>{};
            FEntry Candidate{Entry.Id,Entry.Rules,{},Entry.Draining};
            if (!Entry.State.Advance(Entry.Rules,Entry.State.Ticket(To),Events,
                [&](const TEvent& Event){return Count(Entry.Id,Event);},
                [&](const TEvent& Event,FIdentity Key,typename TData::FRow& Row)
                { return Spawn(Entry.Id,Event,Key,Row); },
                [&](FIdentity Key,typename TData::FRow& Row,const auto& Send)
                { return Update(Entry.Id,Key,Row,Send); },Candidate.State)) return false;
            if (Candidate.Draining && Finished(Candidate.State)) continue;
            Reserve(Next.Used,Entry.Rules);
            Next.Entries.emplace(Owner,std::move(Candidate));
        }
        Out=std::move(Next);
        return true;
    }

private:
    struct FEntry
    {
        FEmitterId Id;
        FSchedule Rules;
        FState State;
        bool Draining{};
    };
    static bool Finished(const FState& State)
    {
        return !State.Rows().Size() && State.Pending().empty();
    }
    static void Reserve(FReservations& Totals,FSchedule Schedule)
    {
        ++Totals.Instances;
        Totals.Rows+=Schedule.Capacity;
        Totals.SourcesPerStep+=Schedule.MaxPerStep;
    }
    std::uint64_t World{},Step{},LastIncarnation{};
    FPopulationBudget Budget;
    FReservations Used;
    std::map<std::uint64_t,FEntry> Entries;
};
} // namespace Maho::ComputeParticles
