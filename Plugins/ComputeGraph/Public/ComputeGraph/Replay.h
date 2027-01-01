// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <ComputeGraph/Timeline.h>

namespace Maho::Compute
{
// A finite, isolated CPU replay. Previous and Next must be the state input
// and evolution output of one graph. Bind supplies immutable external facts
// for this tick. Identify reads the executed inputs, including the version of
// Previous, and produces a persistent content identity for the new state.
// A successful prefix is private until the entire requested interval succeeds.
template<class T, class TBind, class TIdentify>
[[nodiscard]] bool ReplayTo(const FGraph& Graph, TResourceRef<T> Previous, TResourceRef<T> Next,
                            const TSample<T>& Initial, std::uint64_t Target, std::uint64_t MaxSteps,
                            TBind&& Bind, TIdentify&& Identify, TSample<T>& Out, std::string& Error,
                            FLimits PerStep = {})
{
    Error.clear();
    if (!Initial.Value || !Initial.Version || Target < Initial.Step || Target - Initial.Step > MaxSteps
        || !Graph.Evolves(Previous, Next))
    {
        Error = "Invalid replay state, host ports or step budget";
        return false;
    }
    TTimeline<T> Chain;
    if (!Chain.Reset(Initial)) { Error = "Invalid initial sample"; return false; }
    while (Chain.Current().Step < Target)
    {
        const auto Step = Chain.Current().Step + 1;
        auto Run = Chain.Begin(Graph, Previous, PerStep);
        if (!Bind(Run, Step) || !Run.Request({Next, 0, FSampleTime{Step, 0}, EDeadline::Host})
            || !Run.PrepareHost() || !Run.Execute())
        {
            Error = "Replay step " + std::to_string(Step) + ": " +
                (Run.Error().empty() ? "input or execution failed" : Run.Error());
            return false;
        }
        const FRevision Version = Identify(std::as_const(Run));
        if (!Version || !Chain.Stage(std::move(Run), Next, Version) || !Chain.Confirm(Step))
        {
            Error = "Unverified state transition at step " + std::to_string(Step);
            return false;
        }
    }
    Out = Chain.Current();
    return true;
}
}
