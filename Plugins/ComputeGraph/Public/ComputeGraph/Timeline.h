// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <ComputeGraph/Graph.h>

namespace Maho::Compute
{
// One externally clocked chain. Only the owner confirms a successful step.
// Hold snapshots for display by value. The application owns the version namespace.
template<class T>
class TTimeline final
{
public:
    bool Reset(TSample<T> Initial)
    {
        if (!Initial.Value) return false;
        Instance.Reset(Initial.Step);
        Cancel();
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

    [[nodiscard]] bool Stage(FRun&& Run, TResourceRef<T> Output, FRevision NextVersion)
    {
        if (Pending() || !Published.Value || NextVersion == Published.Version ||
            !Run.IsEvolutionFor(Instance,Output,Published.Value.get(),Published.Version)) return false;
        auto Value = Run.Get<T>(Output);
        if (!Value) return false;
        Next = {std::move(Value),NextVersion,Published.Step+1};
        Candidate.emplace(std::move(Run));
        return true;
    }

    [[nodiscard]] bool Confirm(std::uint64_t Completed)
    {
        if (!Candidate) return Published.Value && Completed == Published.Step;
        if (Completed != Next.Step || !Candidate->Publish(true)) return false;
        Published = std::move(Next);
        Candidate.reset();
        return true;
    }

    void Cancel() noexcept
    {
        Candidate.reset();
        Next = {};
    }

private:
    FInstance Instance;
    TSample<T> Published, Next;
    std::optional<FRun> Candidate;
};
} // namespace Maho::Compute
