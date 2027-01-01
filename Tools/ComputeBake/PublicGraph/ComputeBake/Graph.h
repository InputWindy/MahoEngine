// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <ComputeBake/Data.h>
#include <ComputeGraph/Graph.h>

namespace Maho::ComputeBake
{
// The domain owns the persistent identity. An in-memory graph serial is never
// substituted for that identity. Decode must independently validate the payload.
template<class T>
struct TOutputCodec
{
    std::string_view TypeTag;
    std::size_t MaxBytes{};
    std::function<Compute::TSample<T>(std::span<const std::byte>)> Decode;
    std::function<bool(const Compute::TSample<T>&, std::vector<std::byte>&)> Encode;
};

template<class T>
struct TOutputDemand
{
    Compute::TResourceRef<T> Port;
    Compute::FRevision ContentVersion{};
    std::uint64_t Step{};
    Compute::FViewKey View{};
    Compute::FLimits Limits{};
};

// Synchronous host evaluation on a cache miss. The producer binds immutable
// facts to an isolated run. Never advance a gameplay instance while cooking.
template<class T,class TBind>
[[nodiscard]] bool CookOutput(const Compute::FGraph& Graph, const TOutputDemand<T>& Wanted,
                               const TOutputCodec<T>& Codec, TBind&& Bind,
                               std::string_view Name, const std::filesystem::path& Root,
                               const std::filesystem::path& Cache, FDataProduct& Out, std::string& Error)
{
    if (!Graph.Supports(Wanted.Port,Compute::EDeadline::Host) || !Codec.Decode || !Codec.Encode)
    {
        Error = "Invalid output, device-only dependency or missing codec";
        return false;
    }
    FDataCodec Data;
    Data.TypeTag = Codec.TypeTag;
    Data.MaxBytes = Codec.MaxBytes;
    Data.Accept = [&](std::span<const std::byte> Bytes)
    {
        const auto Read = Codec.Decode(Bytes);
        return Read.Value && Read.Version == Wanted.ContentVersion && Read.Step == Wanted.Step;
    };
    Data.Encode = [&](std::vector<std::byte>& Bytes,std::string& Reason)
    {
        Compute::FInstance World;
        Compute::FRun Run(Graph,World,Wanted.Limits);
        if (!Bind(Run) || !Run.Request({Wanted.Port,Wanted.View,Compute::FSampleTime{Wanted.Step,0},
                                      Compute::EDeadline::Host}) || !Run.Prepare())
        {
            Reason = Run.Error().empty() ? "Could not bind graph inputs" : Run.Error();
            return false;
        }
        // Also refuse unrelated recording roots submitted from a binder.
        for (const auto& Item : Run.Plan())
            if (Item.Policy == Compute::EPolicy::Transient)
            {
                Reason = "An offline host evaluation cannot record device operations";
                return false;
            }
        if (!Run.Execute() || Run.ActualStep(Wanted.Port,Wanted.View) != Wanted.Step || !Run.Commit())
        {
            Reason = Run.Error().empty() ? "No confirmed output at requested step" : Run.Error();
            return false;
        }
        const auto Value = Run.Get<T>(Wanted.Port,Wanted.View);
        return Value && Codec.Encode({Value,Wanted.ContentVersion,Wanted.Step},Bytes);
    };
    return CookData(Data,Name,Root,Cache,Out,Error);
}
} // namespace Maho::ComputeBake
