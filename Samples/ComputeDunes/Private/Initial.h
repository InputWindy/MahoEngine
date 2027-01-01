// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <ComputeDunes/Dunes.h>
#include <Asset/IAsset.h>
#include <ComputeGraph/Graph.h>
#include <string_view>

namespace Maho::ComputeDunes
{
// Only the initial field belongs in this asset. Dynamic forcing, particles,
// views and the identity of the process are deliberately excluded.
inline constexpr std::string_view TypeTag = "ComputeDunes.Initial";
inline constexpr std::size_t InitialBytes = 48u + Side * Side * 8u + 8u;
using FInitial = Compute::TSample<FField>;
[[nodiscard]] Compute::FRevision Identify(FRecipe Recipe);
[[nodiscard]] bool Encode(FRecipe Recipe, const FInitial& Sample, std::vector<std::byte>& Out);
[[nodiscard]] FInitial Decode(FRecipe Recipe, std::span<const std::byte> Bytes);
[[nodiscard]] FInitial Decode(FRecipe Recipe, FAssetGuid Guid, const IAssetObject& Object);
}
