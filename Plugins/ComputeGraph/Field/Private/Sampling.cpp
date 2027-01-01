// Copyright (c) 2026 Maho Engine contributors.
#include <ComputeField/HeightBinding.h>

#include <utility>

namespace Maho::ComputeField
{
namespace
{
struct FPlan
{
    Compute::FGraph Graph;
    Compute::FPort Input, Start, State, Height;
    std::string Error;

    FPlan()
    {
        Input = Graph.Input<FQuery>("Water.InitialAndHistory");
        Start = Graph.Input<FField>("Water.Start");
        State = Graph.Add<FField>("Water.Evolve", {Input, Start}, [](Compute::FContext& C)
        {
            const auto& Q = C.Read<FQuery>(0);
            const auto& Initial = C.Read<FField>(1);
            if (Initial.Step == Q.TargetStep) return C.Write(Initial);
            FField Value;
            if (!Advance(Initial, Q.Impulses, Value)) return false;
            while (Value.Step < Q.TargetStep)
            {
                FField Next;
                if (!Advance(Value, Q.Impulses, Next)) return false;
                Value = std::move(Next);
            }
            return C.Write(std::move(Value));
        }, SolverRevision);
        Height = Graph.Add<FHeight>("Water.Sample", {Input, State}, [](Compute::FContext& C)
        {
            const auto& A = C.Read<FField>(1);
            if (A.Step != C.Read<FQuery>(0).TargetStep) return false;
            FHeight Value{{A.Width, A.Height, A.Step, C.InputRevision(0)}, {}};
            Value.Samples.reserve(A.Cells.size());
            for (const auto& Cell : A.Cells) Value.Samples.push_back(Cell.Height);
            return C.Write(std::move(Value));
        }, SolverRevision);
        if (!Graph.Compile(Error) && Error.empty()) Error = "Cannot compile water graph";
    }
};

bool Evaluate(const std::shared_ptr<const FQuery>& Query, const FSnapshot& Cached,
              const FCheckpoint* From, bool NeedState, const FCheckpointKey* Capture,
              std::uint64_t View, FSampleResult& Out, std::string& Error)
{
    Error.clear();
    const auto Key = Query && !Capture ? Identify(*Query) : FHeightKey{};
    const auto Version = Capture ? Capture->Digest : Key.Digest;
    if (!Query || !Version) { Error = "Invalid water inputs"; return false; }
    if (From && !Matches(*From, IdentifyCheckpoint(*Query, From->Key.Step)))
    {
        Error = "Invalid water checkpoint or mismatched simulation prefix";
        return false;
    }
    const auto Start = From ? From->State : std::shared_ptr<const FField>(Query, &Query->Initial);
    const auto Binding = !Capture && Cached && Cached->Key == Key ? HeightBinding(Cached) : Compute::TSample<FHeight>{};
    const bool Hit = bool(Binding.Value);
    const bool AtTarget = From && Start->Step == Query->TargetStep;
    static const FPlan Plan;
    if (!Plan.Error.empty()) { Error = Plan.Error; return false; }
    Compute::FInstance Instance;
    Compute::FRun Run(Plan.Graph, Instance);
    const Compute::FSampleTime Time{Query->TargetStep, 0};
    if (!Run.BindSample<FQuery>(Plan.Input, {Query,Version,Query->TargetStep},Time)
        || !Run.BindShared(Plan.Start, From ? From->Key.Digest : Version, Start)
        || (AtTarget && !Run.BindSample<FField>(
            Plan.State, {Start, From->Key.Digest, Start->Step}, {Query->TargetStep, 0}))
        || (Hit && !Run.BindSample(Plan.Height, Binding, {Key.Step, 0}))
        || (!Capture && !Run.Request({Plan.Height,View,Time,Compute::EDeadline::Host}))
        || (NeedState && !Run.Request({Plan.State,0,Time,Compute::EDeadline::Host}))
        || !Run.Execute())
    {
        Error = Run.Error();
        return false;
    }
    FSampleResult Next;
    if (!Capture) Next.Height = Run.Get<FHeight>(Plan.Height, View);
    if (NeedState) Next.State = Run.Get<FField>(Plan.State);
    Next.Executed = Run.Stats().Executed;
    if (!Hit || NeedState) Next.AdvancedSteps = Query->TargetStep - Start->Step;
    if ((!Capture && !Matches(Next.Height, Key))
        || (NeedState && (!Next.State || Next.State->Step != Query->TargetStep))
        || !Run.Commit())
    {
        Error = Run.Error().empty() ? "Water output was not completed" : Run.Error();
        return false;
    }
    Out = std::move(Next);
    return true;
}
}

bool Sample(std::shared_ptr<const FQuery> Query, const FSnapshot& Cached, bool NeedState,
            std::uint64_t View, FSampleResult& Out, std::string& Error)
{
    return Evaluate(Query, Cached, nullptr, NeedState, nullptr, View, Out, Error);
}

bool CaptureCheckpoint(std::shared_ptr<const FQuery> Query, FCheckpoint& Out,
                       std::size_t& Executed, std::string& Error)
{
    const auto Key = Query ? IdentifyCheckpoint(*Query, Query->TargetStep) : FCheckpointKey{};
    FSampleResult Result;
    if (!Evaluate(Query, {}, nullptr, true, &Key, 0, Result, Error)) return false;
    Out = {Key, std::move(Result.State)};
    Executed = Result.Executed;
    return true;
}

bool Resume(std::shared_ptr<const FQuery> Query, const FCheckpoint& From, std::uint64_t View,
            FSampleResult& Out, std::string& Error)
{
    return Evaluate(Query, {}, &From, true, nullptr, View, Out, Error);
}
}
