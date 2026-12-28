// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <Math/SpaceTraits.h>
#include <RenderScene/MeshMaterials.h>
#include <RenderScene/RenderIntent.h>

#include <cmath>
#include <cstdint>
#include <span>

namespace Maho::Gameplay
{
// Component and snapshot store only this range. The producer freezes the
// matching stream alongside the scene. A changed stream needs a new revision.
struct FMeshInstanceRange
{
    FAssetGuid Stream{};
    std::uint32_t First = 0;
    std::uint32_t Count = 0;
    std::uint64_t Revision = 0;

    [[nodiscard]] bool IsValid() const noexcept
    {
        return Stream.IsValid() && Count && Count - 1 <= UINT32_MAX - First;
    }
    bool operator==(const FMeshInstanceRange&) const noexcept = default;
};

// Scoped to a proxy and logical stream. The producer keeps Index stable
// across compaction, sorting and stream revisions. Reuse needs a fresh
// generation (retire the slot before it wraps). {} is explicitly anonymous:
// consumers may not infer continuity from a row or a matching transform.
struct FMeshInstanceId
{
    std::uint32_t Index = 0;
    std::uint32_t Generation = 0;

    [[nodiscard]] constexpr bool IsKnown() const noexcept { return Generation != 0; }
    bool operator==(const FMeshInstanceId&) const noexcept = default;
};

// An optional CPU representation for both ISM and foliage. Transforms are
// relative to the batch. Empty overrides inherit the entire batch binding.
struct FMeshInstance
{
    FTransform3D LocalTransform{};
    FMeshMaterialOverrides OverrideMaterials{};
    FRenderIntentOverrides Intent{};
    std::uint32_t VisibilityMask = ~0u; // Intersect with the proxy layers.
    FMeshInstanceId Identity{};

    [[nodiscard]] bool IsValid() const noexcept
    {
        return (Identity.IsKnown() || !Identity.Index) && Intent.IsValid()
            && LocalTransform.Position.IsFinite() && LocalTransform.Scale.IsFinite()
            && LocalTransform.Rotation.IsFinite()
            && std::abs(LocalTransform.Rotation.LengthSq() - 1.0f) <= 0.001f;
    }
};

// Synchronous borrowed view of a complete stream. Neither the view nor
// pointers returned by Find belong in a proxy or an asynchronous capture.
struct FMeshInstanceStreamView
{
    FAssetGuid Stream{};
    std::uint64_t Revision = 0;
    std::span<const FMeshInstance> Items{};

    [[nodiscard]] const FMeshInstance* Find(const FMeshInstanceRange& Range,
                                            std::uint32_t LocalIndex) const noexcept
    {
        if (!Range.IsValid() || Stream != Range.Stream || Revision != Range.Revision
            || LocalIndex >= Range.Count || Range.First > Items.size()
            || Range.Count > Items.size() - Range.First) { return nullptr; }
        return &Items[Range.First + LocalIndex];
    }
};
} // namespace Maho::Gameplay
