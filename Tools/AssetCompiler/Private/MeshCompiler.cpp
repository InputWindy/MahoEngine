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

#include <assimp/Importer.hpp>
#include <assimp/postprocess.h>
#include <assimp/scene.h>
#include <meshoptimizer.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <unordered_map>
#include <vector>

namespace Maho::AssetCompiler::Detail
{

namespace
{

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
void OptimizeVertexIndexBuffers(std::vector<TVertex>& Vertices, std::vector<std::uint32_t>& Indices)
{
    if (Vertices.empty() || Indices.size() < 3u) { return; }

    // 1. Weld identical vertices via meshoptimizer remap
    std::vector<std::uint32_t> Remap(Indices.size());
    const std::size_t UniqueVertices = meshopt_generateVertexRemap(
        Remap.data(), Indices.data(), Indices.size(),
        Vertices.data(), Vertices.size(), sizeof(TVertex));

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
    const std::size_t FinalVerts = meshopt_optimizeVertexFetch(
        NewVertices.data(), NewIndices.data(), NewIndices.size(),
        NewVertices.data(), UniqueVertices, sizeof(TVertex));
    NewVertices.resize(FinalVerts);

    Vertices = std::move(NewVertices);
    Indices  = std::move(NewIndices);
}

template <typename TVertex>
[[nodiscard]] FMeshletPayload BuildMeshletsForLod(const std::vector<TVertex>& Vertices,
    const std::vector<std::uint32_t>& Indices)
{
    FMeshletPayload Out{};
    if (Vertices.empty() || Indices.size() < 3u) { return Out; }

    static constexpr std::size_t KMaxVerts = 64u;
    static constexpr std::size_t KMaxTris  = 124u;
    static constexpr float       KConeWeight = 0.0f;

    const std::size_t MaxMeshlets = meshopt_buildMeshletsBound(Indices.size(), KMaxVerts, KMaxTris);
    std::vector<meshopt_Meshlet> RawMeshlets(MaxMeshlets);
    Out.MeshletVertices.resize(MaxMeshlets * KMaxVerts);
    Out.MeshletTriangles.resize(MaxMeshlets * KMaxTris * 3u);

    const std::size_t Count = meshopt_buildMeshlets(
        RawMeshlets.data(), Out.MeshletVertices.data(), Out.MeshletTriangles.data(),
        Indices.data(), Indices.size(),
        &Vertices[0].Position[0], Vertices.size(), sizeof(TVertex),
        KMaxVerts, KMaxTris, KConeWeight);

    if (Count == 0u)
    {
        Out.MeshletVertices.clear();
        Out.MeshletTriangles.clear();
        return Out;
    }

    const meshopt_Meshlet& Last = RawMeshlets[Count - 1u];
    Out.MeshletVertices.resize(Last.vertex_offset + Last.vertex_count);
    Out.MeshletTriangles.resize(Last.triangle_offset + ((Last.triangle_count * 3u + 3u) & ~3u));
    Out.Meshlets.resize(Count);

    for (std::size_t I = 0; I < Count; ++I)
    {
        const meshopt_Meshlet& M = RawMeshlets[I];
        const meshopt_Bounds Bounds = meshopt_computeMeshletBounds(
            &Out.MeshletVertices[M.vertex_offset],
            &Out.MeshletTriangles[M.triangle_offset],
            M.triangle_count,
            &Vertices[0].Position[0], Vertices.size(), sizeof(TVertex));

        FMeshletDesc& Dst   = Out.Meshlets[I];
        Dst.VertexOffset    = M.vertex_offset;
        Dst.TriangleOffset  = M.triangle_offset;
        Dst.VertexCount     = M.vertex_count;
        Dst.TriangleCount   = M.triangle_count;
        Dst.Center[0]       = Bounds.center[0];
        Dst.Center[1]       = Bounds.center[1];
        Dst.Center[2]       = Bounds.center[2];
        Dst.Radius          = Bounds.radius;
    }
    return Out;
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

    // Check bundle DDC cache (stores count + (relPath, type, guid, fileBytes) records)
    {
        std::vector<std::byte> CachedBundle;
        if (DdcLoad(Options.DdcDirectory, "MeshStepB", KeyB, CachedBundle))
        {
            FAssetBinaryReader R(CachedBundle);
            std::uint32_t Count = 0;
            bool bValid = R.ReadU32(Count) && Count > 0u && Count <= 256u;
            std::vector<FCompiledAssetOutput> Restored;
            for (std::uint32_t I = 0; bValid && I < Count; ++I)
            {
                std::string RelStr, VirtStr;
                std::uint16_t TypeU16 = 0;
                FAssetGuid Guid{};
                std::vector<std::byte> FileBytes;
                if (!R.ReadString(RelStr) || !R.ReadString(VirtStr) || !R.ReadU16(TypeU16)
                    || !R.ReadGuid(Guid) || !R.ReadPodArray<std::byte>(FileBytes))
                {
                    bValid = false;
                    break;
                }
                const std::filesystem::path OutPath = OutputRoot / Utf8ToPath(RelStr);
                if (!WritePhysicalFile(OutPath, FileBytes, OutError)) { return false; }
                FCompiledAssetOutput Out{};
                Out.Guid           = Guid;
                Out.AssetType      = static_cast<EAssetType>(TypeU16);
                Out.VirtualPath    = VirtStr;
                Out.OutputFilePath = OutPath;
                Out.OutputBytes    = FileBytes.size();
                Out.bDdcStepAHit   = true;
                Out.bDdcStepBHit   = true;
                Restored.push_back(std::move(Out));
            }
            if (bValid)
            {
                for (auto& Item : Restored) { OutOutputs.push_back(std::move(Item)); }
                return true;
            }
        }
    }

    // Parse DCC scene via Assimp (read from physical file so external .bin/.mtl buffers resolve!)
    Assimp::Importer Importer;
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

    const aiScene* Scene = Importer.ReadFile(PathToUtf8(SourcePath), Flags);
    if (Scene == nullptr || Scene->mRootNode == nullptr || Scene->mNumMeshes == 0u)
    {
        OutError = std::string("Assimp failed to import ") + PathToUtf8(SourcePath) + ": "
            + Importer.GetErrorString();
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

    struct FBundleItem
    {
        std::string            RelPath;
        std::string            VirtualPath;
        EAssetType             Type = EAssetType::StaticMesh;
        FAssetGuid             Guid{};
        std::vector<std::byte> FileBytes;
    };
    std::vector<FBundleItem> ProducedBundle;

    // 1. Optional Skeleton companion asset
    FSkeletonAssetData SkeletonData{};
    std::unordered_map<std::string, std::int32_t> BoneNameToIdx;
    FAssetGuid SkeletonGuid{};
    if (bHasSkeleton)
    {
        CollectNodeHierarchy(Scene->mRootNode, -1, OffsetByBoneName, SkeletonData, BoneNameToIdx);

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
        SkelHdr.SourceHash64   = SourceHash;
        SkelHdr.VirtualPath    = SkelVirt;
        SkelHdr.TypeTag        = "Skeleton";

        std::vector<std::byte> SkelFile;
        if (!BuildAssetFileImage(SkelHdr, SkelChunks, SkelFile))
        {
            OutError = "BuildAssetFileImage failed for Skeleton";
            return false;
        }
        const std::filesystem::path AbsSkel = OutputRoot / RelSkel;
        if (!WritePhysicalFile(AbsSkel, SkelFile, OutError)) { return false; }

        ProducedBundle.push_back({ PathToUtf8(RelSkel), SkelVirt, EAssetType::Skeleton, SkeletonGuid, SkelFile });

        FCompiledAssetOutput Out{};
        Out.Guid           = SkeletonGuid;
        Out.AssetType      = EAssetType::Skeleton;
        Out.VirtualPath    = SkelVirt;
        Out.OutputFilePath = AbsSkel;
        Out.OutputBytes    = SkelFile.size();
        OutOutputs.push_back(std::move(Out));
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
            MeshMeta.MaterialSlots[I] = Name.C_Str();
        }
        else
        {
            MeshMeta.MaterialSlots[I] = "Material_" + std::to_string(I);
        }
    }

    // 3. Build LOD0 + generated LOD1..N + Meshlets
    std::vector<FAssetChunkWriteInput> MeshChunks;
    const float Scale = Meta.ScaleFactor;
    const std::uint32_t TargetLodCount = Meta.bGenerateLods ? std::clamp(Meta.LodCount, 1u, 4u) : 1u;

    if (!MeshMeta.bIsSkinned)
    {
        FStaticMeshLodPayload Lod0{};
        std::vector<FMeshSubmeshDesc> Submeshes;

        for (unsigned M = 0; M < Scene->mNumMeshes; ++M)
        {
            const aiMesh* Mesh = Scene->mMeshes[M];
            const std::uint32_t BaseVertex = static_cast<std::uint32_t>(Lod0.Vertices.size());
            const std::uint32_t BaseIndex  = static_cast<std::uint32_t>(Lod0.Indices.size());

            Lod0.Vertices.reserve(Lod0.Vertices.size() + Mesh->mNumVertices);
            for (unsigned V = 0; V < Mesh->mNumVertices; ++V)
            {
                FStaticMeshVertex Vert{};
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
                Lod0.Vertices.push_back(Vert);
            }

            for (unsigned F = 0; F < Mesh->mNumFaces; ++F)
            {
                const aiFace& Face = Mesh->mFaces[F];
                if (Face.mNumIndices == 3u)
                {
                    Lod0.Indices.push_back(BaseVertex + Face.mIndices[0]);
                    Lod0.Indices.push_back(BaseVertex + Face.mIndices[1]);
                    Lod0.Indices.push_back(BaseVertex + Face.mIndices[2]);
                }
            }

            FMeshSubmeshDesc Sub{};
            Sub.IndexOffset  = BaseIndex;
            Sub.IndexCount   = static_cast<std::uint32_t>(Lod0.Indices.size()) - BaseIndex;
            Sub.MaterialSlot = Mesh->mMaterialIndex;
            if (Mesh->mMaterialIndex < MeshMeta.MaterialSlots.size())
            {
                Sub.MaterialName = MeshMeta.MaterialSlots[Mesh->mMaterialIndex];
            }
            if (Sub.IndexCount > 0u) { Submeshes.push_back(std::move(Sub)); }
        }

        if (Submeshes.size() == 1u)
        {
            OptimizeVertexIndexBuffers(Lod0.Vertices, Lod0.Indices);
            Submeshes[0].IndexOffset = 0u;
            Submeshes[0].IndexCount  = static_cast<std::uint32_t>(Lod0.Indices.size());
        }
        ComputeMeshBounds(Lod0.Vertices, MeshMeta);

        static constexpr float KLodRatios[4]      = { 1.0f, 0.5f, 0.25f, 0.125f };
        static constexpr float KLodScreenHints[4] = { 1.0f, 0.45f, 0.20f, 0.08f };

        for (std::uint32_t LodIdx = 0; LodIdx < TargetLodCount; ++LodIdx)
        {
            FStaticMeshLodPayload LodData{};
            std::vector<FMeshSubmeshDesc> LodSubs;

            if (LodIdx == 0u)
            {
                LodData = Lod0;
                LodSubs = Submeshes;
            }
            else
            {
                const std::size_t TargetIndices = std::max<std::size_t>(
                    3u, (static_cast<std::size_t>(Lod0.Indices.size() * KLodRatios[LodIdx]) / 3u) * 3u);
                if (TargetIndices >= Lod0.Indices.size() || Lod0.Indices.size() < 12u)
                {
                    break;
                }
                std::vector<std::uint32_t> Simplified(Lod0.Indices.size());
                float ResultError = 0.0f;
                const std::size_t SimplifiedCount = meshopt_simplify(
                    Simplified.data(), Lod0.Indices.data(), Lod0.Indices.size(),
                    &Lod0.Vertices[0].Position[0], Lod0.Vertices.size(), sizeof(FStaticMeshVertex),
                    TargetIndices, 0.05f, 0u, &ResultError);
                if (SimplifiedCount < 3u || SimplifiedCount >= Lod0.Indices.size())
                {
                    break;
                }
                Simplified.resize(SimplifiedCount);
                LodData.Vertices = Lod0.Vertices;
                LodData.Indices  = std::move(Simplified);
                OptimizeVertexIndexBuffers(LodData.Vertices, LodData.Indices);

                FMeshSubmeshDesc Sub{};
                Sub.IndexOffset  = 0u;
                Sub.IndexCount   = static_cast<std::uint32_t>(LodData.Indices.size());
                Sub.MaterialSlot = 0u;
                Sub.MaterialName = MeshMeta.MaterialSlots.empty() ? "Default" : MeshMeta.MaterialSlots[0];
                LodSubs.push_back(std::move(Sub));
            }

            std::vector<std::byte> LodBytes;
            SerializeStaticMeshLod(LodData, LodBytes);
            MeshChunks.push_back(MakeChunkInput(EAssetChunkKind::MeshLod,
                static_cast<std::uint16_t>(LodIdx), LodBytes, Meta.Compression));

            std::uint32_t MeshletCount = 0;
            if (Meta.bGenerateMeshlets)
            {
                FMeshletPayload Meshlets = BuildMeshletsForLod(LodData.Vertices, LodData.Indices);
                MeshletCount = static_cast<std::uint32_t>(Meshlets.Meshlets.size());
                if (MeshletCount > 0u)
                {
                    std::vector<std::byte> MBytes;
                    SerializeMeshlets(Meshlets, MBytes);
                    MeshChunks.push_back(MakeChunkInput(EAssetChunkKind::Meshlets,
                        static_cast<std::uint16_t>(LodIdx), MBytes, Meta.Compression));
                }
            }

            FMeshLodDesc LDesc{};
            LDesc.LodIndex       = LodIdx;
            LDesc.VertexCount    = static_cast<std::uint32_t>(LodData.Vertices.size());
            LDesc.IndexCount     = static_cast<std::uint32_t>(LodData.Indices.size());
            LDesc.MeshletCount   = MeshletCount;
            LDesc.ScreenSizeHint = KLodScreenHints[LodIdx];
            LDesc.Submeshes      = std::move(LodSubs);
            MeshMeta.Lods.push_back(std::move(LDesc));
        }
    }
    else
    {
        FSkinnedMeshLodPayload Lod0{};
        std::vector<FMeshSubmeshDesc> Submeshes;

        for (unsigned M = 0; M < Scene->mNumMeshes; ++M)
        {
            const aiMesh* Mesh = Scene->mMeshes[M];
            const std::uint32_t BaseVertex = static_cast<std::uint32_t>(Lod0.Vertices.size());
            const std::uint32_t BaseIndex  = static_cast<std::uint32_t>(Lod0.Indices.size());

            std::vector<FWeightAccum> Weights(Mesh->mNumVertices);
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

            Lod0.Vertices.reserve(Lod0.Vertices.size() + Mesh->mNumVertices);
            for (unsigned V = 0; V < Mesh->mNumVertices; ++V)
            {
                FSkinnedMeshVertex Vert{};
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
                    Vert.Tangent[3] = 1.0f;
                }
                if (Mesh->HasTextureCoords(0))
                {
                    Vert.UV0[0] = Mesh->mTextureCoords[0][V].x;
                    Vert.UV0[1] = Mesh->mTextureCoords[0][V].y;
                }
                Weights[V].Pack(Vert.BoneIndices, Vert.BoneWeights);
                Lod0.Vertices.push_back(Vert);
            }

            for (unsigned F = 0; F < Mesh->mNumFaces; ++F)
            {
                const aiFace& Face = Mesh->mFaces[F];
                if (Face.mNumIndices == 3u)
                {
                    Lod0.Indices.push_back(BaseVertex + Face.mIndices[0]);
                    Lod0.Indices.push_back(BaseVertex + Face.mIndices[1]);
                    Lod0.Indices.push_back(BaseVertex + Face.mIndices[2]);
                }
            }

            FMeshSubmeshDesc Sub{};
            Sub.IndexOffset  = BaseIndex;
            Sub.IndexCount   = static_cast<std::uint32_t>(Lod0.Indices.size()) - BaseIndex;
            Sub.MaterialSlot = Mesh->mMaterialIndex;
            if (Mesh->mMaterialIndex < MeshMeta.MaterialSlots.size())
            {
                Sub.MaterialName = MeshMeta.MaterialSlots[Mesh->mMaterialIndex];
            }
            if (Sub.IndexCount > 0u) { Submeshes.push_back(std::move(Sub)); }
        }

        if (Submeshes.size() == 1u)
        {
            OptimizeVertexIndexBuffers(Lod0.Vertices, Lod0.Indices);
            Submeshes[0].IndexOffset = 0u;
            Submeshes[0].IndexCount  = static_cast<std::uint32_t>(Lod0.Indices.size());
        }
        ComputeMeshBounds(Lod0.Vertices, MeshMeta);

        std::vector<std::byte> LodBytes;
        SerializeSkinnedMeshLod(Lod0, LodBytes);
        MeshChunks.push_back(MakeChunkInput(EAssetChunkKind::MeshLod, 0u, LodBytes, Meta.Compression));

        std::uint32_t MeshletCount = 0;
        if (Meta.bGenerateMeshlets)
        {
            FMeshletPayload Meshlets = BuildMeshletsForLod(Lod0.Vertices, Lod0.Indices);
            MeshletCount = static_cast<std::uint32_t>(Meshlets.Meshlets.size());
            if (MeshletCount > 0u)
            {
                std::vector<std::byte> MBytes;
                SerializeMeshlets(Meshlets, MBytes);
                MeshChunks.push_back(MakeChunkInput(EAssetChunkKind::Meshlets, 0u, MBytes, Meta.Compression));
            }
        }

        FMeshLodDesc LDesc{};
        LDesc.LodIndex       = 0u;
        LDesc.VertexCount    = static_cast<std::uint32_t>(Lod0.Vertices.size());
        LDesc.IndexCount     = static_cast<std::uint32_t>(Lod0.Indices.size());
        LDesc.MeshletCount   = MeshletCount;
        LDesc.ScreenSizeHint = 1.0f;
        LDesc.Submeshes      = std::move(Submeshes);
        MeshMeta.Lods.push_back(std::move(LDesc));
    }

    // Write primary Mesh `.masset`
    std::vector<std::byte> MeshMetaBytes;
    SerializeMeshMeta(MeshMeta, MeshMetaBytes);
    std::vector<FAssetChunkWriteInput> AllMeshChunks;
    AllMeshChunks.reserve(1u + MeshChunks.size());
    AllMeshChunks.push_back(MakeChunkInput(EAssetChunkKind::Metadata, 0u, MeshMetaBytes, Meta.Compression));
    for (auto& C : MeshChunks) { AllMeshChunks.push_back(std::move(C)); }

    FAssetHeader MeshHdr{};
    MeshHdr.AssetType      = MeshMeta.bIsSkinned ? EAssetType::SkeletalMesh : EAssetType::StaticMesh;
    MeshHdr.TargetPlatform = EAssetTargetPlatform::Neutral;
    MeshHdr.SchemaVersion  = 1u;
    MeshHdr.Guid           = Meta.Guid;
    MeshHdr.SourceHash64   = SourceHash;
    MeshHdr.VirtualPath    = MeshVirtualPath;
    MeshHdr.TypeTag        = MeshMeta.bIsSkinned ? "SkeletalMesh" : "StaticMesh";
    MeshHdr.Dependencies   = Meta.ExtraDependencies;
    if (SkeletonGuid.IsValid())
    {
        MeshHdr.Dependencies.push_back(SkeletonGuid);
    }

    std::vector<std::byte> MeshFile;
    if (!BuildAssetFileImage(MeshHdr, AllMeshChunks, MeshFile))
    {
        OutError = "BuildAssetFileImage failed for Mesh";
        return false;
    }
    if (!WritePhysicalFile(AbsMeshOut, MeshFile, OutError)) { return false; }

    ProducedBundle.push_back({ PathToUtf8(RelMeshOut), MeshVirtualPath, MeshHdr.AssetType, Meta.Guid, MeshFile });
    {
        FCompiledAssetOutput Out{};
        Out.Guid           = Meta.Guid;
        Out.AssetType      = MeshHdr.AssetType;
        Out.VirtualPath    = MeshVirtualPath;
        Out.OutputFilePath = AbsMeshOut;
        Out.OutputBytes    = MeshFile.size();
        OutOutputs.push_back(std::move(Out));
    }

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
        AnimHdr.SourceHash64   = SourceHash;
        AnimHdr.VirtualPath    = AnimVirt;
        AnimHdr.TypeTag        = "AnimationClip";
        if (SkeletonGuid.IsValid())
        {
            AnimHdr.Dependencies.push_back(SkeletonGuid);
        }

        std::vector<std::byte> AnimFile;
        if (!BuildAssetFileImage(AnimHdr, AnimChunks, AnimFile))
        {
            OutError = "BuildAssetFileImage failed for AnimationClip";
            return false;
        }
        const std::filesystem::path AbsAnim = OutputRoot / RelAnim;
        if (!WritePhysicalFile(AbsAnim, AnimFile, OutError)) { return false; }

        ProducedBundle.push_back({ PathToUtf8(RelAnim), AnimVirt, EAssetType::AnimationClip, AnimGuid, AnimFile });

        FCompiledAssetOutput Out{};
        Out.Guid           = AnimGuid;
        Out.AssetType      = EAssetType::AnimationClip;
        Out.VirtualPath    = AnimVirt;
        Out.OutputFilePath = AbsAnim;
        Out.OutputBytes    = AnimFile.size();
        OutOutputs.push_back(std::move(Out));
    }

    // Store bundle in Step B DDC
    if (!Options.DdcDirectory.empty())
    {
        std::vector<std::byte> BundleBytes;
        FAssetBinaryWriter W(BundleBytes);
        W.WriteU32(static_cast<std::uint32_t>(ProducedBundle.size()));
        for (const FBundleItem& Item : ProducedBundle)
        {
            W.WriteString(Item.RelPath);
            W.WriteString(Item.VirtualPath);
            W.WriteU16(static_cast<std::uint16_t>(Item.Type));
            W.WriteGuid(Item.Guid);
            W.WritePodArray<std::byte>(Item.FileBytes);
        }
        DdcStore(Options.DdcDirectory, "MeshStepB", KeyB, BundleBytes);
    }

    return true;
}

} // namespace Maho::AssetCompiler::Detail
