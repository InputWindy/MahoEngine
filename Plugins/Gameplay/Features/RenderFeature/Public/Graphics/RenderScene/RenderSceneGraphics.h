// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <RenderScene/RenderSceneTypes.h>

#include <cstdint>
#include <optional>
#include <vector>

namespace Maho
{
struct FMeshAssetMeta;
struct FRenderFrameContext;
struct FRDGTextureHandle;
struct FRDGBufferHandle;

namespace Gameplay
{
// Synchronously borrowed metadata for the producer's frozen vertex and index
// streams. A different revision can have entirely different draw ranges.
struct FDynamicMeshView
{
    FAssetGuid Mesh;
    std::uint64_t GeometryRevision;
    const FMeshAssetMeta& Meta;
};

/// Slots are project-defined, e.g. vertex/index streams or textures in a material.
/// Texture and buffer slots are independent. A zero asset GUID is invalid.
struct FRenderResourceKey
{
    FAssetGuid Asset{};
    std::uint32_t Slot = 0;

    constexpr bool operator==(const FRenderResourceKey&) const noexcept = default;
};

// Draw ranges belong to the selected LOD, never to an ECS entity or proxy.
struct FResolvedMeshSection
{
    std::uint32_t IndexOffset = 0;
    std::uint32_t IndexCount = 0;
    std::uint32_t MeshletOffset = 0;
    std::uint32_t MeshletCount = 0;
    std::uint32_t MaterialSlot = 0;
    FAssetGuid Material{};
};

/// Optional driver-thread bridge. The host selects one frozen scene per graph.
/// Publish before binding resources. Bind only what this graph needs, once per
/// key and kind. Duplicate, invalid and foreign bindings fail without replacement.
/// Publishing and binding can throw on allocation failure. Lookup returns an
/// empty snapshot or handle on a miss. No asset loading or fallback is implied.
///
/// The framework clears the blackboard for each graph. Use these methods only
/// during declaration. Capture snapshots and handles by value in recording code,
/// declare all resource accesses to RDG and keep external resources alive through
/// GPU use. Never save a graph handle in the scene or reuse it on the next graph.
class FRenderSceneGraphics final
{
public:
    FRenderSceneGraphics() = delete;

    // Optional per-view selection. A mesh's level i > 0 becomes eligible at
    // ScreenSize <= Lods[i].ScreenSizeHint. Bias precedes inclusive limits.
    // Invalid thresholds, non-finite input or an empty range return nullopt.
    [[nodiscard]] static std::optional<std::uint32_t> SelectMeshLod(
        const FRenderLod& Lod, const FMeshAssetMeta& Mesh, float ScreenSize) noexcept;

    // The pipeline supplies validated metadata for Proxy.Mesh and selects the LOD.
    // Reuse Out across instances. Invalid layouts, missing materials and bad LODs
    // leave it empty. Allocation failure may propagate. No device or graph needed.
    [[nodiscard]] static bool ResolveSections(const FStaticMeshProxy& Proxy, const FMeshAssetMeta& Mesh,
        std::uint32_t LodIndex, std::vector<FResolvedMeshSection>& Out);
    [[nodiscard]] static bool ResolveSections(const FSkeletalMeshProxy& Proxy, const FMeshAssetMeta& Mesh,
        std::uint32_t LodIndex, std::vector<FResolvedMeshSection>& Out);
    [[nodiscard]] static bool ResolveSections(const FInstancedStaticMeshProxy& Proxy, const FMeshAssetMeta& Mesh,
        std::uint32_t LodIndex, std::vector<FResolvedMeshSection>& Out);
    [[nodiscard]] static bool ResolveSections(const FHLODProxy& Proxy, const FMeshAssetMeta& Mesh,
        std::uint32_t LodIndex, std::vector<FResolvedMeshSection>& Out);
    [[nodiscard]] static bool ResolveSections(const FSplineMeshProxy& Proxy, const FMeshAssetMeta& Mesh,
        std::uint32_t LodIndex, std::vector<FResolvedMeshSection>& Out);
    [[nodiscard]] static bool ResolveSections(const FDynamicMeshProxy& Proxy, FDynamicMeshView Geometry,
        std::uint32_t LodIndex, std::vector<FResolvedMeshSection>& Out);

    // ResolveSections on ISM and foliage gives batch defaults. For CPU
    // instances, apply sparse per-instance overrides before the batch and asset
    // defaults. LocalIndex starts at zero within Proxy.Instances.
    [[nodiscard]] static bool ResolveInstanceSections(const FInstancedStaticMeshProxy& Proxy,
        const FMeshAssetMeta& Mesh, std::uint32_t LodIndex, const FMeshInstanceStreamView& Stream,
        std::uint32_t LocalIndex, std::vector<FResolvedMeshSection>& Out);

    [[nodiscard]] static bool Publish(const FRenderFrameContext&, FRenderSceneSnapshot);
    [[nodiscard]] static FRenderSceneSnapshot FindScene(const FRenderFrameContext&) noexcept;

    [[nodiscard]] static bool BindTexture(const FRenderFrameContext&, FRenderResourceKey, FRDGTextureHandle);
    [[nodiscard]] static bool BindBuffer(const FRenderFrameContext&, FRenderResourceKey, FRDGBufferHandle);
    [[nodiscard]] static FRDGTextureHandle FindTexture(const FRenderFrameContext&, FRenderResourceKey) noexcept;
    [[nodiscard]] static FRDGBufferHandle FindBuffer(const FRenderFrameContext&, FRenderResourceKey) noexcept;
};
} // namespace Gameplay
} // namespace Maho
