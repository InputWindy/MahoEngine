// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <Asset/IAsset.h>
#include <ComputeGraph/Types.h>
#include <ComputeSparks/Sparks.h>

namespace Maho::ComputeSparks
{
inline constexpr std::string_view SnapshotType = "ComputeSparks.WorldRows";
inline constexpr std::size_t SnapshotLimit = 64 + MaxRows * (16 + 40);
using FRowSample = Compute::TSample<FDataSet>;
enum class EDemand { Sample, ContinueSimulation };

// Only active (step, sequence) pairs are needed to reconstruct row IDs.
// No event payload, random state or camera is stored in the snapshot.
struct FSnapshotKey
{
    std::uint64_t Step{}, Version{};
    std::uint32_t Capacity{}, Rays{};
    std::vector<std::pair<std::uint64_t, std::uint64_t>> Bursts;
    bool operator==(const FSnapshotKey&) const = default;
};

[[nodiscard]] FSnapshotKey Identify(const FRecipe& Recipe, const FWindow& Window);
[[nodiscard]] bool Encode(const FSnapshotKey& Key, const FRowSample& Completed, std::vector<std::byte>& Bytes);
[[nodiscard]] bool Decode(std::span<const std::byte> Bytes, const FSnapshotKey& Key, EDemand Demand, FRowSample& Out);
[[nodiscard]] bool Decode(const IAssetObject& Asset, FAssetGuid Guid, const FSnapshotKey& Key,
                          EDemand Demand, FRowSample& Out);
}
