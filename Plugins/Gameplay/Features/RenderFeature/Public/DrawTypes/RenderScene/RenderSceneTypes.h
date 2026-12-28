// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <RenderScene/RenderProxyTypes.h>
#include <RenderScene/RenderIntent.h>

#include <cstddef>
#include <memory>
#include <variant>
#include <vector>

namespace Maho::Gameplay
{
enum class ERenderProxyKind : std::uint8_t
{
    Sprite, StaticMesh, SkeletalMesh, Light, Camera, Decal, Landscape, Foliage, HLOD,
    InstancedStaticMesh, DynamicMesh, SplineMesh
};

using FRenderProxyPayload = std::variant<FSpriteProxy, FStaticMeshProxy, FSkeletalMeshProxy,
    FLightProxy, FCameraProxy, FDecalProxy, FLandscapeProxy, FFoliageProxy, FHLODProxy,
    FInstancedStaticMeshProxy, FDynamicMeshProxy, FSplineMeshProxy>;

// Scene-local logical identity. Object includes the generation when produced by ECS.
// Neither the iteration order nor a dense array offset is a persistent identifier.
struct FRenderProxyKey
{
    std::uint64_t Object = 0;
    ERenderProxyKind Kind = ERenderProxyKind::Sprite;
    bool operator==(const FRenderProxyKey&) const noexcept = default;
};

struct FRenderProxy
{
    std::uint64_t Object = 0;
    FVec3 RelativePosition{};
    FQuat Rotation = FQuat::Identity();
    FVec3 Scale{1, 1, 1};
    FAabb3 RelativeWorldAabb{FVec3{}, FVec3{}};
    std::int32_t SortingLayer = 0;
    std::int32_t OrderInLayer = 0;
    std::uint32_t VisibilityMask = ~0u;
    FRenderIntent Intent{};
    FRenderProxyPayload Payload{};

    [[nodiscard]] FRenderProxyKey Key() const noexcept
    {
        return {Object, static_cast<ERenderProxyKind>(Payload.index())};
    }
    bool operator==(const FRenderProxy&) const noexcept = default;
};

struct FRenderProxyPage
{
    static constexpr std::size_t Capacity = 128;
    std::vector<FRenderProxy> Proxies;
};

// All pages except the last are full. Immutable after publication, including pages
// shared with older revisions. Keep a snapshot for as long as any reader needs it.
struct FRenderScenePacket
{
    ESpaceDimType Dimension = ESpaceDimType::Space3D;
    FVec3d Origin{};
    std::uint64_t Revision = 0;
    std::vector<std::shared_ptr<const FRenderProxyPage>> Pages;

    [[nodiscard]] std::size_t Size() const noexcept
    {
        return Pages.empty() ? 0 : (Pages.size() - 1) * FRenderProxyPage::Capacity + Pages.back()->Proxies.size();
    }

    // Requires Index < Size().
    [[nodiscard]] const FRenderProxy& operator[](std::size_t Index) const noexcept
    {
        return Pages[Index / FRenderProxyPage::Capacity]->Proxies[Index % FRenderProxyPage::Capacity];
    }
};

using FRenderSceneSnapshot = std::shared_ptr<const FRenderScenePacket>;
} // namespace Maho::Gameplay
