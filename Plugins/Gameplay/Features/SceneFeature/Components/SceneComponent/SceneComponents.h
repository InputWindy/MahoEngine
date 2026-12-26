// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <ECS/Entity.h>
#include <Math/SpaceTraits.h>
#include <ECS/EntityGuid.h>
#include <SceneComponent/WorldOrigin.h>

#include <cstdint>
#include <type_traits>

namespace Maho
{

/// @brief Optional 2D / 2.5D rendering sort policy component.
struct FRenderSortComponent
{
    std::int32_t SortingLayer = 0;
    std::int32_t OrderInLayer = 0;
};

/// @brief Stable 128-bit persistent identity component.
struct FEntityGuidComponent
{
    FEntityGuid Guid{};
};

/// @brief Scene graph parent-child topology link.
struct FHierarchyComponent
{
    FEntity       Parent = KInvalidEntity;
    std::uint32_t Depth  = 0; ///< 0 = root; maintained by `TSceneFeature::SetParent`
};

/// @brief Dimensional local transform component template.
template <ESpaceDimType Dim>
struct TLocalTransformComponent
{
    typename TSpaceTraits<Dim>::FTransform Value{};
};

/// @brief Dimensional world transform component template (D1 absolute + D2 relative f32).
template <ESpaceDimType Dim>
struct TWorldTransformComponent
{
    typename TSpaceTraits<Dim>::FTransform Absolute{};
    typename TSpaceTraits<Dim>::FRelPos    RelativePosition{};
};

using FLocalTransform2DComponent   = TLocalTransformComponent<ESpaceDimType::Space2D>;
using FWorldTransform2DComponent   = TWorldTransformComponent<ESpaceDimType::Space2D>;
using FLocalTransform2_5DComponent = TLocalTransformComponent<ESpaceDimType::Space2_5D>;
using FWorldTransform2_5DComponent = TWorldTransformComponent<ESpaceDimType::Space2_5D>;
using FLocalTransform3DComponent   = TLocalTransformComponent<ESpaceDimType::Space3D>;
using FWorldTransform3DComponent   = TWorldTransformComponent<ESpaceDimType::Space3D>;

/// @brief Local bounding half-extents + computed D2 relative world AABB (mechanism-neutral:
///        SpatialAccel, Physics, and Render Extraction consume this component without coupling Scene).
struct FSceneBoundsComponent
{
    FVec3  LocalHalfExtents{ 0.5f, 0.5f, 0.5f };
    FAabb3 RelativeWorldAabb{};
};

static_assert(std::is_trivially_copyable_v<FRenderSortComponent>
        && std::is_trivially_copyable_v<FEntityGuidComponent>
        && std::is_trivially_copyable_v<FHierarchyComponent>
        && std::is_trivially_copyable_v<FLocalTransform2DComponent>
        && std::is_trivially_copyable_v<FWorldTransform2DComponent>
        && std::is_trivially_copyable_v<FLocalTransform2_5DComponent>
        && std::is_trivially_copyable_v<FWorldTransform2_5DComponent>
        && std::is_trivially_copyable_v<FLocalTransform3DComponent>
        && std::is_trivially_copyable_v<FWorldTransform3DComponent>
        && std::is_trivially_copyable_v<FSceneBoundsComponent>,
    "All Scene ECS components must stay trivially copyable PODs");

} // namespace Maho
