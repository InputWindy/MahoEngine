// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <RenderScene/RenderProxyTypes.h>
#include <RenderScene/RenderIntent.h>

#include <type_traits>

namespace Maho
{
struct FRenderSortComponent
{
    std::int32_t SortingLayer = 0;
    std::int32_t OrderInLayer = 0;
};

namespace Gameplay
{
// A single entity may carry one of each kind. A zero mask withdraws just that
// proxy. Transform, bounds and partition membership come from the world.
template <typename T>
struct TRenderComponent
{
    T Proxy{};
    std::uint32_t VisibilityMask = ~0u;
    FRenderIntent Intent{};
};

// Only a logical key enters ECS. The world owns the sparse values. Keys are
// scoped to one entity, mesh kind and mesh. Copy overrides explicitly when
// cloning an entity. A newly constructed component starts with asset defaults.
class FMeshOverrideKey
{
    friend class FMeshMaterialBindings;
    std::uint64_t Value = 0;
};

template <>
struct TRenderComponent<FStaticMeshProxy>
{
    FAssetGuid Mesh{};
    FMeshOverrideKey MaterialKey{};
    FRenderLod Lod{};
    std::uint32_t VisibilityMask = ~0u;
    FRenderIntent Intent{};
};

template <>
struct TRenderComponent<FSkeletalMeshProxy>
{
    FAssetGuid Mesh{};
    FAssetGuid Pose{};
    std::uint64_t PoseRevision = 0;
    FMeshOverrideKey MaterialKey{};
    FRenderLod Lod{};
    std::uint32_t VisibilityMask = ~0u;
    FRenderIntent Intent{};
    // Opt in per mesh with the skinned asset's SkeletonGuid. Leave Pose and
    // PoseRevision empty in this mode. No animation component means bind pose.
    FAssetGuid AnimationSkeleton{};
};

template <>
struct TRenderComponent<FInstancedStaticMeshProxy>
{
    FAssetGuid Mesh{};
    FMeshInstanceRange Instances{};
    FMeshOverrideKey MaterialKey{};
    FRenderLod Lod{};
    std::uint32_t VisibilityMask = ~0u;
    FRenderIntent Intent{};
};

template <>
struct TRenderComponent<FFoliageProxy> : TRenderComponent<FInstancedStaticMeshProxy> {};

template <>
struct TRenderComponent<FDynamicMeshProxy>
{
    FAssetGuid Mesh{};
    std::uint64_t GeometryRevision = 0;
    FMeshOverrideKey MaterialKey{};
    FRenderLod Lod{};
    std::uint32_t VisibilityMask = ~0u;
    FRenderIntent Intent{};
};

template <>
struct TRenderComponent<FSplineMeshProxy>
{
    FAssetGuid Mesh{};
    FSplineMeshSegment Segment{};
    FMeshOverrideKey MaterialKey{};
    FRenderLod Lod{};
    std::uint32_t VisibilityMask = ~0u;
    FRenderIntent Intent{};
};

template <>
struct TRenderComponent<FHLODProxy>
{
    FAssetGuid Mesh{};
    FMeshOverrideKey MaterialKey{};
    std::uint64_t Cluster = 0;
    std::uint32_t Layer = 0;
    FRenderLod Lod{};
    std::uint32_t VisibilityMask = ~0u;
    FRenderIntent Intent{};
};

using FSpriteComponent = TRenderComponent<FSpriteProxy>;
using FBillboardComponent = TRenderComponent<FBillboardProxy>;
using FStaticMeshComponent = TRenderComponent<FStaticMeshProxy>;
using FSkeletalMeshComponent = TRenderComponent<FSkeletalMeshProxy>;
using FLightComponent = TRenderComponent<FLightProxy>;
using FCameraComponent = TRenderComponent<FCameraProxy>;
using FDecalComponent = TRenderComponent<FDecalProxy>;
using FLandscapeComponent = TRenderComponent<FLandscapeProxy>;
using FInstancedStaticMeshComponent = TRenderComponent<FInstancedStaticMeshProxy>;
using FFoliageComponent = TRenderComponent<FFoliageProxy>;
using FHLODComponent = TRenderComponent<FHLODProxy>;
using FDynamicMeshComponent = TRenderComponent<FDynamicMeshProxy>;
using FSplineMeshComponent = TRenderComponent<FSplineMeshProxy>;

static_assert(std::is_trivially_copyable_v<FRenderSortComponent>
    && std::is_trivially_copyable_v<FSpriteComponent>
    && std::is_trivially_copyable_v<FStaticMeshComponent>
    && std::is_trivially_copyable_v<FSkeletalMeshComponent>
    && std::is_trivially_copyable_v<FLightComponent>
    && std::is_trivially_copyable_v<FCameraComponent>
    && std::is_trivially_copyable_v<FDecalComponent>
    && std::is_trivially_copyable_v<FLandscapeComponent>
    && std::is_trivially_copyable_v<FInstancedStaticMeshComponent>
    && std::is_trivially_copyable_v<FFoliageComponent>
    && std::is_trivially_copyable_v<FDynamicMeshComponent>
    && std::is_trivially_copyable_v<FSplineMeshComponent>
    && std::is_trivially_copyable_v<FHLODComponent>);
} // namespace Gameplay
} // namespace Maho
