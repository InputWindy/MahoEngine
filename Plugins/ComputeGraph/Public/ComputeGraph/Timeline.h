// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <ComputeGraph/Graph.h>
#include <limits>

namespace Maho::Compute
{
// One externally clocked chain. Only the owner confirms a successful step.
// Hold snapshots for display by value. The application owns the version namespace.
template<class T>
class TTimeline final
{
public:
    // Copy this into a delayed completion. The weak generation survives a move
    // of the timeline but never retains a world. A retry receives a new serial.
    class FTicket final
    {
        friend class TTimeline;
        std::weak_ptr<const Detail::FState> Owner;
        std::uint64_t Attempt{};
    public:
        [[nodiscard]] bool operator==(const FTicket& Other) const noexcept
        {
            return Attempt == Other.Attempt && !Owner.owner_before(Other.Owner)
                && !Other.Owner.owner_before(Owner);
        }
    };

    bool Reset(TSample<T> Initial)
    {
        if (!Initial.Value) return false;
        Instance.Reset(Initial.Step);
        Cancel();
        Serial = 0;
        Published = std::move(Initial);
        return true;
    }

    [[nodiscard]] const TSample<T>& Current() const noexcept { return Published; }
    [[nodiscard]] bool Pending() const noexcept { return Candidate.has_value(); }

    [[nodiscard]] FRun Begin(const FGraph& Plan, TResourceRef<T> Previous, FLimits Limits = {})
    {
        FRun Run(Plan,Instance,Limits);
        Run.RequireConfirmation();
        if (Pending() || !Published.Value)
        {
            Run.RejectTime();
            return Run;
        }
        if (Run.BindSample(Previous,Published,{Published.Step,0}))
            Run.AdvanceFrom(Published.Step);
        return Run;
    }

    // Step-only confirmation is for a synchronous, ordered clock.
    [[nodiscard]] bool Stage(FRun&& Run, TResourceRef<T> Output, FRevision NextVersion)
    {
        return StageImpl(std::move(Run), Output, NextVersion, nullptr);
    }

    [[nodiscard]] bool Stage(FRun&& Run, TResourceRef<T> Output, FRevision NextVersion, FTicket& Ticket)
    {
        return StageImpl(std::move(Run), Output, NextVersion, &Ticket);
    }

    [[nodiscard]] bool Confirm(std::uint64_t Completed)
    {
        if (!Candidate) return Published.Value && Completed == Published.Step;
        return !Active.Attempt && Finish(Completed);
    }

    [[nodiscard]] bool Confirm(const FTicket& Ticket, std::uint64_t Completed)
    {
        return Candidate && Ticket.Attempt && Ticket == Active && Finish(Completed);
    }

    [[nodiscard]] bool Cancel(const FTicket& Ticket) noexcept
    {
        if (!Candidate || !Ticket.Attempt || Ticket != Active) return false;
        Cancel();
        return true;
    }

    // Unconditional cancellation is reserved for the owner (reset, teardown).
    void Cancel() noexcept
    {
        Candidate.reset();
        Active = {};
        Next = {};
    }

private:
    bool StageImpl(FRun&& Run, TResourceRef<T> Output, FRevision NextVersion, FTicket* Ticket)
    {
        if (Pending() || !Published.Value || NextVersion == Published.Version ||
            (Ticket && Serial == std::numeric_limits<std::uint64_t>::max()) ||
            !Run.IsEvolutionFor(Instance,Output,Published.Value.get(),Published.Version)) return false;
        auto Value = Run.Get<T>(Output);
        if (!Value) return false;
        Next = {std::move(Value),NextVersion,Published.Step+1};
        Candidate.emplace(std::move(Run));
        if (Ticket)
        {
            Active.Owner = Instance.State;
            Active.Attempt = ++Serial;
            *Ticket = Active;
        }
        return true;
    }

    bool Finish(std::uint64_t Completed)
    {
        if (Completed != Next.Step || !Candidate->Publish(true)) return false;
        Published = std::move(Next);
        Candidate.reset();
        Active = {};
        return true;
    }

    FTicket Active;
    std::uint64_t Serial{};
    FInstance Instance;
    TSample<T> Published, Next;
    std::optional<FRun> Candidate;
};
} // namespace Maho::Compute
