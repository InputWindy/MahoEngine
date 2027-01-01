// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <ComputeField/Water.h>
#include <Asset/IAsset.h>

#include <memory>
#include <string>

namespace Maho::ComputeField
{
struct FQuery
{
    FField Initial;
    std::vector<FImpulse> Impulses;
    std::uint32_t TargetStep{};
};

// Persistent recipe identity. Zero Digest denotes an invalid request.
// Two accepted producers may differ within SampleTolerance.
struct FHeightKey
{
    std::uint32_t Width{}, Height{}, Step{};
    std::uint64_t Digest{};
    bool operator==(const FHeightKey&) const = default;
};

struct FHeight
{
    FHeightKey Key;
    std::vector<float> Samples;
};
using FSnapshot = std::shared_ptr<const FHeight>;
enum class EDemand { Sample, ContinueSimulation };

[[nodiscard]] FHeightKey Identify(const FQuery& Query);
[[nodiscard]] bool Matches(const FSnapshot& Snapshot, FHeightKey Key) noexcept;
// Runtime revision of this exact immutable output (recipe and binary32
// values). Zero on invalid data. Use for downstream result reuse.
[[nodiscard]] std::uint64_t SampleRevision(const FSnapshot& Snapshot) noexcept;
[[nodiscard]] bool Encode(const FSnapshot& Snapshot, FHeightKey Requested, std::vector<std::byte>& Out);
[[nodiscard]] bool Decode(std::span<const std::byte> Bytes, FHeightKey Requested, EDemand Demand, FSnapshot& Out);
[[nodiscard]] bool Decode(const IAssetObject& Asset, FAssetGuid Guid, FHeightKey Requested,
                          EDemand Demand, FSnapshot& Out);

// A lossless CPU restart point has a distinct wire format and identity.
// Initial.Step <= Step <= Query.TargetStep. Validate the complete log, then
// hash only events in (Initial.Step, Step] in input order, including repeats.
// Editing a later event does not invalidate the completed prefix.
struct FCheckpointKey
{
    std::uint32_t Width{}, Height{}, Step{};
    std::uint64_t Digest{};
    bool operator==(const FCheckpointKey&) const = default;
};

struct FCheckpoint
{
    FCheckpointKey Key;
    std::shared_ptr<const FField> State;
};

[[nodiscard]] FCheckpointKey IdentifyCheckpoint(const FQuery& Query, std::uint32_t Step);
[[nodiscard]] bool Matches(const FCheckpoint& Checkpoint, FCheckpointKey Key) noexcept;
[[nodiscard]] bool EncodeCheckpoint(const FCheckpoint& Checkpoint, FCheckpointKey Requested,
                                    std::vector<std::byte>& Out);
[[nodiscard]] bool DecodeCheckpoint(std::span<const std::byte> Bytes, FCheckpointKey Requested,
                                    FCheckpoint& Out);
[[nodiscard]] bool DecodeCheckpoint(const IAssetObject& Asset, FAssetGuid Guid,
                                    FCheckpointKey Requested, FCheckpoint& Out);

struct FSampleResult
{
    FSnapshot Height;
    std::shared_ptr<const FField> State;
    std::size_t Executed{};
    std::uint32_t AdvancedSteps{};
};

// Same graph for the tool and runtime. A compatible height cuts off only
// its own producer. A separate demand for velocity still advances the solver.
[[nodiscard]] bool Sample(std::shared_ptr<const FQuery> Query, const FSnapshot& Cached,
                          bool NeedState, std::uint64_t View, FSampleResult& Out, std::string& Error);

// Request only solver state at Query.TargetStep, without extracting heights.
[[nodiscard]] bool CaptureCheckpoint(std::shared_ptr<const FQuery> Query, FCheckpoint& Out,
                                     std::size_t& Executed, std::string& Error);

// Supply the ORIGINAL initial state and full log. Explicit recovery never
// falls back to an initial replay. Both outputs describe Query.TargetStep.
[[nodiscard]] bool Resume(std::shared_ptr<const FQuery> Query, const FCheckpoint& From,
                          std::uint64_t View, FSampleResult& Out, std::string& Error);
}
