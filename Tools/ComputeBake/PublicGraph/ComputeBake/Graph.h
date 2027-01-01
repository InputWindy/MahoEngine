// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <ComputeBake/Data.h>
#include <ComputeGraph/Replay.h>

namespace Maho::ComputeBake
{
// Identify derives the identity from the actual live facts in the executed
// graph, never the requested key or a transient graph serial. Decode validates
// the domain payload independently, including format, inputs and time.
template<class T>
struct TOutputCodec
{
    std::string_view TypeTag;
    std::size_t MaxBytes{};
    std::function<Compute::TSample<T>(std::span<const std::byte>)> Decode;
    std::function<bool(const Compute::TSample<T>&, std::vector<std::byte>&)> Encode;
    std::function<Compute::FRevision(const Compute::FRun&)> Identify;
};

enum class EOutputTime { Exact, Timeless };

template<class T>
struct TOutputDemand
{
    Compute::TResourceRef<T> Port;
    Compute::FRevision ContentVersion{};
    std::uint64_t Step{};
    Compute::FViewKey View{};
    Compute::FLimits Limits{};
    // For a single evolution step, the driver binds its previous sample
    // and calls AdvanceFrom. For a finite interval use CookEvolution.
    std::optional<std::uint64_t> PreviousStep{};
    EOutputTime Time = EOutputTime::Exact;
};

namespace Detail
{
template<class T,class TProduce>
bool CookVerified(const Compute::FGraph& Graph, const TOutputDemand<T>& Wanted,
                  const TOutputCodec<T>& Codec, TProduce&& Produce,
                  std::string_view Name, const std::filesystem::path& Root,
                  const std::filesystem::path& Cache, FDataProduct& Out, std::string& Error)
{
    if (!Wanted.ContentVersion || !Graph.Supports(Wanted.Port,Compute::EDeadline::Host) ||
        !Codec.Decode || !Codec.Encode || !Codec.Identify)
    {
        Error = "Missing content identity, host output, codec or producer verification";
        return false;
    }
    FDataCodec Data;
    Data.TypeTag = Codec.TypeTag;
    Data.MaxBytes = Codec.MaxBytes;
    // Invalidate old, unverified source hits. The domain key must include the
    // effective view, sampling conditions, actual inputs and program revision.
    Data.ProducerRevision = Wanted.Time == EOutputTime::Exact ? 1u : 2u;
    const auto Matches = [&](const Compute::TSample<T>& Read)
    {
        return Read.Value && Read.Version == Wanted.ContentVersion && Read.Step == Wanted.Step;
    };
    Data.Accept = [&](std::span<const std::byte> Bytes) { return Matches(Codec.Decode(Bytes)); };
    Data.Encode = [&](std::vector<std::byte>& Bytes, std::string& Reason)
    {
        Compute::TSample<T> Actual;
        if (!Produce(Actual,Reason)) return false;
        if (!Matches(Actual))
        {
            Reason = "Computed output identity or time does not match the requested product";
            return false;
        }
        return Codec.Encode(Actual,Bytes);
    };
    return CookData(Data,Name,Root,Cache,Out,Error);
}
}

// The binder only supplies immutable inputs. A timeless output uses step
// zero on disk and must have no timed dependencies. Exact remains the default.
template<class T,class TBind>
[[nodiscard]] bool CookOutput(const Compute::FGraph& Graph, const TOutputDemand<T>& Wanted,
                               const TOutputCodec<T>& Codec, TBind&& Bind,
                               std::string_view Name, const std::filesystem::path& Root,
                               const std::filesystem::path& Cache, FDataProduct& Out, std::string& Error)
{
    using namespace Compute;
    const auto Desc = Graph.Describe(Wanted.Port);
    const bool Timeless = Wanted.Time == EOutputTime::Timeless;
    if (!Desc || (!Timeless && Wanted.Time != EOutputTime::Exact) ||
        (Timeless && (Wanted.Step || Wanted.PreviousStep)) ||
        ((Desc->Policy == EPolicy::Evolution) != Wanted.PreviousStep.has_value()) ||
        (Wanted.PreviousStep && (!Wanted.Step || *Wanted.PreviousStep != Wanted.Step-1)))
    {
        Error = "Invalid host output time or missing evolution origin";
        return false;
    }
    const auto Produce = [&](TSample<T>& Actual,std::string& Reason)
    {
        FInstance World;
        if (Wanted.PreviousStep) World.Reset(*Wanted.PreviousStep);
        FRun Run(Graph,World,Wanted.Limits);
        const auto Time = Timeless ? std::optional<FSampleTime>{} : FSampleTime{Wanted.Step,0};
        if (!Bind(Run) || !Run.Request({Wanted.Port,Wanted.View,Time,EDeadline::Host}) || !Run.PrepareHost())
        {
            Reason = Run.Error().empty() ? "Could not bind host graph inputs" : Run.Error();
            return false;
        }
        const auto Work = Run.Explain(Wanted.Port,Wanted.View);
        if (!Work || (Timeless && (Work->OldestStep || Work->NewestStep)))
        {
            Reason = "A time-dependent result cannot be published as timeless";
            return false;
        }
        if (!Run.Execute() || !Run.Commit())
        {
            Reason = Run.Error().empty() ? "Could not confirm host output" : Run.Error();
            return false;
        }
        Actual = {Run.Get<T>(Wanted.Port,Wanted.View),Codec.Identify(Run),
                  Run.ActualStep(Wanted.Port,Wanted.View).value_or(0)};
        return true;
    };
    return Detail::CookVerified(Graph,Wanted,Codec,Produce,Name,Root,Cache,Out,Error);
}

// Cook the same evolution port as the runtime, with no second integration
// loop. The domain validates its starting checkpoint (including its history)
// before calling, even for hot cache hits. Hot hits skip step binding entirely.
template<class T,class TBind>
[[nodiscard]] bool CookEvolution(const Compute::FGraph& Graph, const TOutputDemand<T>& Wanted,
                                  const TOutputCodec<T>& Codec, Compute::TResourceRef<T> Previous,
                                  const Compute::TSample<T>& Initial, std::uint64_t MaxSteps, TBind&& Bind,
                                  std::string_view Name, const std::filesystem::path& Root,
                                  const std::filesystem::path& Cache, FDataProduct& Out, std::string& Error)
{
    if (Wanted.Time != EOutputTime::Exact || Wanted.View || Wanted.PreviousStep || !Initial.Value ||
        !Initial.Version || Initial.Step > Wanted.Step || Wanted.Step-Initial.Step > MaxSteps ||
        (Initial.Step == Wanted.Step && Initial.Version != Wanted.ContentVersion) ||
        !Graph.Evolves(Previous,Wanted.Port))
    {
        Error = "Invalid host evolution request or step budget";
        return false;
    }
    const auto Produce = [&](Compute::TSample<T>& Actual,std::string& Reason)
    {
        return Compute::ReplayTo(Graph,Previous,Wanted.Port,Initial,Wanted.Step,MaxSteps,Bind,
                                 Codec.Identify,Actual,Reason,Wanted.Limits);
    };
    return Detail::CookVerified(Graph,Wanted,Codec,Produce,Name,Root,Cache,Out,Error);
}
}
