// Copyright (c) 2026 Maho Engine contributors.
// Adapted from Maho2 GPUDriven (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
#pragma once

#include <Asset/AssetFormat.h>
#include <GPUDriven/Detail/SceneRows.h>
#include <Material/VertexFactories.h>
#include <Material/VertexFactories/QuantizedCodec.h>
#include <RenderScene/RenderSceneTypes.h>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <tuple>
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

// The same authored material can be painted differently on every tile.
// Weightmap identifies the complete ordered group of control textures.
struct FLandscapeKey
{
    FAssetGuid Material{}, Weightmap{};
    bool operator==(const FLandscapeKey&) const noexcept = default;
    [[nodiscard]] bool IsValid() const noexcept { return Material.IsValid() && Weightmap.IsValid(); }
};

struct FLandscapeBinding
{
    FLandscapeKey Key;
    FAssetGuid Surface{}; // Unique material instance row, not an array offset.
};

struct FSceneInput
{
    Gameplay::FRenderSceneSnapshot Snapshot;
    std::span<const FMeshSource> Meshes;
    std::span<const Gameplay::FMeshInstanceStreamView> Instances;
    std::span<const FPoseSource> Poses;
    std::span<const FHeightSource> Heights;
    std::span<const FAssetGuid> Materials; // Stable row order shared with the rendering host.
    // Optional per-material world-space displacement bounds, one per row.
    // Applied to every section and LOD of an object before spatial indexing.
    std::span<const float> MaterialDisplacements{};
    // Only needed for painted tiles. Missing and ambiguous assignments fail Build.
    std::span<const FLandscapeBinding> LandscapeBindings{};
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
    std::vector<FShaderMatrix4> Bones;
    FSplineVertexData Spline{};
    FLandscapeVertexData Tile{};
    FAssetGuid Heightmap{};
    std::uint32_t Width = 0, Height = 0;
    FLandscapeKey Landscape{};
};

// CPU only. Proxy, Object and Batch index this scene's own immutable rows.
// The proxy key, stream and instance identity determine continuity. Keep
// eligibility before section, LOD or cluster expansion.
struct FObjectIdentity
{
    std::size_t Proxy = 0;
    std::uint32_t Object = 0;
    std::uint32_t Batch = 0;
    Gameplay::FMeshInstanceId Instance{};
    Gameplay::FRenderIntent Intent{};
    std::uint32_t VisibilityMask = 0;
    std::uint32_t FirstSection = 0, SectionCount = 0;

    [[nodiscard]] auto Key(const Gameplay::FRenderScenePacket& Scene) const noexcept
    {
        const auto Owner = Scene[Proxy].Key();
        // Sort by stable slot first so renewing a single occupant does not
        // scramble an otherwise ordered producer stream.
        return std::tuple{Owner.Object, Owner.Kind, Instance.Index, Instance.Generation};
    }
};

struct FScene
{
    Gameplay::FRenderSceneSnapshot Snapshot;
    std::vector<FAssetGuid> Materials;
    // GPUDriven reserves Padding[1] for excluded prior layers and Padding[2]
    // for rejected view-purpose bits. Zero in both words retains history.
    // Fixed factories use the same two words in the object or tile uniform.
    TSceneRows<FVertexObjectData> Objects;
    // One per object, ordered by Key for a linear merge across publications.
    // Only anonymous instances may have equal keys. A replacement backend
    // can omit this array to reject all cross-publication history.
    TSceneRows<FObjectIdentity, false> Identities;
    // Identity section ranges refer to Candidates. A virtual cut can expand
    // or remove clusters, so it retains only the original material row IDs.
    std::vector<std::uint32_t> SourceMaterialRows;
    TSceneRows<FStaticMeshVertex, false> Vertices;
    TSceneRows<FSkinnedMeshVertex, false> SkinVertices;
    TSceneRows<std::uint32_t, false> Indices; // Local to each LOD. Landscape indices are grid point IDs.
    TSceneRows<FCandidate> Candidates;
    std::vector<FBatch> Batches;
    // A packed NanoMesh pool contains overlapping replacement levels.
    // Every camera must evaluate its virtual cut before drawing this scene.
    bool bRequiresVirtualCut = false;
    // A rigid mesh revision shares one model-space domain across every LOD.
    // A streamed cut carries its base domains followed by the fixed file
    // domains. Its immutable packet owns the actual geometry streams.
    std::vector<FQuantizedBounds> QuantizationBounds;
    TSceneRows<std::uint16_t, false> VertexDomains; // Exactly one per Vertices entry.
    // Absolute vertex IDs in the respective pools. Shared LODs are stored
    // once, without padding for plain meshes or holes in semantic indices.
    FVertexChannelStore Channels, SkinChannels;
    std::vector<float> MaterialDisplacements;

    // Only a validated publication can establish a common draw layout.
    // Editable copies and replacement packets cannot inherit this proof.
    [[nodiscard]] bool SharesDrawLayout(const FScene& Other) const noexcept
    {
        return Layout && Layout == Other.Layout && Publication.lock().get() == this
            && Other.Publication.lock().get() == &Other;
    }
    [[nodiscard]] bool SharesMotionLayout(const FScene& Other) const noexcept
    {
        if (!KnownInstances || !SharesDrawLayout(Other)) return false;
        for (std::size_t I = 0; I < Batches.size(); ++I)
            if (Batches[I].Geometry != EGeometry::Rigid && (Batches[I].Geometry != EGeometry::Skin
                || Batches[I].Bones.size() != Other.Batches[I].Bones.size())) return false;
        return true;
    }
    [[nodiscard]] bool SharesRigidLayout(const FScene& Other) const noexcept
    {
        return Batches.size() == 1 && Batches[0].Geometry == EGeometry::Rigid && SharesDrawLayout(Other);
    }

private:
    friend class FSceneCompiler;
    struct FInstanceLayout;
    std::shared_ptr<const FInstanceLayout> Layout;
    std::weak_ptr<const FScene> Publication;
    bool KnownInstances = false;
};

// Both scenes are immutable. Use the last accepted submission of the same
// history stream, not the last attempted Build. Null rejects all history.
// Empty Out selects Current.Objects (unchanged). Otherwise Out covers all
// current rows, with previous transforms and eligibility for this transition
// only. PriorBatches maps fixed batches to compatible deformation inputs
// in Previous. UINT32_MAX or an empty map selects the current deformation.
// Synchronous, safe on independent outputs. Invalid packets return false.
// Allocation exceptions may propagate. Neither scene retains the other.
[[nodiscard]] bool ResolveObjectHistory(const FScene& Current, const FScene* Previous,
    std::vector<FVertexObjectData>& Out, std::vector<std::uint32_t>* PriorBatches = nullptr);

// Page-preserving version used during admission. Compared counts current
// rows inspected for motion, excluding page-directory comparisons.
[[nodiscard]] bool ResolveObjectHistory(const FScene& Current, const FScene* Previous,
    TSceneRows<FVertexObjectData>& Out, std::vector<std::uint32_t>* PriorBatches, std::uint64_t& Compared);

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

    // Apply the complete set of local transform replacements to a rigid
    // packet with known identities. All resources, materials and other
    // instance fields are inherited. Snapshot must directly follow Base's
    // publication. Use Build for layout changes, missed updates, or a null
    // result. Same synchronous borrowing and error contract as Build.
    [[nodiscard]] virtual std::shared_ptr<const FScene> UpdateTransforms(const FScene& Base,
        Gameplay::FRenderSceneSnapshot Snapshot, std::span<const Gameplay::FMeshInstanceTransformChange> Changes,
        std::string& Error) const = 0;
};
[[nodiscard]] std::unique_ptr<IBackend> CreateBackend();

// Publish a direct successor of a default-backend scene. Only skeletal
// transforms, bounds and pose bindings may change among geometry proxies.
// Supply every new palette. Omitted unchanged palettes and all mesh,
// material, displacement and other asset data are inherited from Base.
// On a missed publication, asset edit, LOD or layout change use Build.
// No state is committed on failure and no previous scene is retained.
[[nodiscard]] std::shared_ptr<const FScene> UpdatePoses(const FScene& Base,
    Gameplay::FRenderSceneSnapshot Snapshot, std::span<const FPoseSource> Poses, std::string& Error);
} // namespace Maho::GPUDriven
