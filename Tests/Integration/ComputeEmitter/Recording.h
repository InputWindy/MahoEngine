// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include "Example.h"
#include <Asset/AssetFormat.h>
#include <ComputeGraph/Replay.h>

namespace Example
{
using namespace Maho;
inline constexpr std::string_view TypeTag="ComputeEmitter.Recording";
inline constexpr std::uint32_t MaxSteps=64;
inline constexpr std::size_t MaxBytes=40+4+20*MaxSteps+8;
using FSample=Compute::TSample<FState>;
using FBytes=std::vector<std::byte>;

// Only external records are durable. Restart tickets, local particle IDs and
// delayed contacts are regenerated from the same initial state and rules.
inline FBytes Header()
{
    FBytes Bytes;
    FAssetBinaryWriter W(Bytes);
    W.WriteU32(0x54494D45); // EMIT
    W.WriteU32(1); // wire schema
    W.WriteU32(1); // integration, spawn and feedback revision
    W.WriteU32(60); // ticks per second
    W.WriteU32(Schedule.Lifetime);
    W.WriteU32(Schedule.MaxPerStep);
    W.WriteU32(Schedule.MaxBirths);
    W.WriteU32(Schedule.Capacity);
    W.WriteU32(Rate.Births);
    W.WriteU32(Rate.Steps);
    return Bytes;
}

inline void Write(FAssetBinaryWriter& W,const FDrive& D)
{
    W.WriteU64(D.Step);
    W.WriteU32(D.Wind);
    W.WriteU32(D.JetOn);
    W.WriteU32(D.Drops);
}

inline Compute::FRevision Extend(Compute::FRevision Previous,const FDrive& D)
{
    if (!Previous || !D.Step || D.Step>MaxSteps || D.Wind>4 || D.JetOn>1 ||
        D.Drops>Schedule.MaxBirths) return 0;
    FBytes Bytes;
    FAssetBinaryWriter W(Bytes);
    W.WriteU64(Previous);
    Write(W,D);
    return ComputeAssetHash64(Bytes.data(),Bytes.size());
}

inline Compute::FRevision Identify(std::span<const FDrive> Inputs)
{
    if (Inputs.size()>MaxSteps) return 0;
    const auto Bytes=Header();
    auto Version=ComputeAssetHash64(Bytes.data(),Bytes.size());
    std::uint64_t Step=0;
    for (const auto& D:Inputs)
    {
        if (D.Step!=++Step) return 0;
        Version=Extend(Version,D);
    }
    return Version;
}

inline bool Encode(std::span<const FDrive> Inputs,const FSample& Sample,FBytes& Out)
{
    if (!Sample.Value || !Sample.Version || Sample.Step!=Inputs.size() || Sample.Version!=Identify(Inputs))
        return false;
    FState Checkpoint;
    if (!ReplaySteps(FState{},Inputs,MaxSteps,Advance,Checkpoint) || Checkpoint!=*Sample.Value) return false;
    auto Bytes=Header();
    FAssetBinaryWriter W(Bytes);
    W.WriteU32(static_cast<std::uint32_t>(Inputs.size()));
    for (const auto& D:Inputs) Write(W,D);
    W.WriteU64(ComputeAssetHash64(Bytes.data(),Bytes.size()));
    Out=std::move(Bytes);
    return true;
}

inline FSample Decode(std::span<const std::byte> Bytes)
{
    const auto Prefix=Header();
    if (Bytes.size()>MaxBytes || Bytes.size()<Prefix.size()+12 ||
        !std::ranges::equal(Prefix,Bytes.first(Prefix.size()))) return {};
    FAssetBinaryReader Footer(Bytes.last(8));
    std::uint64_t Checksum{};
    if (!Footer.ReadU64(Checksum) || Checksum!=ComputeAssetHash64(Bytes.data(),Bytes.size()-8)) return {};
    FAssetBinaryReader R(Bytes.subspan(Prefix.size(),Bytes.size()-Prefix.size()-8));
    std::uint32_t N{};
    if (!R.ReadU32(N) || !N || N>MaxSteps || R.Remaining()!=N*20) return {};
    std::vector<FDrive> Records(N);
    for (auto& D:Records)
        if (!R.ReadU64(D.Step) || !R.ReadU32(D.Wind) || !R.ReadU32(D.JetOn) || !R.ReadU32(D.Drops))
            return {};
    const auto Version=Identify(Records);
    auto State=std::make_shared<FState>();
    if (!Version || !ReplaySteps(FState{},std::span<const FDrive>(Records),MaxSteps,Advance,*State)) return {};
    return {std::move(State),Version,N};
}

struct FModel
{
    Compute::FGraph Plan;
    Compute::TResourceRef<FState> Previous=Plan.Input<FState>("Emitter.Previous");
    Compute::TResourceRef<FDrive> Drive=Plan.Input<FDrive>("Emitter.Drive");
    Compute::TResourceRef<FState> Output=Plan.Add<FState>("Emitter.Step",{Previous,Drive},[](Compute::FContext& C)
    {
        const auto& Prior=C.Read<FState>(0);
        const auto& Input=C.Read<FDrive>(1);
        FState Result;
        return Advance(Prior,Prior.Ticket(Input.Step),Input,Result) && C.Write(std::move(Result));
    },1,Compute::EPolicy::Evolution);

    FModel()
    {
        std::string Error;
        Check(Plan.Compile(Error,{false}),"emitter graph compilation");
    }

    bool Bind(Compute::FRun& Run,FDrive Input) const
    {
        return Run.BindSample<FDrive>(Drive,{std::make_shared<const FDrive>(Input),Extend(1,Input),Input.Step},
                                      {Input.Step,0});
    }

    // Derive the version from the actual executed input and prior published
    // revision. An output serial of this run is never a persistent version.
    Compute::FRevision Produced(const Compute::FRun& Run) const
    {
        const auto Stamp=Run.Explain(Previous);
        const auto Input=Run.Get<FDrive>(Drive);
        if (!Stamp || Stamp->Reason!=Compute::EDecision::Bound || !Input ||
            !Input->Step || Run.ActualStep(Previous)!=Input->Step-1) return 0;
        return Extend(Stamp->OutputRevision,*Input);
    }
};
} // namespace Example
