// Copyright (c) 2026 Maho Engine contributors.
// Adapted from Maho2 GPUDriven (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
#pragma once

#include <Asset/AssetFormat.h>
#include <Material/VertexFactories.h>
#include <Material/VertexFactories/QuantizedCodec.h>
#include <RenderScene/RenderSceneTypes.h>

#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace Maho::GPUDriven
{
// Sparse, numbered streams matching the LOD vertex order, including
// duplicated seams. Each stream must cover the entire LOD. Missing UVs
// and user data read zero; missing vertex colors read linear white.
struct FMeshChannels
{
    std::span<const FVertexChannel> Streams{};
};

// All views are borrowed only during Build. Supply the complete LOD payloads
// for a mesh. Static resources have revision zero. Dynamic resources must
// match the proxy's nonzero revision, including when an asset ID is reused.
// All mesh UV0 coordinates must round to finite binary16. Camera and
// shadow passes use the same rounded value, including skinned draws.
// Proxy world bounds (mesh metadata for instances) enclose all source LODs.
// For rigid meshes the backend adds any missing quantization margin. Deformed
// proxies must include the full displaced envelope, including the spline's
// reconstruction error after UNORM16 position decoding and deformation.
struct FMeshSource
{
    FAssetGuid Mesh{};
    std::uint64_t Revision = 0;
    const FMeshAssetMeta* Meta = nullptr;
    std::span<const FStaticMeshLodPayload> Rigid;
    std::span<const FSkinnedMeshLodPayload> Skinned;
    std::span<const FMeshChannels> Channels{}; // empty or one entry per LOD
};

struct FPoseSource
{
    FAssetGuid Pose{};
    std::uint64_t Revision = 0;
    FAssetGuid Skeleton{};
    std::span<const FShaderMatrix4> Bones; // Current palette including inverse bind.
    std::span<const FShaderMatrix4> PreviousBones; // Empty explicitly disables motion.
};

// The feature resolves the matching sampled image when the graph is built.
// The same atlas is allowed to back several independent landscape proxies.
struct FHeightSource
{
    FAssetGuid Heightmap{};
    std::uint32_t Width = 0, Height = 0;
    std::uint32_t OffsetX = 0, OffsetY = 0;
    FShaderFloat2 Spacing{1, 1};
    float HeightScale = 1, HeightBias = 0;
    // Descending screen-size hints for steps 1,2,4,... Empty selects just level 0.
    std::span<const float> LodHints;
};

// Sparse instance history keyed by snapshot identity, never by GPU
// row. Index follows the current proxy's instance stream (zero otherwise).
// The publisher maps a stable simulation instance to its current index,
// supplying the last submitted relative transform in the prior view origin.
// Omitted identities retain their current pose and eligibility. For changes
// submit the previous resolved intent and effective layer mask, even when
// the transform is stationary. An omitted field means unchanged. Republish
// after the transition so the same rejection does not persist. Invalidate
// view history for topology changes, view-layer changes or origin rebases
// without corresponding transforms.
struct FPreviousTransform
{
    Gameplay::FRenderProxyKey Proxy{};
    std::uint32_t Instance = 0;
    FShaderMatrix4 World = FVertexObjectData::Identity;
    std::optional<Gameplay::FRenderIntent> Intent{};
    std::optional<std::uint32_t> VisibilityMask{};
};

struct FSceneInput
{
    Gameplay::FRenderSceneSnapshot Snapshot;
    std::span<const FMeshSource> Meshes;
    std::span<const Gameplay::FMeshInstanceStreamView> Instances;
    std::span<const FPoseSource> Poses;
    std::span<const FHeightSource> Heights;
    std::span<const FAssetGuid> Materials; // Stable row order shared with the rendering host.
    std::span<const FPreviousTransform> PreviousTransforms{};
    // Optional per-material world-space displacement bounds, one per row.
    // Applied to every section and LOD of an object before spatial indexing.
    std::span<const float> MaterialDisplacements{};
};

enum class EGeometry : std::uint32_t { Rigid, Skin, Spline, Landscape };

// One possible section of a draw, in shader word order. HalfSize.w is the
// inclusive maximum projected screen size, Center.w the exclusive minimum.
// Use -1 and FLT_MAX for open ends. All bounds are relative to Snapshot->Origin.
struct FCandidate
{
    FShaderFloat4 Center{};
    FShaderFloat4 HalfSize{};
    FPulledDraw Draw{}; // Object, base vertex, first index, material row.
    std::uint32_t IndexCount = 0;
    std::uint32_t VisibilityMask = 0;
    std::uint32_t Batch = 0;
    // Eligibility survives LOD and NanoMesh expansion. The GPU selects the
    // requested use independently from the 32 layer bits.
    Gameplay::FRenderIntent Intent{};
};
static_assert(sizeof(Gameplay::FRenderIntent) == 4 && offsetof(FCandidate, Intent) == 60);
static_assert(sizeof(FCandidate) == 64 && offsetof(FCandidate, Draw) == 32 && offsetof(FCandidate, IndexCount) == 48);

// Each batch owns one disjoint range of candidates. The GPU compacts visible
// draws into that same range in the output. Only deformation and terrain need
// per-object bindings. Rigid meshes share a single geometry pool and batch.
struct FBatch
{
    EGeometry Geometry = EGeometry::Rigid;
    std::uint32_t First = 0, Count = 0;
    std::uint32_t ObjectIndex = 0; // Fixed factories only.
    std::vector<FShaderMatrix4> Bones, PreviousBones;
    FSplineVertexData Spline{};
    FLandscapeVertexData Tile{};
    FAssetGuid Heightmap{};
    std::uint32_t Width = 0, Height = 0;
};

struct FScene
{
    Gameplay::FRenderSceneSnapshot Snapshot;
    std::vector<FAssetGuid> Materials;
    // GPUDriven reserves Padding[1] for excluded prior layers and Padding[2]
    // for rejected view-purpose bits. Zero in both words retains history.
    // Fixed factories use the same two words in the object or tile uniform.
    std::vector<FVertexObjectData> Objects;
    std::vector<FStaticMeshVertex> Vertices;
    std::vector<FSkinnedMeshVertex> SkinVertices;
    std::vector<std::uint32_t> Indices; // Local to each LOD. Landscape indices are grid point IDs.
    std::vector<FCandidate> Candidates;
    std::vector<FBatch> Batches;
    // A packed NanoMesh pool contains overlapping replacement levels.
    // Every camera must evaluate its virtual cut before drawing this scene.
    bool bRequiresVirtualCut = false;
    // A rigid mesh revision shares one model-space domain across every LOD.
    // A streamed cut carries its base domains followed by the fixed file
    // domains. Its immutable packet owns the actual geometry streams.
    std::vector<FQuantizedBounds> QuantizationBounds;
    std::vector<std::uint16_t> VertexDomains; // Exactly one per Vertices entry.
    // Absolute vertex IDs in the respective pools. Shared LODs are stored
    // once, without padding for plain meshes or holes in semantic indices.
    FVertexChannelStore Channels, SkinChannels;
    std::vector<float> MaterialDisplacements;
};

// Replace at composition time. Build is synchronous, not reentrant. No ECS,
// graphics device, module registration or render loop is needed. The caller
// owns each immutable result independently of the source arrays and backend.
// Invalid data returns null with a diagnostic. Allocation exceptions may propagate.
// A failed build never changes an earlier result. Keep provider code resident
// until its backend and all objects and deleters it contributed are released.
// Replacement producers must validate each local index plus vertex base,
// landscape grid ID, active bone and deformation against the factory contracts.
// The render path validates batch windows but never re-walks the mesh data.
class IBackend
{
public:
    virtual ~IBackend() = default;
    [[nodiscard]] virtual std::shared_ptr<const FScene> Build(const FSceneInput& Input, std::string& Error) const = 0;
};
[[nodiscard]] std::unique_ptr<IBackend> CreateBackend();
} // namespace Maho::GPUDriven
