// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <RenderScene/RenderProxyTypes.h>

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
};

using FSpriteComponent = TRenderComponent<FSpriteProxy>;
using FStaticMeshComponent = TRenderComponent<FStaticMeshProxy>;
using FSkeletalMeshComponent = TRenderComponent<FSkeletalMeshProxy>;
using FLightComponent = TRenderComponent<FLightProxy>;
using FCameraComponent = TRenderComponent<FCameraProxy>;
using FDecalComponent = TRenderComponent<FDecalProxy>;

static_assert(std::is_trivially_copyable_v<FRenderSortComponent>
    && std::is_trivially_copyable_v<FSpriteComponent>
    && std::is_trivially_copyable_v<FStaticMeshComponent>
    && std::is_trivially_copyable_v<FSkeletalMeshComponent>
    && std::is_trivially_copyable_v<FLightComponent>
    && std::is_trivially_copyable_v<FCameraComponent>
    && std::is_trivially_copyable_v<FDecalComponent>);
} // namespace Gameplay
} // namespace Maho
