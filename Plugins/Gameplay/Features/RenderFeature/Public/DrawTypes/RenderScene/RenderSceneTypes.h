// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <RenderScene/RenderProxyTypes.h>
#include <RenderScene/RenderIntent.h>

#include <cstddef>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <utility>
#include <variant>
#include <vector>

namespace Maho::Gameplay
{
enum class ERenderProxyKind : std::uint8_t
{
    Sprite, StaticMesh, SkeletalMesh, Light, Camera, Decal, Landscape, Foliage, HLOD,
    InstancedStaticMesh, DynamicMesh, SplineMesh, Billboard
};

using FRenderProxyPayload = std::variant<FSpriteProxy, FStaticMeshProxy, FSkeletalMeshProxy,
    FLightProxy, FCameraProxy, FDecalProxy, FLandscapeProxy, FFoliageProxy, FHLODProxy,
    FInstancedStaticMeshProxy, FDynamicMeshProxy, FSplineMeshProxy, FBillboardProxy>;

// Scene-local logical identity. Object includes the generation when produced by ECS.
// Neither the iteration order nor a dense array offset is a persistent identifier.
struct FRenderProxyKey
{
    std::uint64_t Object = 0;
    ERenderProxyKind Kind = ERenderProxyKind::Sprite;
    bool operator==(const FRenderProxyKey&) const noexcept = default;
};

// Complete transform replacement in a fixed instance layout. The enclosing
// publication identifies the new stream revision. These values never borrow
// the producer's live array. Omitted identities retain their previous values.
struct FMeshInstanceTransformChange
{
    FRenderProxyKey Proxy{};
    FMeshInstanceId Identity{};
    FTransform3D LocalTransform{};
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

// A single key can move and change in the same update. Indices refer to the
// final contents of the two immutable packets, never to an intermediate swap.
struct FRenderProxyChange
{
    static constexpr auto Missing = (std::numeric_limits<std::size_t>::max)();
    FRenderProxyKey Key{};
    std::size_t Before = Missing;
    std::size_t After = Missing;

    [[nodiscard]] constexpr bool IsAddition() const noexcept { return Before == Missing; }
    [[nodiscard]] constexpr bool IsRemoval() const noexcept { return After == Missing; }
};

struct FRenderScenePacket;
using FRenderSceneSnapshot = std::shared_ptr<const FRenderScenePacket>;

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

    // Borrowed from *this. One entry per added, removed, modified or relocated
    // key. Compare only the fields the consumer reads. Origin is packet-wide:
    // compare it separately even when the returned span is empty. No result
    // means the base cannot be matched, so inspect the full input instead.
    [[nodiscard]] std::optional<std::span<const FRenderProxyChange>>
    ChangesSince(const FRenderSceneSnapshot& Base) const noexcept
    {
        if (Base.get() == this) { return std::span<const FRenderProxyChange>{}; }
        if (!Base || Previous.lock() != Base || Publication.lock().get() != this) { return std::nullopt; }
        return std::span<const FRenderProxyChange>{Changes};
    }

    // Proxy keys are scene-local. Retain only the weak ownership identity of
    // the first publication, even if intermediate snapshots have gone away.
    // Copies and independently assembled packets start a new identity scope.
    [[nodiscard]] static bool SameScene(const FRenderSceneSnapshot& A, const FRenderSceneSnapshot& B) noexcept
    {
        if (!A || !B) { return false; }
        if (A == B) { return true; }
        const auto Left = Source(A);
        const auto Right = Source(B);
        return !Left.owner_before(Right) && !Right.owner_before(Left);
    }

    // Producer only, before publication. Weak endpoints prevent a chain of
    // retained snapshots and reject copies or unrelated scenes at the same
    // revision. Standalone packets without a predecessor need no change set.
    static void SetChanges(const FRenderSceneSnapshot& Base, const std::shared_ptr<FRenderScenePacket>& Next,
                           std::vector<FRenderProxyChange>&& Entries) noexcept
    {
        Next->Previous = Base;
        Next->Root = Base ? Source(Base) : Next;
        Next->Publication = Next;
        Next->Changes = std::move(Entries);
    }

private:
    static std::weak_ptr<const FRenderScenePacket> Source(const FRenderSceneSnapshot& Snapshot) noexcept
    {
        return Snapshot->Publication.lock() == Snapshot ? Snapshot->Root : std::weak_ptr<const FRenderScenePacket>(Snapshot);
    }

    std::weak_ptr<const FRenderScenePacket> Previous, Publication, Root;
    std::vector<FRenderProxyChange> Changes;
};
} // namespace Maho::Gameplay
