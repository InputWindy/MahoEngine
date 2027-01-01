// Copyright (c) 2026 Maho Engine contributors.
/// @file
/// @brief Single-pass 3D DCC compiler (`assimp` + `meshoptimizer`):
///        - StaticMesh: glTF 2.0 / GLB / FBX / OBJ / Collada / PLY / STL -> vertex cache/overdraw/fetch
///          optimization, automatic LOD chain (`meshopt_simplify`), optional GPU-driven meshlets
///          (`meshopt_buildMeshlets`), and accurate AABB/bounding sphere.
///        - SkeletalMesh + Skeleton + AnimationClip: extracts bone hierarchy, inverse bind matrices,
///          top-4 normalized bone weights, and all animation keyframe channels into companion
///          `<Stem>.skeleton.masset` & `<Stem>.anim_<N>.masset` assets with linked GUID dependencies.
#include "CompilerInternal.h"

#include <assimp/DefaultIOSystem.h>
#include <assimp/Importer.hpp>
#include <assimp/postprocess.h>
#include <assimp/scene.h>
#include <meshoptimizer.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <map>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace Maho::AssetCompiler::Detail
{

namespace
{

// Assimp resolves external buffers and material libraries itself. Keep its actual read
// set (including failed lookups before a fallback) in the local DDC, never in a .masset.
class FMeshSourceIO final : public Assimp::DefaultIOSystem
{
    struct FInput
    {
        bool Present = false;
        std::uint64_t Hash = 0;
    };

public:
    explicit FMeshSourceIO(std::string MainFile) : Source(std::move(MainFile)) {}

    bool Exists(const char* File) const override
    {
        const bool Found = Assimp::DefaultIOSystem::Exists(File);
        if (!Found && File) { Observe(File, false); }
        return Found;
    }

    Assimp::IOStream* Open(const char* File, const char* Mode) override
    {
        auto* Stream = Assimp::DefaultIOSystem::Open(File, Mode);
        if (Mode[0] == 'r') { Observe(File, Stream != nullptr); }
        return Stream;
    }

    bool WriteInputs(FAssetBinaryWriter& W) const
    {
        if (!Cacheable) { return false; }
        W.WriteU32(static_cast<std::uint32_t>(Inputs.size()));
        for (const auto& [File, Input] : Inputs)
        {
            W.WriteString(File);
            W.WriteU8(Input.Present ? 1u : 0u);
            W.WriteU64(Input.Hash);
        }
        return true;
    }

    static bool MatchInputs(FAssetBinaryReader& R)
    {
        std::uint32_t Count = 0;
        if (!R.ReadU32(Count) || Count > KAssetMaxDependencies) { return false; }
        try
        {
            Assimp::DefaultIOSystem IO;
            for (std::uint32_t I = 0; I < Count; ++I)
            {
                std::string File;
                std::uint8_t Present = 0;
                std::uint64_t Expected = 0, Actual = 0;
                if (!R.ReadString(File) || File.empty() || !R.ReadU8(Present) || Present > 1u
                    || !R.ReadU64(Expected)) { return false; }
                if (!Present)
                {
                    if (IO.Exists(File.c_str())) { return false; }
                }
                else if (!HashInput(File, Actual) || Actual != Expected) { return false; }
            }
        }
        catch (...) { return false; }
        return true;
    }

private:
    static bool HashInput(const std::string& File, std::uint64_t& Hash)
    {
        std::vector<std::byte> Bytes;
        std::string Ignored;
        if (!ReadPhysicalFile(Utf8ToPath(File), Bytes, Ignored)) { return false; }
        Hash = ComputeAssetHash64(Bytes.data(), Bytes.size());
        return true;
    }

    void Observe(const char* File, bool Present) const noexcept
    {
        if (!Cacheable || Source == File) { return; } // Already covered by the primary key.
        try
        {
            auto [It, Added] = Inputs.try_emplace(File, FInput{Present, 0});
            if (Inputs.size() > KAssetMaxDependencies || It->second.Present != Present
                || (Added && Present && !HashInput(It->first, It->second.Hash)))
            {
                Cacheable = false;
            }
        }
        catch (...) { Cacheable = false; } // An untrackable input only disables cache storage.
    }

    std::string Source;
    mutable std::map<std::string, FInput> Inputs;
    mutable bool Cacheable = true;
};

void ConvertAiMatrixToColumnMajor(const aiMatrix4x4& M, float Out[16]) noexcept
{
    // Assimp is row-major (translation in a4,b4,c4); Maho is column-major (translation in [12..14]).
    Out[0]  = M.a1; Out[1]  = M.b1; Out[2]  = M.c1; Out[3]  = M.d1;
    Out[4]  = M.a2; Out[5]  = M.b2; Out[6]  = M.c2; Out[7]  = M.d2;
    Out[8]  = M.a3; Out[9]  = M.b3; Out[10] = M.c3; Out[11] = M.d3;
    Out[12] = M.a4; Out[13] = M.b4; Out[14] = M.c4; Out[15] = M.d4;
}

void CollectNodeHierarchy(const aiNode* Node,
    std::int32_t ParentIdx,
    const std::unordered_map<std::string, aiMatrix4x4>& OffsetByBoneName,
    FSkeletonAssetData& OutSkeleton,
    std::unordered_map<std::string, std::int32_t>& OutBoneNameToIdx)
{
    if (Node == nullptr) { return; }

    const std::string Name = Node->mName.C_Str();
    const std::int32_t MyIdx = static_cast<std::int32_t>(OutSkeleton.Bones.size());
    FSkeletonBoneDesc Bone{};
    Bone.Name        = Name;
    Bone.ParentIndex = ParentIdx;

    aiVector3D Scaling(1.0f, 1.0f, 1.0f);
    aiQuaternion Rotation;
    aiVector3D Position(0.0f, 0.0f, 0.0f);
    Node->mTransformation.Decompose(Scaling, Rotation, Position);
    Bone.LocalRestPos[0]   = Position.x;
    Bone.LocalRestPos[1]   = Position.y;
    Bone.LocalRestPos[2]   = Position.z;
    Bone.LocalRestRot[0]   = Rotation.x;
    Bone.LocalRestRot[1]   = Rotation.y;
    Bone.LocalRestRot[2]   = Rotation.z;
    Bone.LocalRestRot[3]   = Rotation.w;
    Bone.LocalRestScale[0] = Scaling.x;
    Bone.LocalRestScale[1] = Scaling.y;
    Bone.LocalRestScale[2] = Scaling.z;

    if (const auto It = OffsetByBoneName.find(Name); It != OffsetByBoneName.end())
    {
        ConvertAiMatrixToColumnMajor(It->second, Bone.InverseBindMat);
    }

    OutBoneNameToIdx[Name] = MyIdx;
    OutSkeleton.Bones.push_back(std::move(Bone));

    for (unsigned I = 0; I < Node->mNumChildren; ++I)
    {
        CollectNodeHierarchy(Node->mChildren[I], MyIdx, OffsetByBoneName, OutSkeleton, OutBoneNameToIdx);
    }
}

template <typename TVertex>
void OptimizeVertexIndexBuffers(std::vector<TVertex>& Vertices, std::vector<std::uint32_t>& Indices,
    std::vector<FMeshColor0>& Colors)
{
    if (Vertices.empty() || Indices.size() < 3u) { return; }

    // 1. Weld identical vertices via meshoptimizer remap
    // The remap is indexed by source vertex. Decimation can leave more
    // source vertices than indices, especially with shared source accessors.
    std::vector<std::uint32_t> Remap(Vertices.size());
    // The complete attribute tuple determines whether corners can be welded.
    // The optional stream must follow both welding and the final fetch remap.
    const meshopt_Stream Streams[] = {
        {Vertices.data(), sizeof(TVertex), sizeof(TVertex)},
        {Colors.data(), sizeof(FMeshColor0), sizeof(FMeshColor0)}};
    const std::size_t UniqueVertices = Colors.empty()
        ? meshopt_generateVertexRemap(Remap.data(), Indices.data(), Indices.size(),
            Vertices.data(), Vertices.size(), sizeof(TVertex))
        : meshopt_generateVertexRemapMulti(Remap.data(), Indices.data(), Indices.size(),
            Vertices.size(), Streams, 2);

    std::vector<std::uint32_t> NewIndices(Indices.size());
    std::vector<TVertex>       NewVertices(UniqueVertices);
    meshopt_remapIndexBuffer(NewIndices.data(), Indices.data(), Indices.size(), Remap.data());
    meshopt_remapVertexBuffer(NewVertices.data(), Vertices.data(), Vertices.size(),
        sizeof(TVertex), Remap.data());

    // 2. Vertex cache optimization
    meshopt_optimizeVertexCache(NewIndices.data(), NewIndices.data(), NewIndices.size(), UniqueVertices);

    // 3. Overdraw optimization
    meshopt_optimizeOverdraw(NewIndices.data(), NewIndices.data(), NewIndices.size(),
        &NewVertices[0].Position[0], UniqueVertices, sizeof(TVertex), 1.05f);

    // 4. Vertex fetch locality optimization
    if (Colors.empty())
    {
        const std::size_t FinalVerts = meshopt_optimizeVertexFetch(
            NewVertices.data(), NewIndices.data(), NewIndices.size(),
            NewVertices.data(), UniqueVertices, sizeof(TVertex));
        NewVertices.resize(FinalVerts);
    }
    else
    {
        std::vector<FMeshColor0> Welded(UniqueVertices);
        meshopt_remapVertexBuffer(Welded.data(), Colors.data(), Colors.size(), sizeof(FMeshColor0), Remap.data());
        const std::size_t Count = meshopt_optimizeVertexFetchRemap(
            Remap.data(), NewIndices.data(), NewIndices.size(), UniqueVertices);
        Colors.resize(Count);
        Vertices.resize(Count);
        meshopt_remapVertexBuffer(Colors.data(), Welded.data(), UniqueVertices, sizeof(FMeshColor0), Remap.data());
        meshopt_remapVertexBuffer(Vertices.data(), NewVertices.data(), UniqueVertices, sizeof(TVertex), Remap.data());
        meshopt_remapIndexBuffer(Indices.data(), NewIndices.data(), NewIndices.size(), Remap.data());
        return;
    }

    Vertices = std::move(NewVertices);
    Indices  = std::move(NewIndices);
}

template <typename TVertex>
[[nodiscard]] bool AppendMeshlets(const std::vector<TVertex>& Vertices,
    const std::vector<std::uint32_t>& Indices, std::uint32_t BaseVertex, FMeshletPayload& Out)
{
    const auto VertexOffset = static_cast<std::uint32_t>(Out.MeshletVertices.size());
    const auto TriangleOffset = static_cast<std::uint32_t>(Out.MeshletTriangles.size());

    static constexpr std::size_t KMaxVerts = 64u;
    static constexpr std::size_t KMaxTris  = 124u;
    static constexpr float       KConeWeight = 0.0f;

    const std::size_t MaxMeshlets = meshopt_buildMeshletsBound(Indices.size(), KMaxVerts, KMaxTris);
    std::vector<meshopt_Meshlet> RawMeshlets(MaxMeshlets);
    Out.MeshletVertices.resize(VertexOffset + MaxMeshlets * KMaxVerts);
    Out.MeshletTriangles.resize(TriangleOffset + MaxMeshlets * KMaxTris * 3u);

    const std::size_t Count = meshopt_buildMeshlets(
        RawMeshlets.data(), Out.MeshletVertices.data() + VertexOffset, Out.MeshletTriangles.data() + TriangleOffset,
        Indices.data(), Indices.size(),
        &Vertices[0].Position[0], Vertices.size(), sizeof(TVertex),
        KMaxVerts, KMaxTris, KConeWeight);

    if (!Count) { return false; }

    const meshopt_Meshlet& Last = RawMeshlets[Count - 1u];
    Out.MeshletVertices.resize(VertexOffset + Last.vertex_offset + Last.vertex_count);
    Out.MeshletTriangles.resize(TriangleOffset + Last.triangle_offset + ((Last.triangle_count * 3u + 3u) & ~3u));

    for (std::size_t I = 0; I < Count; ++I)
    {
        const meshopt_Meshlet& M = RawMeshlets[I];
        const meshopt_Bounds Bounds = meshopt_computeMeshletBounds(
            &Out.MeshletVertices[VertexOffset + M.vertex_offset],
            &Out.MeshletTriangles[TriangleOffset + M.triangle_offset],
            M.triangle_count,
            &Vertices[0].Position[0], Vertices.size(), sizeof(TVertex));

        FMeshletDesc& Dst   = Out.Meshlets.emplace_back();
        Dst.VertexOffset    = VertexOffset + M.vertex_offset;
        Dst.TriangleOffset  = TriangleOffset + M.triangle_offset;
        Dst.VertexCount     = M.vertex_count;
        Dst.TriangleCount   = M.triangle_count;
        Dst.Center[0]       = Bounds.center[0];
        Dst.Center[1]       = Bounds.center[1];
        Dst.Center[2]       = Bounds.center[2];
        Dst.Radius          = Bounds.radius;
    }
    // Bounds use section-local vertices. Only the stored references use LOD indices.
    for (std::size_t I = VertexOffset; I < Out.MeshletVertices.size(); ++I)
    {
        Out.MeshletVertices[I] += BaseVertex;
    }
    return true;
}

template <typename TVertex>
void ComputeMeshBounds(const std::vector<TVertex>& Vertices, FMeshAssetMeta& Meta) noexcept
{
    if (Vertices.empty())
    {
        for (int K = 0; K < 3; ++K) { Meta.BoundsMin[K] = 0.0f; Meta.BoundsMax[K] = 0.0f; }
        Meta.BoundingRadius = 0.0f;
        return;
    }
    for (int K = 0; K < 3; ++K)
    {
        Meta.BoundsMin[K] = std::numeric_limits<float>::infinity();
        Meta.BoundsMax[K] = -std::numeric_limits<float>::infinity();
    }
    for (const TVertex& V : Vertices)
    {
        for (int K = 0; K < 3; ++K)
        {
            Meta.BoundsMin[K] = std::min(Meta.BoundsMin[K], V.Position[K]);
            Meta.BoundsMax[K] = std::max(Meta.BoundsMax[K], V.Position[K]);
        }
    }
    const float Cx = 0.5f * (Meta.BoundsMin[0] + Meta.BoundsMax[0]);
    const float Cy = 0.5f * (Meta.BoundsMin[1] + Meta.BoundsMax[1]);
    const float Cz = 0.5f * (Meta.BoundsMin[2] + Meta.BoundsMax[2]);
    float MaxDistSq = 0.0f;
    for (const TVertex& V : Vertices)
    {
        const float Dx = V.Position[0] - Cx;
        const float Dy = V.Position[1] - Cy;
        const float Dz = V.Position[2] - Cz;
        MaxDistSq = std::max(MaxDistSq, Dx * Dx + Dy * Dy + Dz * Dz);
    }
    Meta.BoundingRadius = std::sqrt(MaxDistSq);
}

struct FWeightAccum
{
    std::uint16_t Indices[4] = { 0, 0, 0, 0 };
    float         Weights[4] = { 0.0f, 0.0f, 0.0f, 0.0f };

    void Add(std::uint16_t BoneIdx, float Weight) noexcept
    {
        if (Weight <= 0.0f) { return; }
        int MinSlot = 0;
        for (int I = 1; I < 4; ++I)
        {
            if (Weights[I] < Weights[MinSlot]) { MinSlot = I; }
        }
        if (Weight > Weights[MinSlot])
        {
            Indices[MinSlot] = BoneIdx;
            Weights[MinSlot] = Weight;
        }
    }

    void Pack(std::uint16_t OutIndices[4], std::uint16_t OutWeights[4]) const noexcept
    {
        float Sum = Weights[0] + Weights[1] + Weights[2] + Weights[3];
        if (Sum <= 1e-6f)
        {
            OutIndices[0] = 0; OutIndices[1] = 0; OutIndices[2] = 0; OutIndices[3] = 0;
            OutWeights[0] = 65535; OutWeights[1] = 0; OutWeights[2] = 0; OutWeights[3] = 0;
            return;
        }
        std::uint32_t Total = 0;
        int MaxSlot = 0;
        for (int I = 0; I < 4; ++I)
        {
            OutIndices[I] = Indices[I];
            const float Norm = Weights[I] / Sum;
            const std::uint16_t Q = static_cast<std::uint16_t>(std::clamp(std::lround(Norm * 65535.0f), 0l, 65535l));
            OutWeights[I] = Q;
            Total += Q;
            if (Weights[I] > Weights[MaxSlot]) { MaxSlot = I; }
        }
        if (Total != 65535u)
        {
            const std::int32_t Diff = 65535 - static_cast<std::int32_t>(Total);
            const std::int32_t Adjusted = std::clamp(static_cast<std::int32_t>(OutWeights[MaxSlot]) + Diff, 0, 65535);
            OutWeights[MaxSlot] = static_cast<std::uint16_t>(Adjusted);
        }
    }
};

struct FStaticPlacement
{
    unsigned MeshIndex;
    aiMatrix4x4 Transform;
    const aiNode* Node;
};

// An aiMesh is a shared resource, not an occurrence in the imported scene.
// The static mesh payload has no node table, so resolve each reference once.
bool CollectStaticPlacements(const aiScene& Scene, std::vector<FStaticPlacement>& Out, std::string& Error)
{
    struct FVisit { const aiNode* Node; aiMatrix4x4 Parent; };
    std::vector<FVisit> Pending{{Scene.mRootNode, {}}};
    std::size_t RemainingIndices = KAssetMaxPodElements;
    while (!Pending.empty())
    {
        const auto [Node, Parent] = Pending.back();
        Pending.pop_back();
        const auto World = Parent * Node->mTransformation;
        for (unsigned I = 0; I < Node->mNumMeshes; ++I)
        {
            const auto Index = Node->mMeshes[I];
            if (Index >= Scene.mNumMeshes)
            {
                Error = "Invalid static node mesh index";
                return false;
            }
            const auto& Mesh = *Scene.mMeshes[Index];
            if (!(Mesh.mPrimitiveTypes & aiPrimitiveType_TRIANGLE)) { continue; }
            // Limit expansion before allocating any per-instance vertex arrays.
            if (Out.size() >= KMaxMeshSections || Mesh.mNumFaces > RemainingIndices / 3u)
            {
                Error = "Static node instances exceed mesh section or index limits";
                return false;
            }
            RemainingIndices -= Mesh.mNumFaces * 3u;
            Out.push_back({Index, World, Node});
        }
        for (unsigned I = Node->mNumChildren; I > 0; --I)
            Pending.push_back({Node->mChildren[I-1], World});
    }
    // Keep existing section order for unique meshes. Repeated references
    // to the same source retain their order in the node hierarchy.
    std::stable_sort(Out.begin(), Out.end(), [](const auto& A, const auto& B) { return A.MeshIndex < B.MeshIndex; });
    return true;
}

bool BakeStaticPlacement(const FStaticPlacement& Placement, const aiMesh& Source, float Scale,
    FStaticMeshLodPayload& Data, std::string& Error)
{
    const auto& World = Placement.Transform;
    if (World == aiMatrix4x4{}) { return true; }
    const auto Fail = [&](const char* Reason)
    {
        Error = std::string("Static node '") + Placement.Node->mName.C_Str() + "': " + Reason;
        return false;
    };
    const aiMatrix3x3 Linear(World);
    const auto Det = Linear.Determinant();
    if (World.d1 != 0 || World.d2 != 0 || World.d3 != 0 || World.d4 != 1 || !std::isfinite(Det) || Det == 0)
        return Fail("non-affine or singular transform");
    auto Normal = Linear;
    Normal.Inverse().Transpose();
    const auto TransformDirection = [](float* Values, const aiMatrix3x3& Matrix)
    {
        const auto V = Matrix * aiVector3D(Values[0], Values[1], Values[2]);
        const auto Length = std::hypot(V.x, V.y, V.z);
        if (!std::isfinite(Length) || Length == 0) { return false; }
        Values[0] = V.x / Length;
        Values[1] = V.y / Length;
        Values[2] = V.z / Length;
        return true;
    };
    for (std::size_t I = 0; I < Data.Vertices.size(); ++I)
    {
        auto& V = Data.Vertices[I];
        // Apply the importer's unit factor once, including node translation.
        const auto P = (World * Source.mVertices[I]) * Scale;
        if (!std::isfinite(P.x) || !std::isfinite(P.y) || !std::isfinite(P.z)
            || !TransformDirection(V.Normal, Normal) || !TransformDirection(V.Tangent, Linear))
            return Fail("invalid transformed vertex or tangent basis");
        V.Position[0] = P.x;
        V.Position[1] = P.y;
        V.Position[2] = P.z;
        if (Det < 0) { V.Tangent[3] = -V.Tangent[3]; }
    }
    if (Det < 0)
    {
        for (std::size_t I = 0; I < Data.Indices.size(); I += 3)
            std::swap(Data.Indices[I + 1], Data.Indices[I + 2]);
    }
    return true;
}

// A section is a draw range. Keep indices local through all meshoptimizer
// operations. Joining sections earlier would mix slots or require a full-mesh
// scratch buffer per section.
template <typename TPayload>
bool BuildMeshLods(const aiScene& Scene, const FAssetMetaSettings& Meta,
    const std::unordered_map<std::string, std::int32_t>& BoneNameToIdx,
    FMeshAssetMeta& MeshMeta, std::vector<FAssetChunkWriteInput>& MeshChunks, std::string& OutError)
{
    constexpr bool Skinned = std::is_same_v<TPayload, FSkinnedMeshLodPayload>;
    struct FSection
    {
        std::uint32_t MaterialSlot;
        TPayload Original;
        std::vector<FMeshColor0> Colors;
    };
    std::vector<FSection> Sections;
    bool HasColor0 = false;
    const float Scale = Meta.ScaleFactor;
    // Skeleton and animation companions retain their own local transformations.
    const bool BakeNodes = !Skinned && !Scene.mNumAnimations;
    std::vector<FStaticPlacement> Placements;
    if (BakeNodes && !CollectStaticPlacements(Scene, Placements, OutError)) { return false; }
    const auto Count = BakeNodes ? Placements.size() : Scene.mNumMeshes;
    for (std::size_t M = 0; M < Count; ++M)
    {
        const aiMesh* Mesh = Scene.mMeshes[BakeNodes ? Placements[M].MeshIndex : M];
        if (!(Mesh->mPrimitiveTypes & aiPrimitiveType_TRIANGLE)) { continue; }
        if (Mesh->mMaterialIndex >= MeshMeta.MaterialSlots.size() || Sections.size() >= KMaxMeshSections)
        {
            OutError = "Invalid mesh section count or material slot";
            return false;
        }

        std::vector<FWeightAccum> Weights;
        if constexpr (Skinned)
        {
            Weights.resize(Mesh->mNumVertices);
            for (unsigned B = 0; B < Mesh->mNumBones; ++B)
            {
                const aiBone* Bone = Mesh->mBones[B];
                const auto It = BoneNameToIdx.find(Bone->mName.C_Str());
                if (It == BoneNameToIdx.end()) { continue; }
                const std::uint16_t BoneIdx = static_cast<std::uint16_t>(It->second);
                for (unsigned W = 0; W < Bone->mNumWeights; ++W)
                {
                    const aiVertexWeight& VW = Bone->mWeights[W];
                    if (VW.mVertexId < Mesh->mNumVertices)
                    {
                        Weights[VW.mVertexId].Add(BoneIdx, VW.mWeight);
                    }
                }
            }
        }

        std::vector<FMeshColor0> Colors;
        if constexpr (!Skinned)
        {
            for (unsigned Set = 1; Set < AI_MAX_NUMBER_OF_COLOR_SETS; ++Set)
            {
                if (Mesh->HasVertexColors(Set))
                {
                    OutError = "Static meshes support only COLOR_0";
                    return false;
                }
            }
            if (Mesh->HasVertexColors(0))
            {
                HasColor0 = true;
                Colors.reserve(Mesh->mNumVertices);
                for (unsigned V = 0; V < Mesh->mNumVertices; ++V)
                {
                    const auto& C = Mesh->mColors[0][V];
                    Colors.push_back({C.r, C.g, C.b, C.a});
                    if (!IsFiniteMeshColor0(Colors.back()))
                    {
                        OutError = "Non-finite static mesh COLOR_0";
                        return false;
                    }
                }
            }
        }
        TPayload Data;
        Data.Vertices.reserve(Mesh->mNumVertices);
        Data.Indices.reserve(static_cast<std::size_t>(Mesh->mNumFaces) * 3u);
        for (unsigned V = 0; V < Mesh->mNumVertices; ++V)
        {
            auto& Vert = Data.Vertices.emplace_back();
            Vert.Position[0] = Mesh->mVertices[V].x * Scale;
            Vert.Position[1] = Mesh->mVertices[V].y * Scale;
            Vert.Position[2] = Mesh->mVertices[V].z * Scale;
            if (Mesh->HasNormals())
            {
                Vert.Normal[0] = Mesh->mNormals[V].x;
                Vert.Normal[1] = Mesh->mNormals[V].y;
                Vert.Normal[2] = Mesh->mNormals[V].z;
            }
            if (Mesh->HasTangentsAndBitangents())
            {
                Vert.Tangent[0] = Mesh->mTangents[V].x;
                Vert.Tangent[1] = Mesh->mTangents[V].y;
                Vert.Tangent[2] = Mesh->mTangents[V].z;
                // Compute handedness sign from cross(N, T) . B
                const aiVector3D Cross = Mesh->HasNormals()
                    ? (Mesh->mNormals[V] ^ Mesh->mTangents[V])
                    : aiVector3D(0, 0, 1);
                const float Dot = Cross * Mesh->mBitangents[V];
                Vert.Tangent[3] = (Dot < 0.0f) ? -1.0f : 1.0f;
            }
            if (Mesh->HasTextureCoords(0))
            {
                Vert.UV0[0] = Mesh->mTextureCoords[0][V].x;
                Vert.UV0[1] = Mesh->mTextureCoords[0][V].y;
            }
            if constexpr (Skinned) { Weights[V].Pack(Vert.BoneIndices, Vert.BoneWeights); }
        }

        for (unsigned F = 0; F < Mesh->mNumFaces; ++F)
        {
            const aiFace& Face = Mesh->mFaces[F];
            if (Face.mNumIndices == 3u)
            {
                for (unsigned Corner = 0; Corner < 3u; ++Corner)
                {
                    if (Face.mIndices[Corner] >= Mesh->mNumVertices)
                    {
                        OutError = "Invalid mesh section vertex index";
                        return false;
                    }
                    Data.Indices.push_back(Face.mIndices[Corner]);
                }
            }
        }

        if (Data.Indices.empty()) { continue; }
        if constexpr (!Skinned)
        {
            if (BakeNodes && !BakeStaticPlacement(Placements[M], *Mesh, Scale, Data, OutError)) { return false; }
        }
        OptimizeVertexIndexBuffers(Data.Vertices, Data.Indices, Colors);
        Sections.push_back({Mesh->mMaterialIndex, std::move(Data), std::move(Colors)});
    }
    if (Sections.empty())
    {
        OutError = "Mesh contains no triangle sections";
        return false;
    }

    // Preserve the skinned source LOD. Static simplification locks the borders
    // between sections. A section that cannot shrink keeps its original range.
    const auto LodCount = !Skinned && Meta.bGenerateLods ? std::clamp(Meta.LodCount, 1u, 4u) : 1u;
    static constexpr float KLodScreenHints[] = {1.0f, 0.45f, 0.20f, 0.08f};
    for (std::uint32_t Level = 0; Level < LodCount; ++Level)
    {
        TPayload Lod;
        std::vector<FMeshColor0> LodColors;
        FMeshletPayload Meshlets;
        FMeshLodDesc Desc;
        Desc.LodIndex = Level;
        Desc.ScreenSizeHint = KLodScreenHints[Level];
        Desc.Submeshes.reserve(Sections.size());
        for (const auto& Section : Sections)
        {
            const auto& Source = Section.Original;
            const auto* Data = &Source;
            TPayload Reduced;
            const auto* Colors = &Section.Colors;
            std::vector<FMeshColor0> ReducedColors;
            if (Level && Source.Indices.size() >= 12u)
            {
                const auto Target = std::max<std::size_t>(1, (Source.Indices.size() / 3u) >> Level) * 3u;
                Reduced.Indices.resize(Source.Indices.size());
                const auto Result = meshopt_simplify(Reduced.Indices.data(), Source.Indices.data(),
                    Source.Indices.size(), Source.Vertices.front().Position, Source.Vertices.size(),
                    sizeof(Source.Vertices.front()), Target, 0.05f,
                    Sections.size() > 1u ? meshopt_SimplifyLockBorder : 0, nullptr);
                if (Result >= 3u && Result < Source.Indices.size())
                {
                    Reduced.Indices.resize(Result);
                    Reduced.Vertices = Source.Vertices;
                    ReducedColors = Section.Colors;
                    OptimizeVertexIndexBuffers(Reduced.Vertices, Reduced.Indices, ReducedColors);
                    Colors = &ReducedColors;
                    Data = &Reduced;
                }
            }

            // Match the binary reader's maximum POD array length before any
            // offset is narrowed to the asset's 32-bit addressing.
            if (Data->Vertices.size() > KAssetMaxPodElements - Lod.Vertices.size()
                || Data->Indices.size() > KAssetMaxPodElements - Lod.Indices.size())
            {
                OutError = "Mesh LOD exceeds the asset array limit";
                return false;
            }
            FMeshSubmeshDesc Sub{};
            Sub.MaterialSlot = Section.MaterialSlot;
            Sub.IndexOffset = static_cast<std::uint32_t>(Lod.Indices.size());
            Sub.IndexCount = static_cast<std::uint32_t>(Data->Indices.size());
            const auto BaseVertex = static_cast<std::uint32_t>(Lod.Vertices.size());
            if (Meta.bGenerateMeshlets)
            {
                Sub.MeshletOffset = static_cast<std::uint32_t>(Meshlets.Meshlets.size());
                if (!AppendMeshlets(Data->Vertices, Data->Indices, BaseVertex, Meshlets)
                    || Meshlets.MeshletVertices.size() > KAssetMaxPodElements
                    || Meshlets.MeshletTriangles.size() > KAssetMaxPodElements)
                {
                    OutError = "Unable to encode section meshlets within the asset array limit";
                    return false;
                }
                Sub.MeshletCount = static_cast<std::uint32_t>(Meshlets.Meshlets.size()) - Sub.MeshletOffset;
            }
            Lod.Vertices.insert(Lod.Vertices.end(), Data->Vertices.begin(), Data->Vertices.end());
            if (HasColor0)
            {
                // Mixed source sections use the renderer's white default for missing colors.
                if (Colors->empty()) { LodColors.resize(Lod.Vertices.size()); }
                else { LodColors.insert(LodColors.end(), Colors->begin(), Colors->end()); }
            }
            for (const auto Index : Data->Indices) { Lod.Indices.push_back(BaseVertex + Index); }
            Desc.Submeshes.push_back(Sub);
        }
        Desc.VertexCount = static_cast<std::uint32_t>(Lod.Vertices.size());
        Desc.IndexCount = static_cast<std::uint32_t>(Lod.Indices.size());
        Desc.MeshletCount = static_cast<std::uint32_t>(Meshlets.Meshlets.size());
        if (!Level) { ComputeMeshBounds(Lod.Vertices, MeshMeta); }
        else if (Desc.IndexCount >= MeshMeta.Lods.back().IndexCount) { break; }

        const auto ChunkIndex = static_cast<std::uint16_t>(Level);
        std::vector<std::byte> Bytes;
        if constexpr (Skinned) { SerializeSkinnedMeshLod(Lod, Bytes); }
        else { SerializeStaticMeshLod(Lod, Bytes); }
        MeshChunks.push_back(MakeChunkInput(EAssetChunkKind::MeshLod, ChunkIndex, Bytes, Meta.Compression));
        if (HasColor0)
        {
            if (!SerializeMeshColor0(LodColors, Desc.VertexCount, Bytes))
            {
                OutError = "Invalid static mesh COLOR_0 LOD stream";
                return false;
            }
            MeshChunks.push_back(MakeChunkInput(EAssetChunkKind::MeshColor0, ChunkIndex, Bytes, Meta.Compression));
        }
        if (Desc.MeshletCount)
        {
            SerializeMeshlets(Meshlets, Bytes);
            MeshChunks.push_back(MakeChunkInput(EAssetChunkKind::Meshlets, ChunkIndex, Bytes, Meta.Compression));
        }
        MeshMeta.Lods.push_back(std::move(Desc));
    }
    return true;
}

struct FBundleItem
{
    FAssetHeader Header;
    std::vector<FAssetChunkWriteInput> Chunks;
    std::vector<std::byte> Encoded{};
    std::span<const std::byte> Image{}; // Borrows Encoded or the live DDC entry through publication.
};

// Include effective input data from external .bin/.mtl files via the same
// uncompressed chunk hashes used by the runtime. The local cache key (and its
// physical source location) never participates in this shared identity.
std::uint64_t BundleIdentity(std::uint64_t Recipe, const std::vector<FBundleItem>& Items)
{
    auto Id = HashCombine64(Recipe, Items.size());
    const auto Append = [&](const auto& Chunks)
    {
        Id = HashCombine64(Id, Chunks.size());
        for (const auto& C : Chunks)
        {
            Id = HashCombine64(Id, static_cast<std::uint64_t>(C.Kind));
            Id = HashCombine64(Id, C.LevelIndex);
            Id = HashCombine64(Id, C.UncompressedSize);
            Id = HashCombine64(Id, C.ContentHash64);
        }
    };
    for (const auto& Item : Items)
    {
        Id = HashCombine64(Id, static_cast<std::uint64_t>(Item.Header.AssetType));
        if (Item.Chunks.empty()) Append(Item.Header.Chunks);
        else Append(Item.Chunks);
    }
    return Id;
}

bool RestoreBundle(std::span<const std::byte> Bytes, std::uint64_t Key, std::uint64_t Recipe,
    std::vector<FBundleItem>& Items)
{
    if (Bytes.size() <= 8) { return false; }
    FAssetBinaryReader Trailer(Bytes.last(8));
    std::uint64_t Stamp{};
    Bytes = Bytes.first(Bytes.size()-8);
    if (!Trailer.ReadU64(Stamp) || Stamp != HashCombine64(Key, ComputeAssetHash64(Bytes.data(),Bytes.size())))
        return false;
    FAssetBinaryReader R(Bytes);
    std::uint32_t Count{};
    if (!FMeshSourceIO::MatchInputs(R) || !R.ReadU32(Count) || !Count || Count > 256u) { return false; }
    std::vector<FBundleItem> Candidates(Count);
    for (auto& Item : Candidates)
    {
        std::uint32_t Size{};
        if (!R.ReadU32(Size) || !R.ReadBytes(Size, Item.Image) || !ParseAssetHeader(Item.Image, Item.Header, Size))
            return false;
    }
    const auto Id = BundleIdentity(Recipe, Candidates);
    if (R.Remaining() || !std::all_of(Candidates.begin(), Candidates.end(),
        [Id](const auto& Item) { return Item.Header.SourceHash64 == Id; })) { return false; }
    Items.swap(Candidates);
    return true;
}

// Publish only complete candidates. Stage files and backups in the target
// directory, then replace companions before the primary mesh. As in ComputeBake,
// a failed rename restores prior files. This is not a multi-file crash journal.
bool PublishBundle(const std::vector<FBundleItem>& Items, const std::filesystem::path& MeshPath,
    bool Cached, std::vector<FCompiledAssetOutput>& Outputs, std::string& Error)
{
    namespace Fs = std::filesystem;
    const auto Stage = MeshPath.parent_path() / (".mesh-" +
        std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    std::error_code Ec;
    if (!Fs::create_directories(Stage, Ec))
    {
        Error = "Could not stage mesh bundle";
        return false;
    }
    struct FStage
    {
        const Fs::path& Path;
        bool Keep{};
        ~FStage() { if (!Keep) { std::error_code Ignored; Fs::remove_all(Path, Ignored); } }
    } Guard{Stage};
    struct FChange { Fs::path Incoming, Target, Backup; };
    std::vector<FChange> Changes;
    std::vector<FCompiledAssetOutput> Ready;
    std::size_t Animation = 0;
    std::size_t Primary = Items.size();
    for (const auto& Item : Items)
    {
        auto Path = MeshPath;
        const auto Type = Item.Header.AssetType;
        // Derive destinations from this invocation, never from cache strings.
        if (Type == EAssetType::Skeleton && Changes.empty()) Path.replace_extension(".skeleton.masset");
        else if (Type == EAssetType::AnimationClip && Primary < Changes.size())
            Path.replace_extension(".anim_" + std::to_string(Animation++) + ".masset");
        else if ((Type == EAssetType::StaticMesh || Type == EAssetType::SkeletalMesh) && Primary == Items.size())
            Primary = Changes.size();
        else { Error = "Unexpected mesh bundle member"; return false; }
        auto& Change = Changes.emplace_back(FChange{Stage / std::to_string(Changes.size()), Path, {}});
        if (!WritePhysicalFile(Change.Incoming, Item.Image, Error)) { return false; }
        const auto Status = Fs::symlink_status(Path, Ec);
        if (Status.type() != Fs::file_type::not_found)
        {
            if (Ec || !Fs::is_regular_file(Status)) { Error = "Invalid mesh bundle destination"; return false; }
            if (Path != MeshPath)
            {
                Change.Backup = Change.Incoming;
                Change.Backup += ".previous";
                if (!Fs::copy_file(Path, Change.Backup, Ec)) { Error = "Could not back up mesh companion"; return false; }
            }
        }
        auto& Out = Ready.emplace_back();
        Out.Guid = Item.Header.Guid;
        Out.AssetType = Type;
        Out.VirtualPath = Item.Header.VirtualPath;
        Out.OutputFilePath = Path;
        Out.OutputBytes = Item.Image.size();
        Out.bDdcStepAHit = Out.bDdcStepBHit = Cached;
    }
    if (Primary == Items.size()) { Error = "Missing primary mesh"; return false; }
    std::swap(Changes[Primary], Changes.back());
    for (std::size_t I = 0; I < Changes.size(); ++I)
    {
        Fs::rename(Changes[I].Incoming, Changes[I].Target, Ec);
        if (!Ec) { continue; }
        while (I)
        {
            const auto& C = Changes[--I];
            std::error_code Undo;
            if (C.Backup.empty()) Fs::remove(C.Target, Undo);
            else Fs::rename(C.Backup, C.Target, Undo);
            if (Undo) { Guard.Keep = true; }
        }
        Error = "Could not publish mesh bundle: " + Ec.message();
        if (Guard.Keep) Error += ". Rollback incomplete. Backups preserved at " + PathToUtf8(Stage);
        return false;
    }
    Outputs.swap(Ready);
    return true;
}

} // namespace

bool CompileMeshOrRigAsset(const std::filesystem::path& SourcePath,
    const std::vector<std::byte>& SourceBytes,
    const FAssetMetaSettings& Meta,
    const std::filesystem::path& RelativeSourcePath,
    const std::filesystem::path& OutputRoot,
    const FCompileOptions& Options,
    std::vector<FCompiledAssetOutput>& OutOutputs,
    std::string& OutError)
{
    const std::uint64_t SourceHash = ComputeAssetHash64(SourceBytes.data(), SourceBytes.size());

    std::filesystem::path RelMeshOut = RelativeSourcePath;
    RelMeshOut.replace_extension(".masset");
    const std::filesystem::path AbsMeshOut = OutputRoot / RelMeshOut;
    const std::string MeshVirtualPath = BuildVirtualPath(Options.VirtualRoot, RelMeshOut);

    // DDC key for primary + companion assets
    std::uint64_t KeyB = HashCombine64(KAssetCompilerVersion, SourceHash);
    KeyB = HashCombine64(KeyB, KMeshSchemaVersion);
    KeyB = HashCombine64(KeyB, Meta.DefaultMaterials.size());
    for (const auto& Id : Meta.DefaultMaterials)
    {
        KeyB = HashCombine64(KeyB, Id.High);
        KeyB = HashCombine64(KeyB, Id.Low);
    }
    KeyB = HashCombine64(KeyB, static_cast<std::uint64_t>(Meta.Compression));
    KeyB = HashCombine64(KeyB, Meta.bGenerateLods ? 1u : 0u);
    KeyB = HashCombine64(KeyB, Meta.LodCount);
    KeyB = HashCombine64(KeyB, Meta.bGenerateMeshlets ? 1u : 0u);
    KeyB = HashCombine64(KeyB, Meta.bFlipUVs ? 1u : 0u);
    std::uint32_t ScaleBits = 0;
    std::memcpy(&ScaleBits, &Meta.ScaleFactor, sizeof(ScaleBits));
    KeyB = HashCombine64(KeyB, ScaleBits);
    KeyB = HashCombine64(KeyB, Meta.Guid.High);
    KeyB = HashCombine64(KeyB, Meta.Guid.Low);
    KeyB = HashString64(KeyB, MeshVirtualPath);
    KeyB = HashCombine64(KeyB, Meta.ExtraDependencies.size());
    for (const auto& Id : Meta.ExtraDependencies)
    {
        KeyB = HashCombine64(KeyB, Id.High);
        KeyB = HashCombine64(KeyB, Id.Low);
    }
    const auto Recipe = HashString64(KeyB, "mesh bundle v5 / static nodes, rig units, group identity");

    const auto SourceName = PathToUtf8(SourcePath);
    std::vector<FBundleItem> ProducedBundle;
    // Local dependency resolution varies across source trees.
    if (!Options.DdcDirectory.empty())
    {
        KeyB = HashString64(Recipe, PathToUtf8(std::filesystem::absolute(SourcePath)));
        std::vector<std::byte> CachedBundle;
        if (DdcLoad(Options.DdcDirectory, "MeshStepB", KeyB, CachedBundle)
            && RestoreBundle(CachedBundle, KeyB, Recipe, ProducedBundle))
        {
            return PublishBundle(ProducedBundle, AbsMeshOut, true, OutOutputs, OutError);
        }
    }

    // Parse DCC scene via Assimp (read from physical file so external .bin/.mtl buffers resolve!)
    Assimp::Importer Importer;
    FMeshSourceIO* SourceIO = nullptr;
    if (!Options.DdcDirectory.empty())
    {
        SourceIO = new FMeshSourceIO(SourceName);
        Importer.SetIOHandler(SourceIO); // Importer owns the handler until destruction.
    }
    unsigned int Flags = aiProcess_Triangulate
        | aiProcess_GenSmoothNormals
        | aiProcess_CalcTangentSpace
        | aiProcess_LimitBoneWeights
        | aiProcess_JoinIdenticalVertices
        | aiProcess_SortByPType
        | aiProcess_ValidateDataStructure;
    if (Meta.bFlipUVs)
    {
        Flags |= aiProcess_FlipUVs;
    }

    const aiScene* Scene = Importer.ReadFile(SourceName, Flags);
    if (Scene == nullptr || Scene->mRootNode == nullptr || Scene->mNumMeshes == 0u)
    {
        OutError = std::string("Assimp failed to import ") + PathToUtf8(SourcePath) + ": "
            + Importer.GetErrorString();
        return false;
    }

    if (!Scene->mNumMaterials || Scene->mNumMaterials > KMaxMeshMaterialSlots
        || Meta.DefaultMaterials.size() > Scene->mNumMaterials)
    {
        OutError = "Invalid mesh material count or defaultMaterials refers to a missing slot";
        return false;
    }

    // Determine whether scene carries skinning bones
    std::unordered_map<std::string, aiMatrix4x4> OffsetByBoneName;
    for (unsigned M = 0; M < Scene->mNumMeshes; ++M)
    {
        const aiMesh* Mesh = Scene->mMeshes[M];
        for (unsigned B = 0; B < Mesh->mNumBones; ++B)
        {
            const aiBone* Bone = Mesh->mBones[B];
            OffsetByBoneName[Bone->mName.C_Str()] = Bone->mOffsetMatrix;
        }
    }
    const bool bHasSkeleton = !OffsetByBoneName.empty() || Scene->mNumAnimations > 0u;

    // 1. Optional Skeleton companion asset
    const float Scale = Meta.ScaleFactor;
    FSkeletonAssetData SkeletonData{};
    std::unordered_map<std::string, std::int32_t> BoneNameToIdx;
    FAssetGuid SkeletonGuid{};
    if (bHasSkeleton)
    {
        CollectNodeHierarchy(Scene->mRootNode, -1, OffsetByBoneName, SkeletonData, BoneNameToIdx);
        // Change units in both spaces. For uniform S, S * M * inverse(S)
        // scales only the translation of an affine matrix. Keep bone axes,
        // local scale and rotation in sync with the animation tracks.
        if (Scale != 1.f)
        {
            for (auto& Bone : SkeletonData.Bones)
            {
                for (unsigned Axis = 0; Axis < 3; ++Axis)
                {
                    Bone.LocalRestPos[Axis] *= Scale;
                    Bone.InverseBindMat[12 + Axis] *= Scale;
                    if (!std::isfinite(Bone.LocalRestPos[Axis]) || !std::isfinite(Bone.InverseBindMat[12 + Axis]))
                    {
                        OutError = "Non-finite skeleton translation after unit conversion: " + Bone.Name;
                        return false;
                    }
                }
            }
        }

        std::filesystem::path RelSkel = RelativeSourcePath;
        RelSkel.replace_extension(".skeleton.masset");
        const std::string SkelVirt = BuildVirtualPath(Options.VirtualRoot, RelSkel);
        SkeletonGuid = FAssetGuid::FromPath(SkelVirt, 0x534B454Cull);

        std::vector<std::byte> SkelBytes;
        SerializeSkeletonData(SkeletonData, SkelBytes);
        std::vector<FAssetChunkWriteInput> SkelChunks;
        SkelChunks.push_back(MakeChunkInput(EAssetChunkKind::Skeleton, 0u, SkelBytes, Meta.Compression));

        FAssetHeader SkelHdr{};
        SkelHdr.AssetType      = EAssetType::Skeleton;
        SkelHdr.TargetPlatform = EAssetTargetPlatform::Neutral;
        SkelHdr.SchemaVersion  = 1u;
        SkelHdr.Guid           = SkeletonGuid;
        SkelHdr.VirtualPath    = SkelVirt;
        SkelHdr.TypeTag        = "Skeleton";

        ProducedBundle.push_back({std::move(SkelHdr), std::move(SkelChunks)});
    }

    // 2. Material slot table
    FMeshAssetMeta MeshMeta{};
    MeshMeta.bIsSkinned   = !OffsetByBoneName.empty();
    MeshMeta.SkeletonGuid = SkeletonGuid;
    MeshMeta.MaterialSlots.resize(Scene->mNumMaterials);
    for (unsigned I = 0; I < Scene->mNumMaterials; ++I)
    {
        aiString Name;
        if (Scene->mMaterials[I]->Get(AI_MATKEY_NAME, Name) == AI_SUCCESS && Name.length > 0u)
        {
            MeshMeta.MaterialSlots[I].Name = Name.C_Str();
        }
        else
        {
            MeshMeta.MaterialSlots[I].Name = "Material_" + std::to_string(I);
        }
        if (I < Meta.DefaultMaterials.size()) { MeshMeta.MaterialSlots[I].DefaultMaterial = Meta.DefaultMaterials[I]; }
    }

    // 3. Build LOD0 + generated LOD1..N + Meshlets
    std::vector<FAssetChunkWriteInput> MeshChunks;
    const bool Built = MeshMeta.bIsSkinned
        ? BuildMeshLods<FSkinnedMeshLodPayload>(*Scene, Meta, BoneNameToIdx, MeshMeta, MeshChunks, OutError)
        : BuildMeshLods<FStaticMeshLodPayload>(*Scene, Meta, BoneNameToIdx, MeshMeta, MeshChunks, OutError);
    if (!Built) { return false; }

    // Write primary Mesh `.masset`
    std::vector<std::byte> MeshMetaBytes;
    if (!SerializeMeshMeta(MeshMeta, MeshMetaBytes))
    {
        OutError = "Invalid mesh LOD or material slot metadata";
        return false;
    }
    std::vector<FAssetChunkWriteInput> AllMeshChunks;
    AllMeshChunks.reserve(1u + MeshChunks.size());
    AllMeshChunks.push_back(MakeChunkInput(EAssetChunkKind::Metadata, 0u, MeshMetaBytes, Meta.Compression));
    for (auto& C : MeshChunks) { AllMeshChunks.push_back(std::move(C)); }

    FAssetHeader MeshHdr{};
    MeshHdr.AssetType      = MeshMeta.bIsSkinned ? EAssetType::SkeletalMesh : EAssetType::StaticMesh;
    MeshHdr.TargetPlatform = EAssetTargetPlatform::Neutral;
    MeshHdr.SchemaVersion  = KMeshSchemaVersion;
    MeshHdr.Guid           = Meta.Guid;
    MeshHdr.VirtualPath    = MeshVirtualPath;
    MeshHdr.TypeTag        = MeshMeta.bIsSkinned ? "SkeletalMesh" : "StaticMesh";
    MeshHdr.Dependencies   = Meta.ExtraDependencies;
    std::unordered_set<FAssetGuid, FAssetGuidHasher> Dependencies(
        MeshHdr.Dependencies.begin(), MeshHdr.Dependencies.end());
    const auto AddDependency = [&](FAssetGuid Id)
    {
        if (Id.IsValid() && Dependencies.insert(Id).second) { MeshHdr.Dependencies.push_back(Id); }
    };
    AddDependency(SkeletonGuid);
    for (const auto& Slot : MeshMeta.MaterialSlots) { AddDependency(Slot.DefaultMaterial); }

    ProducedBundle.push_back({std::move(MeshHdr), std::move(AllMeshChunks)});

    // 4. Optional AnimationClip companion assets
    for (unsigned A = 0; A < Scene->mNumAnimations; ++A)
    {
        const aiAnimation* Anim = Scene->mAnimations[A];
        const float Tps = (Anim->mTicksPerSecond > 1e-4)
            ? static_cast<float>(Anim->mTicksPerSecond) : 30.0f;
        const float DurationSec = static_cast<float>(Anim->mDuration) / Tps;

        FAnimationClipMeta AnimMeta{};
        AnimMeta.ClipName        = (Anim->mName.length > 0u) ? Anim->mName.C_Str() : ("Anim_" + std::to_string(A));
        AnimMeta.DurationSeconds = DurationSec;
        AnimMeta.TicksPerSecond  = Tps;
        AnimMeta.ChannelCount    = Anim->mNumChannels;
        AnimMeta.SkeletonGuid    = SkeletonGuid;

        FAnimationClipTrackPayload Tracks{};
        Tracks.Channels.reserve(Anim->mNumChannels);
        for (unsigned C = 0; C < Anim->mNumChannels; ++C)
        {
            const aiNodeAnim* Ch = Anim->mChannels[C];
            FAnimationChannelData Dst{};
            Dst.BoneName = Ch->mNodeName.C_Str();
            if (const auto It = BoneNameToIdx.find(Dst.BoneName); It != BoneNameToIdx.end())
            {
                Dst.BoneIndex = It->second;
            }
            Dst.PositionKeys.reserve(Ch->mNumPositionKeys);
            for (unsigned K = 0; K < Ch->mNumPositionKeys; ++K)
            {
                const aiVectorKey& Src = Ch->mPositionKeys[K];
                Dst.PositionKeys.push_back({
                    static_cast<float>(Src.mTime) / Tps,
                    { Src.mValue.x * Scale, Src.mValue.y * Scale, Src.mValue.z * Scale }
                });
            }
            Dst.RotationKeys.reserve(Ch->mNumRotationKeys);
            for (unsigned K = 0; K < Ch->mNumRotationKeys; ++K)
            {
                const aiQuatKey& Src = Ch->mRotationKeys[K];
                Dst.RotationKeys.push_back({
                    static_cast<float>(Src.mTime) / Tps,
                    { Src.mValue.x, Src.mValue.y, Src.mValue.z, Src.mValue.w }
                });
            }
            Dst.ScaleKeys.reserve(Ch->mNumScalingKeys);
            for (unsigned K = 0; K < Ch->mNumScalingKeys; ++K)
            {
                const aiVectorKey& Src = Ch->mScalingKeys[K];
                Dst.ScaleKeys.push_back({
                    static_cast<float>(Src.mTime) / Tps,
                    { Src.mValue.x, Src.mValue.y, Src.mValue.z }
                });
            }
            Tracks.Channels.push_back(std::move(Dst));
        }

        std::filesystem::path RelAnim = RelativeSourcePath;
        RelAnim.replace_extension(".anim_" + std::to_string(A) + ".masset");
        const std::string AnimVirt = BuildVirtualPath(Options.VirtualRoot, RelAnim);
        const FAssetGuid  AnimGuid = FAssetGuid::FromPath(AnimVirt, 0x414E494Dull + A);

        std::vector<std::byte> AnimMetaBytes, AnimTrackBytes;
        SerializeAnimationMeta(AnimMeta, AnimMetaBytes);
        SerializeAnimationTracks(Tracks, AnimTrackBytes);

        std::vector<FAssetChunkWriteInput> AnimChunks;
        AnimChunks.push_back(MakeChunkInput(EAssetChunkKind::Metadata, 0u, AnimMetaBytes, Meta.Compression));
        AnimChunks.push_back(MakeChunkInput(EAssetChunkKind::AnimTrack, 0u, AnimTrackBytes, Meta.Compression));

        FAssetHeader AnimHdr{};
        AnimHdr.AssetType      = EAssetType::AnimationClip;
        AnimHdr.TargetPlatform = EAssetTargetPlatform::Neutral;
        AnimHdr.SchemaVersion  = 1u;
        AnimHdr.Guid           = AnimGuid;
        AnimHdr.VirtualPath    = AnimVirt;
        AnimHdr.TypeTag        = "AnimationClip";
        if (SkeletonGuid.IsValid())
        {
            AnimHdr.Dependencies.push_back(SkeletonGuid);
        }

        ProducedBundle.push_back({std::move(AnimHdr), std::move(AnimChunks)});
    }

    const auto Identity = BundleIdentity(Recipe, ProducedBundle);
    for (auto& Item : ProducedBundle)
    {
        Item.Header.SourceHash64 = Identity;
        if (!BuildAssetFileImage(Item.Header, Item.Chunks, Item.Encoded))
        {
            OutError = "Could not encode mesh bundle member " + Item.Header.VirtualPath;
            return false;
        }
        Item.Chunks.clear();
        Item.Image = Item.Encoded;
    }
    if (!PublishBundle(ProducedBundle, AbsMeshOut, false, OutOutputs, OutError)) { return false; }

    // Store bundle in Step B DDC
    if (SourceIO && ProducedBundle.size() <= 256u)
    {
        std::vector<std::byte> BundleBytes;
        FAssetBinaryWriter W(BundleBytes);
        if (!SourceIO->WriteInputs(W)) { return true; }
        W.WriteU32(static_cast<std::uint32_t>(ProducedBundle.size()));
        for (const FBundleItem& Item : ProducedBundle)
        {
            if (Item.Image.size() > std::numeric_limits<std::uint32_t>::max()) { return true; }
            W.WritePodArray<std::byte>(Item.Image);
        }
        W.WriteU64(HashCombine64(KeyB, ComputeAssetHash64(BundleBytes.data(), BundleBytes.size())));
        DdcStore(Options.DdcDirectory, "MeshStepB", KeyB, BundleBytes);
    }

    return true;
}

} // namespace Maho::AssetCompiler::Detail
