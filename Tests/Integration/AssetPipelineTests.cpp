// Copyright (c) 2026 Maho Engine contributors.
/// @file
/// @brief Full End-to-End Integration Suite for Offline DCC -> `.masset` / `.mpak` AssetCompiler
///        and Runtime Dedicated-Thread (`AssetIO`) Async Streaming (`Plugins/Asset`).
///
/// Coverage:
///   1. Real DCC fixture generation (valid BMP/PNG-grade texture, multi-triangle OBJ static mesh,
///      rigged GLB 2.0 binary scene with skeleton + skin weights + animation keyframes, PCM WAV
///      audio clip, and UTF-8 JSON DataAsset).
///   2. Single-pass compilation (`CompileDirectory`) for Windows (BC7) AND Android (ASTC 4x4),
///      verifying internal two-level DDC:
///        - Second Windows run hits Step B DDC (`DdcStepBHit`);
///        - Cross-platform Android run reuses Step A DDC (`DdcStepAHit == true`, `DdcStepBHit == false`)
///          and produces real ASTC 4x4 hardware-compressed blocks.
///   3. `.mpak` packaging + runtime `VFS::MountPak` + header-only `ScanContentRoot` (asserts bytes
///      read during scan << total `.mpak` bulk size).
///   4. Dedicated `FThreadedServer("AssetIO")` thread verification:
///        - Custom `IAssetFactory::DecodeOnIOThread` runs strictly on a DIFFERENT thread id than
///          the main thread, while `FinalizeOnMainThread` & callbacks run on the main thread inside
///          `PumpCompleted()`.
///   5. Progressive chunk streaming (`bLoadAllChunks = false` -> `RequestChunkAsync`):
///        - Texture loads tail mip first, then streams Mip 0 asynchronously;
///        - Audio loads Page 0 first, then streams Page 1..N asynchronously;
///        - StaticMesh loads coarsest LOD first, then streams LOD 0 + Meshlets asynchronously.
///   6. SkeletalMesh + automatic Skeleton dependency loading + AnimationClip keyframe verification.
///   7. Corrupt chunk hash detection (graceful `Failed` state), cancellation (`CancelLoad`),
///      refcount + LRU `SetMemoryBudgetBytes` / `CollectGarbage` eviction.
///   8. A 3D SceneFeature with WorldPartition triggers AssetIO at cell materialization.
///      The world unload callback releases its FCellAssetStreamer handles.
///   9. Clean `FEngineBase` reverse-order shutdown (`RequestStop`/`PollStop` drains `AssetIO`).
///  10. Per-section material slots, default dependencies, DDC invalidation and meshlets across LODs.
#include <Asset/AssetFormat.h>
#include <Asset/IAsset.h>
#include <AssetCompiler/AssetCompiler.h>
#include <SceneFeature/AssetStreamingBridge.h>
#include <SceneFeature/SceneFeature.h>
#include <GameplayFramework/GameplayFramework.h>
#include <EntryPoint.h>
#include <Runtime/EngineBase.h>
#include <VFS/IVFS.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <future>
#include <iterator>
#include <limits>
#include <memory>
#include <string>
#include <thread>
#include <vector>

namespace
{

#define REQUIRE(cond)                                                                              \
    do                                                                                             \
    {                                                                                              \
        if (!(cond))                                                                               \
        {                                                                                          \
            std::fprintf(stderr, "AssetPipelineTests FAILED at %s:%d: %s\n",                       \
                __FILE__, __LINE__, #cond);                                                        \
            return 1;                                                                              \
        }                                                                                          \
    } while (0)

void AppendU16LE(std::vector<std::byte>& Buf, std::uint16_t V)
{
    Buf.push_back(static_cast<std::byte>(V & 0xFFu));
    Buf.push_back(static_cast<std::byte>((V >> 8u) & 0xFFu));
}

void AppendU32LE(std::vector<std::byte>& Buf, std::uint32_t V)
{
    for (unsigned S = 0; S < 32u; S += 8u)
    {
        Buf.push_back(static_cast<std::byte>((V >> S) & 0xFFu));
    }
}

void AppendF32LE(std::vector<std::byte>& Buf, float V)
{
    std::uint32_t Bits = 0;
    std::memcpy(&Bits, &V, sizeof(Bits));
    AppendU32LE(Buf, Bits);
}

bool WriteFile(const std::filesystem::path& Path, std::span<const std::byte> Data)
{
    std::error_code Ec;
    std::filesystem::create_directories(Path.parent_path(), Ec);
    std::ofstream F(Path, std::ios::binary | std::ios::trunc);
    if (!F.is_open()) { return false; }
    if (!Data.empty())
    {
        F.write(reinterpret_cast<const char*>(Data.data()), static_cast<std::streamsize>(Data.size()));
    }
    return F.good();
}

bool WriteTextFile(const std::filesystem::path& Path, std::string_view Text)
{
    return WriteFile(Path, std::span<const std::byte>(
        reinterpret_cast<const std::byte*>(Text.data()), Text.size()));
}

/// @brief Generates a valid uncompressed 24-bit TGA image (`W x H`, colorful checkerboard gradient).
bool GenerateTestTga(const std::filesystem::path& Path, std::uint16_t W, std::uint16_t H)
{
    std::vector<std::byte> Bytes;
    Bytes.reserve(18u + static_cast<std::size_t>(W) * H * 4u);
    // 18-byte TGA header (uncompressed true-color 32-bit BGRA, top-left origin)
    Bytes.push_back(std::byte{ 0 }); // ID length
    Bytes.push_back(std::byte{ 0 }); // Color map type
    Bytes.push_back(std::byte{ 2 }); // Uncompressed true-color
    for (int I = 0; I < 9; ++I) { Bytes.push_back(std::byte{ 0 }); }
    AppendU16LE(Bytes, W);
    AppendU16LE(Bytes, H);
    Bytes.push_back(std::byte{ 32 }); // 32 bpp
    Bytes.push_back(std::byte{ 0x28 }); // top-left + 8 alpha bits

    for (std::uint16_t Y = 0; Y < H; ++Y)
    {
        for (std::uint16_t X = 0; X < W; ++X)
        {
            const std::uint8_t R = static_cast<std::uint8_t>((X * 255u) / std::max<std::uint16_t>(1, W - 1));
            const std::uint8_t G = static_cast<std::uint8_t>((Y * 255u) / std::max<std::uint16_t>(1, H - 1));
            const std::uint8_t B = static_cast<std::uint8_t>((((X / 8) + (Y / 8)) & 1) ? 220u : 40u);
            const std::uint8_t A = 255u;
            Bytes.push_back(static_cast<std::byte>(B));
            Bytes.push_back(static_cast<std::byte>(G));
            Bytes.push_back(static_cast<std::byte>(R));
            Bytes.push_back(static_cast<std::byte>(A));
        }
    }
    return WriteFile(Path, Bytes);
}

/// @brief Generates a subdivided UV sphere `.obj` mesh (enough triangles for multi-LOD + meshlets).
bool GenerateTestObjSphere(const std::filesystem::path& Path, int Rings, int Sectors)
{
    std::string Obj = "# Maho AssetPipeline test sphere\no TestSphere\n";
    for (int R = 0; R <= Rings; ++R)
    {
        const float V   = static_cast<float>(R) / static_cast<float>(Rings);
        const float Phi = V * 3.14159265f;
        for (int S = 0; S <= Sectors; ++S)
        {
            const float U     = static_cast<float>(S) / static_cast<float>(Sectors);
            const float Theta = U * 2.0f * 3.14159265f;
            const float X     = std::sin(Phi) * std::cos(Theta);
            const float Y     = std::cos(Phi);
            const float Z     = std::sin(Phi) * std::sin(Theta);
            char Line[160]{};
            std::snprintf(Line, sizeof(Line), "v %.5f %.5f %.5f\nvn %.5f %.5f %.5f\nvt %.5f %.5f\n",
                X, Y, Z, X, Y, Z, U, V);
            Obj += Line;
        }
    }
    const int Stride = Sectors + 1;
    for (int R = 0; R < Rings; ++R)
    {
        for (int S = 0; S < Sectors; ++S)
        {
            const int I0 = R * Stride + S + 1;
            const int I1 = I0 + 1;
            const int I2 = (R + 1) * Stride + S + 1;
            const int I3 = I2 + 1;
            char Line[128]{};
            std::snprintf(Line, sizeof(Line),
                "f %d/%d/%d %d/%d/%d %d/%d/%d\nf %d/%d/%d %d/%d/%d %d/%d/%d\n",
                I0, I0, I0, I2, I2, I2, I1, I1, I1,
                I1, I1, I1, I2, I2, I2, I3, I3, I3);
            Obj += Line;
        }
    }
    return WriteTextFile(Path, Obj);
}

/// @brief Generates a valid glTF 2.0 binary (`.glb`) containing:
///        - 1 skinned mesh (4 vertices, 2 triangles) with JOINTS_0 + WEIGHTS_0
///        - 2-bone skeleton (`Root` -> `UpperArm`) with inverseBindMatrices
///        - 1 animation (`Wave`) animating `UpperArm` rotation & translation over 1.0s
bool GenerateTestRiggedGlb(const std::filesystem::path& Path, bool SplitMaterials = false, const char* Material = "Stone")
{
    std::vector<std::byte> Bin;
    auto Align4 = [&]() { while ((Bin.size() & 3u) != 0u) { Bin.push_back(std::byte{ 0 }); } };

    // 0: Indices (6 x uint16 = 12 bytes)
    const std::size_t OffIdx = Bin.size();
    const std::uint16_t Indices[6] = { 0, 1, 2, 0, 2, 3 };
    for (std::uint16_t Idx : Indices) { AppendU16LE(Bin, Idx); }
    const std::size_t LenIdx = Bin.size() - OffIdx;
    Align4();

    // 1: Positions (4 x vec3 = 48 bytes)
    const std::size_t OffPos = Bin.size();
    const float Pos[12] = {
        -0.5f, 0.0f, 0.0f,
         0.5f, 0.0f, 0.0f,
         0.5f, 2.0f, 0.0f,
        -0.5f, 2.0f, 0.0f
    };
    for (float F : Pos) { AppendF32LE(Bin, F); }
    const std::size_t LenPos = Bin.size() - OffPos;

    // 2: Normals (4 x vec3 = 48 bytes)
    const std::size_t OffNrm = Bin.size();
    for (int I = 0; I < 4; ++I) { AppendF32LE(Bin, 0.0f); AppendF32LE(Bin, 0.0f); AppendF32LE(Bin, 1.0f); }
    const std::size_t LenNrm = Bin.size() - OffNrm;

    // 3: UVs (4 x vec2 = 32 bytes)
    const std::size_t OffUv = Bin.size();
    const float Uvs[8] = { 0.0f, 0.0f, 1.0f, 0.0f, 1.0f, 1.0f, 0.0f, 1.0f };
    for (float F : Uvs) { AppendF32LE(Bin, F); }
    const std::size_t LenUv = Bin.size() - OffUv;

    // 4: JOINTS_0 (4 x uvec4 u16 = 32 bytes)
    const std::size_t OffJoints = Bin.size();
    const std::uint16_t Joints[16] = {
        0, 0, 0, 0,
        0, 0, 0, 0,
        0, 1, 0, 0,
        0, 1, 0, 0
    };
    for (std::uint16_t J : Joints) { AppendU16LE(Bin, J); }
    const std::size_t LenJoints = Bin.size() - OffJoints;

    // 5: WEIGHTS_0 (4 x vec4 = 64 bytes)
    const std::size_t OffWeights = Bin.size();
    const float Weights[16] = {
        1.0f, 0.0f, 0.0f, 0.0f,
        1.0f, 0.0f, 0.0f, 0.0f,
        0.25f, 0.75f, 0.0f, 0.0f,
        0.25f, 0.75f, 0.0f, 0.0f
    };
    for (float W : Weights) { AppendF32LE(Bin, W); }
    const std::size_t LenWeights = Bin.size() - OffWeights;

    // 6: InverseBindMatrices (2 x mat4 = 128 bytes)
    const std::size_t OffIbm = Bin.size();
    const float Ibm0[16] = { 1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1 };
    const float Ibm1[16] = { 1,0,0,0, 0,1,0,0, 0,0,1,0, 0,-1,0,1 };
    for (float F : Ibm0) { AppendF32LE(Bin, F); }
    for (float F : Ibm1) { AppendF32LE(Bin, F); }
    const std::size_t LenIbm = Bin.size() - OffIbm;

    // 7: Animation timestamps (3 x float = 12 bytes: 0.0, 0.5, 1.0)
    const std::size_t OffTime = Bin.size();
    AppendF32LE(Bin, 0.0f); AppendF32LE(Bin, 0.5f); AppendF32LE(Bin, 1.0f);
    const std::size_t LenTime = Bin.size() - OffTime;

    // 8: Animation rotations (3 x vec4 = 48 bytes)
    const std::size_t OffRot = Bin.size();
    const float Rots[12] = {
        0.0f, 0.0f, 0.0f, 1.0f,
        0.0f, 0.0f, 0.3826834f, 0.9238795f,
        0.0f, 0.0f, 0.0f, 1.0f
    };
    for (float F : Rots) { AppendF32LE(Bin, F); }
    const std::size_t LenRot = Bin.size() - OffRot;
    const std::size_t OffMove = Bin.size();
    for (float F : {0.f,1.f,0.f, .25f,1.f,0.f, 0.f,1.f,0.f}) { AppendF32LE(Bin, F); }
    const std::size_t LenMove = Bin.size() - OffMove;
    Align4();

    char JsonBuf[4096]{};
    std::snprintf(JsonBuf, sizeof(JsonBuf),
        "{"
        "\"asset\":{\"version\":\"2.0\"},"
        "\"scene\":0,"
        "\"scenes\":[{\"nodes\":[0,1]}],"
        "\"nodes\":["
            "{\"name\":\"SkinnedQuad\",\"mesh\":0,\"skin\":0},"
            "{\"name\":\"Root\",\"children\":[2]},"
            "{\"name\":\"UpperArm\",\"translation\":[0,1,0]}"
        "],"
        "\"skins\":[{\"inverseBindMatrices\":6,\"joints\":[1,2]}],"
        "\"materials\":[{\"name\":\"%s\"},{\"name\":\"Glass\"}],"
        "\"meshes\":[{\"name\":\"HeroMesh\",\"primitives\":[{\"attributes\":{"
            "\"POSITION\":1,\"NORMAL\":2,\"TEXCOORD_0\":3,\"JOINTS_0\":4,\"WEIGHTS_0\":5"
        "},\"material\":0,\"indices\":0}%s]}],"
        "\"animations\":[{\"name\":\"Wave\","
            "\"samplers\":[{\"input\":7,\"interpolation\":\"LINEAR\",\"output\":8},"
                          "{\"input\":7,\"interpolation\":\"LINEAR\",\"output\":10}],"
            "\"channels\":[{\"sampler\":0,\"target\":{\"node\":2,\"path\":\"rotation\"}},"
                          "{\"sampler\":1,\"target\":{\"node\":2,\"path\":\"translation\"}}]"
        "}],"
        "\"buffers\":[{\"byteLength\":%zu}],"
        "\"bufferViews\":["
            "{\"buffer\":0,\"byteOffset\":%zu,\"byteLength\":%zu,\"target\":34963},"
            "{\"buffer\":0,\"byteOffset\":%zu,\"byteLength\":%zu,\"target\":34962},"
            "{\"buffer\":0,\"byteOffset\":%zu,\"byteLength\":%zu,\"target\":34962},"
            "{\"buffer\":0,\"byteOffset\":%zu,\"byteLength\":%zu,\"target\":34962},"
            "{\"buffer\":0,\"byteOffset\":%zu,\"byteLength\":%zu,\"target\":34962},"
            "{\"buffer\":0,\"byteOffset\":%zu,\"byteLength\":%zu,\"target\":34962},"
            "{\"buffer\":0,\"byteOffset\":%zu,\"byteLength\":%zu},"
            "{\"buffer\":0,\"byteOffset\":%zu,\"byteLength\":%zu},"
            "{\"buffer\":0,\"byteOffset\":%zu,\"byteLength\":%zu},"
            "{\"buffer\":0,\"byteOffset\":%zu,\"byteLength\":%zu}"
        "],"
        "\"accessors\":["
            "{\"bufferView\":0,\"componentType\":5123,\"count\":%d,\"type\":\"SCALAR\"},"
            "{\"bufferView\":1,\"componentType\":5126,\"count\":4,\"type\":\"VEC3\",\"min\":[-0.5,0,0],\"max\":[0.5,2,0]},"
            "{\"bufferView\":2,\"componentType\":5126,\"count\":4,\"type\":\"VEC3\"},"
            "{\"bufferView\":3,\"componentType\":5126,\"count\":4,\"type\":\"VEC2\"},"
            "{\"bufferView\":4,\"componentType\":5123,\"count\":4,\"type\":\"VEC4\"},"
            "{\"bufferView\":5,\"componentType\":5126,\"count\":4,\"type\":\"VEC4\"},"
            "{\"bufferView\":6,\"componentType\":5126,\"count\":2,\"type\":\"MAT4\"},"
            "{\"bufferView\":7,\"componentType\":5126,\"count\":3,\"type\":\"SCALAR\",\"min\":[0],\"max\":[1]},"
            "{\"bufferView\":8,\"componentType\":5126,\"count\":3,\"type\":\"VEC4\"},"
            "{\"bufferView\":0,\"byteOffset\":6,\"componentType\":5123,\"count\":3,\"type\":\"SCALAR\"},"
            "{\"bufferView\":9,\"componentType\":5126,\"count\":3,\"type\":\"VEC3\"}"
        "]"
        "}",
        Material, SplitMaterials ? R"(,{"attributes":{"POSITION":1,"NORMAL":2,"TEXCOORD_0":3,"JOINTS_0":4,"WEIGHTS_0":5},"material":1,"indices":9})" : "",
        Bin.size(),
        OffIdx, LenIdx,
        OffPos, LenPos,
        OffNrm, LenNrm,
        OffUv, LenUv,
        OffJoints, LenJoints,
        OffWeights, LenWeights,
        OffIbm, LenIbm,
        OffTime, LenTime,
        OffRot, LenRot, OffMove, LenMove, SplitMaterials ? 3 : 6);

    std::string Json(JsonBuf);
    while ((Json.size() & 3u) != 0u) { Json.push_back(' '); }

    const std::uint32_t TotalLen = static_cast<std::uint32_t>(12u + 8u + Json.size() + 8u + Bin.size());
    std::vector<std::byte> Glb;
    Glb.reserve(TotalLen);
    // GLB header: magic 'glTF', version 2, totalLength
    AppendU32LE(Glb, 0x46546C67u);
    AppendU32LE(Glb, 2u);
    AppendU32LE(Glb, TotalLen);
    // JSON chunk
    AppendU32LE(Glb, static_cast<std::uint32_t>(Json.size()));
    AppendU32LE(Glb, 0x4E4F534Au);
    const auto* JPtr = reinterpret_cast<const std::byte*>(Json.data());
    Glb.insert(Glb.end(), JPtr, JPtr + Json.size());
    // BIN chunk
    AppendU32LE(Glb, static_cast<std::uint32_t>(Bin.size()));
    AppendU32LE(Glb, 0x004E4942u);
    Glb.insert(Glb.end(), Bin.begin(), Bin.end());

    return WriteFile(Path, Glb);
}

// Three disjoint 8x8 grids. Each panel occupies its own Z plane. Stone is
// reused by two panels so section indices cannot double as material slots.
bool GeneratePanelMesh(const std::filesystem::path& Path)
{
    if (!WriteTextFile(Path.parent_path() / "Panels.mtl",
        "newmtl Stone\nKd 1 0 0\nnewmtl Glass\nKd 0 1 0\n")) { return false; }
    std::string Obj = "mtllib Panels.mtl\n";
    constexpr int N = 8;
    constexpr int Row = N + 1;
    for (int Panel = 0; Panel != 3; ++Panel)
    {
        Obj += "o Panel" + std::to_string(Panel) + "\n";
        Obj += Panel == 1 ? "usemtl Glass\n" : "usemtl Stone\n";
        for (int Y = 0; Y <= N; ++Y)
        {
            for (int X = 0; X <= N; ++X)
            {
                Obj += "v " + std::to_string(X) + " " + std::to_string(Y) + " " + std::to_string(Panel) + "\n";
            }
        }
        for (int Y = 0; Y < N; ++Y)
        {
            for (int X = 0; X < N; ++X)
            {
                const int I = Panel * Row * Row + Y * Row + X + 1;
                char Faces[80]{};
                std::snprintf(Faces, sizeof(Faces), "f %d %d %d\nf %d %d %d\n",
                    I, I + 1, I + Row, I + Row, I + 1, I + Row + 1);
                Obj += Faces;
            }
        }
    }
    return WriteTextFile(Path, Obj);
}

// Compare actual triangles, including winding and multiplicity. A section can
// have valid counts while an optimizer has moved its indices to another slot.
template<class TPayload>
int CheckSectionGeometry(const Maho::FMeshAssetMeta& Meta, const Maho::FMeshLodDesc& Lod,
    const TPayload& Geometry, const Maho::FMeshletPayload& Clusters)
{
    using FTriangle = std::array<std::uint32_t, 3>;
    const auto Canonical = [](FTriangle T)
    {
        std::rotate(T.begin(), std::min_element(T.begin(), T.end()), T.end());
        return T;
    };
    REQUIRE(Geometry.Vertices.size() == Lod.VertexCount && Geometry.Indices.size() == Lod.IndexCount);
    REQUIRE(Clusters.Meshlets.size() == Lod.MeshletCount);
    REQUIRE(Lod.Submeshes.size() == (Meta.bIsSkinned ? 2u : 3u));
    unsigned Seen = 0;
    std::array<std::uint32_t, 3> Slots{};
    for (const auto& Section : Lod.Submeshes)
    {
        REQUIRE(Section.MaterialSlot < Meta.MaterialSlots.size() && Section.MeshletCount > 0);
        const auto& Slot = Meta.MaterialSlots[Section.MaterialSlot];
        std::vector<FTriangle> Indexed, Clustered;
        int Panel = -1;
        for (std::size_t I = 0; I < Section.IndexCount; I += 3)
        {
            FTriangle T{};
            float SumX = 0;
            for (unsigned J = 0; J < 3; ++J)
            {
                const auto At = Section.IndexOffset + I + J;
                REQUIRE(At < Geometry.Indices.size());
                T[J] = Geometry.Indices[At];
                REQUIRE(T[J] < Geometry.Vertices.size());
                const auto& P = Geometry.Vertices[T[J]].Position;
                SumX += P[0];
                if (!Meta.bIsSkinned)
                {
                    REQUIRE(P[2] == 0 || P[2] == 1 || P[2] == 2);
                    if (Panel == -1) { Panel = static_cast<int>(P[2]); }
                    REQUIRE(P[2] == static_cast<float>(Panel));
                }
            }
            if (Meta.bIsSkinned)
            {
                REQUIRE(Section.IndexCount == 3u && std::abs(SumX) == 0.5f);
                Panel = SumX > 0 ? 0 : 1;
            }
            Indexed.push_back(Canonical(T));
        }
        REQUIRE(Panel >= 0 && Slot.Name == (Panel == 1 ? "Glass" : "Stone"));
        Slots[static_cast<std::size_t>(Panel)] = Section.MaterialSlot;
        Seen |= 1u << Panel;
        for (std::size_t I = 0; I < Section.MeshletCount; ++I)
        {
            REQUIRE(Section.MeshletOffset + I < Clusters.Meshlets.size());
            const auto& Part = Clusters.Meshlets[Section.MeshletOffset + I];
            for (std::size_t Face = 0; Face < Part.TriangleCount; ++Face)
            {
                FTriangle T{};
                for (unsigned J = 0; J < 3; ++J)
                {
                    const auto At = Part.TriangleOffset + Face * 3 + J;
                    REQUIRE(At < Clusters.MeshletTriangles.size());
                    const auto Local = Clusters.MeshletTriangles[At];
                    REQUIRE(Local < Part.VertexCount && Part.VertexOffset + Local < Clusters.MeshletVertices.size());
                    T[J] = Clusters.MeshletVertices[Part.VertexOffset + Local];
                }
                Clustered.push_back(Canonical(T));
            }
        }
        std::sort(Indexed.begin(), Indexed.end());
        std::sort(Clustered.begin(), Clustered.end());
        REQUIRE(Indexed == Clustered);
    }
    REQUIRE(Seen == (Meta.bIsSkinned ? 3u : 7u));
    REQUIRE(Slots[0] != Slots[1] && (Meta.bIsSkinned || Slots[0] == Slots[2]));
    return 0;
}

int TestMeshMetaRejection(const Maho::FMeshAssetMeta& Meta)
{
    using namespace Maho;
    std::vector<std::byte> Bytes;
    REQUIRE(SerializeMeshMeta(Meta, Bytes) && Bytes.size() > 20u);
    REQUIRE(!Meta.MaterialSlots.empty() && !Meta.Lods.empty() && Meta.Lods[0].Submeshes.size() >= 2);
    FMeshAssetMeta Saved = Meta;
    Saved.MaterialSlots.front().Name = "Unchanged";
    for (std::size_t N = 0; N < Bytes.size(); ++N)
    {
        REQUIRE(!DeserializeMeshMeta(std::span<const std::byte>(Bytes).first(N), Saved));
    }
    // Schema 2 terminates with five little-endian uint32 fields for the last section.
    for (std::size_t Field = 1; Field <= 5; ++Field)
    {
        auto Bad = Bytes;
        std::fill_n(Bad.end() - static_cast<std::ptrdiff_t>(Field * 4), 4, std::byte{0xff});
        REQUIRE(!DeserializeMeshMeta(Bad, Saved));
    }
    if (!Meta.bIsSkinned)
    {
        // The skinning flag alone cannot turn a static mesh into a rigged one.
        REQUIRE(!Meta.SkeletonGuid.IsValid());
        Bytes[1] = std::byte{1};
        REQUIRE(!DeserializeMeshMeta(Bytes, Saved));
        Bytes[1] = std::byte{0};
    }
    Bytes.front() = std::byte{1};
    REQUIRE(!DeserializeMeshMeta(Bytes, Saved));
    Bytes.front() = std::byte{2};
    Bytes.push_back(std::byte{0});
    REQUIRE(!DeserializeMeshMeta(Bytes, Saved) && !Saved.MaterialSlots.empty());
    REQUIRE(Saved.MaterialSlots.front().Name == "Unchanged");

    auto Bad = Meta;
    Bad.bIsSkinned = true;
    Bad.SkeletonGuid = {};
    REQUIRE(!SerializeMeshMeta(Bad, Bytes) && Bytes.empty());
    Bad = Meta;
    Bad.BoundsMin[1] = Bad.BoundsMax[1] + 1.0f;
    REQUIRE(!SerializeMeshMeta(Bad, Bytes));
    Bad = Meta;
    Bad.BoundsMax[2] = std::numeric_limits<float>::quiet_NaN();
    REQUIRE(!SerializeMeshMeta(Bad, Bytes));
    Bad = Meta;
    Bad.BoundingRadius = -1.0f;
    REQUIRE(!SerializeMeshMeta(Bad, Bytes));
    Bad.BoundingRadius = std::numeric_limits<float>::infinity();
    REQUIRE(!SerializeMeshMeta(Bad, Bytes));
    Bad = Meta;
    Bad.Lods[0].Submeshes[1].MaterialSlot = static_cast<std::uint32_t>(Bad.MaterialSlots.size());
    REQUIRE(!SerializeMeshMeta(Bad, Bytes));
    Bad = Meta;
    Bad.Lods[0].Submeshes[1].IndexOffset -= 3;
    REQUIRE(!SerializeMeshMeta(Bad, Bytes));
    Bad = Meta;
    Bad.Lods[0].Submeshes[1].MeshletOffset = 0;
    REQUIRE(!SerializeMeshMeta(Bad, Bytes));
    Bad = Meta;
    Bad.MaterialSlots.resize(KMaxMeshMaterialSlots, Meta.MaterialSlots.front());
    Bad.Lods[0].Submeshes[1].MaterialSlot = KMaxMeshMaterialSlots - 1;
    REQUIRE(SerializeMeshMeta(Bad, Bytes) && DeserializeMeshMeta(Bytes, Saved));
    REQUIRE(Saved.MaterialSlots.size() == KMaxMeshMaterialSlots);
    Bad.MaterialSlots.push_back(Meta.MaterialSlots.front());
    REQUIRE(!SerializeMeshMeta(Bad, Bytes));
    Bad = Meta;
    for (auto& Lod : Bad.Lods)
    {
        Lod.MeshletCount = 0;
        for (auto& Section : Lod.Submeshes) { Section.MeshletOffset = Section.MeshletCount = 0; }
    }
    REQUIRE(SerializeMeshMeta(Bad, Bytes) && DeserializeMeshMeta(Bytes, Saved));

    // Probe the payload reader's exact array limits without allocating a large mesh.
    Bad.Lods.resize(1);
    auto& Lod = Bad.Lods.front();
    Lod.Submeshes.resize(1);
    constexpr auto MaxElements = static_cast<std::uint32_t>(KAssetMaxPodElements);
    Lod.VertexCount = MaxElements;
    Lod.IndexCount = Lod.Submeshes.front().IndexCount = MaxElements - MaxElements % 3u;
    REQUIRE(SerializeMeshMeta(Bad, Bytes) && DeserializeMeshMeta(Bytes, Saved));
    ++Lod.VertexCount;
    REQUIRE(!SerializeMeshMeta(Bad, Bytes));
    --Lod.VertexCount;
    Lod.IndexCount += 3u;
    Lod.Submeshes.front().IndexCount = Lod.IndexCount;
    REQUIRE(!SerializeMeshMeta(Bad, Bytes));
    return 0;
}

int TestStaticMeshNodes(const std::filesystem::path& Root)
{
    using namespace Maho;
    using namespace Maho::AssetCompiler;
    const auto Raw = Root / "NodeInputs", Output = Root / "NodeOutputs";
    const auto Source = Raw / "Panels.gltf";
    // One tilted triangle, two references. The nonuniform parent scale acts
    // on both child translations. The second panel also mirrors its X axis.
    std::string Json = R"({
      "asset":{"version":"2.0"},"scene":0,"scenes":[{"nodes":[0]}],
      "nodes":[{"translation":[10,2,3],"scale":[2,3,1],"children":[1,2]},
               {"mesh":0,"translation":[1,2,0]},
               {"mesh":0,"translation":[-2,0,1],"scale":[-1,1,1]}],
      "materials":[{"name":"Panel"}],
      "meshes":[{"primitives":[{"material":0,"attributes":{
        "POSITION":0,"NORMAL":1,"TANGENT":2,"TEXCOORD_0":3,"COLOR_0":4}}]}],
      "buffers":[{"uri":"Panel.bin","byteLength":192}],
      "bufferViews":[{"buffer":0,"byteOffset":0,"byteLength":36},
                     {"buffer":0,"byteOffset":36,"byteLength":36},
                     {"buffer":0,"byteOffset":72,"byteLength":48},
                     {"buffer":0,"byteOffset":120,"byteLength":24},
                     {"buffer":0,"byteOffset":144,"byteLength":48}],
      "accessors":[{"bufferView":0,"componentType":5126,"count":3,"type":"VEC3","min":[0,0,0],"max":[1,1,1]},
                   {"bufferView":1,"componentType":5126,"count":3,"type":"VEC3"},
                   {"bufferView":2,"componentType":5126,"count":3,"type":"VEC4"},
                   {"bufferView":3,"componentType":5126,"count":3,"type":"VEC2"},
                   {"bufferView":4,"componentType":5126,"count":3,"type":"VEC4"}]
    })";
    constexpr float U=.70710678f;
    std::vector<std::byte> Buffer;
    for (float V : {0.f,0.f,0.f, 1.f,0.f,1.f, 0.f,1.f,0.f,
                    -U,0.f,U, -U,0.f,U, -U,0.f,U,
                    U,0.f,U,1.f, U,0.f,U,1.f, U,0.f,U,1.f,
                    0.f,0.f, 1.f,0.f, 0.f,1.f,
                    1.f,0.f,0.f,1.f, 0.f,1.f,0.f,.5f, 0.f,0.f,1.f,.25f})
        AppendF32LE(Buffer,V);
    REQUIRE(Buffer.size()==192 && WriteFile(Raw / "Panel.bin",Buffer) && WriteTextFile(Source,Json));
    REQUIRE(WriteTextFile(Raw / "Panels.gltf.meta",R"({"scaleFactor":0.5})"));
    FCompileOptions Options{};
    Options.DdcDirectory = Root / "NodeCache";
    Options.bEnableCompression = false;
    const auto Cook = [&] { return CompileSingleFile(Source,Raw,Output,Options); };
    const auto Cold = Cook();
    if (!Cold.bSucceeded) std::fprintf(stderr,"Static nodes: %s\n", Cold.Error.c_str());
    REQUIRE(Cold.bSucceeded && Cold.Outputs.size()==1 && !Cold.Outputs[0].bDdcStepBHit);
    const auto& Product = Cold.Outputs[0];
    const auto Read = [&]
    {
        std::ifstream F(Product.OutputFilePath,std::ios::binary);
        std::vector<std::byte> Bytes(static_cast<std::size_t>(Product.OutputBytes));
        if (!F.read(reinterpret_cast<char*>(Bytes.data()),static_cast<std::streamsize>(Bytes.size()))) Bytes.clear();
        return Bytes;
    };
    const auto Image = Read();
    FAssetHeader Header{};
    REQUIRE(ParseAssetHeader(Image,Header,Image.size()) && Header.AssetType==EAssetType::StaticMesh);
    const auto Chunk = [&](EAssetChunkKind Kind) -> std::span<const std::byte>
    {
        for (const auto& C : Header.Chunks)
            if (C.Kind==Kind && C.LevelIndex==0 && C.Compression==EAssetCompressionType::None)
                return std::span(Image).subspan(C.FileOffset,C.CompressedSize);
        return {};
    };
    FMeshAssetMeta Meta;
    FStaticMeshLodPayload Lod;
    FMeshletPayload Clusters;
    std::vector<FMeshColor0> Colors;
    REQUIRE(DeserializeMeshMeta(Chunk(EAssetChunkKind::Metadata),Meta));
    REQUIRE(Meta.Lods.size()==1 && Meta.Lods[0].Submeshes.size()==2 && !Meta.bIsSkinned);
    REQUIRE(Meta.BoundsMin[0]==2 && Meta.BoundsMin[1]==1 && Meta.BoundsMin[2]==1.5f);
    REQUIRE(Meta.BoundsMax[0]==7 && Meta.BoundsMax[1]==5.5f && Meta.BoundsMax[2]==2.5f);
    REQUIRE(DeserializeStaticMeshLod(Chunk(EAssetChunkKind::MeshLod),Lod));
    REQUIRE(Lod.Vertices.size()==6 && Lod.Indices.size()==6);
    REQUIRE(DeserializeMeshColor0(Chunk(EAssetChunkKind::MeshColor0),6,Colors));
    REQUIRE(DeserializeMeshlets(Chunk(EAssetChunkKind::Meshlets),Clusters) && Clusters.Meshlets.size()==2);
    float Signs[2]{};
    for (const auto& S : Meta.Lods[0].Submeshes)
    {
        REQUIRE(Meta.MaterialSlots[S.MaterialSlot].Name=="Panel" && S.IndexCount==3 && S.MeshletCount==1);
        const auto& Part = Clusters.Meshlets[S.MeshletOffset];
        unsigned Seen = 0;
        for (unsigned J=0; J<3; ++J)
        {
            const auto Index = Lod.Indices[S.IndexOffset+J];
            REQUIRE(Index<6);
            const auto& V = Lod.Vertices[Index];
            const auto& C = Colors[Index];
            const auto& P = V.Position;
            const bool Mirrored = P[0]<4.f;
            const float Sign = Mirrored ? -1.f : 1.f;
            const float A = Sign/std::sqrt(5.f);
            REQUIRE(P[0]==(Mirrored ? 3.f : 6.f)+Sign*C.G);
            REQUIRE(P[1]==(Mirrored ? 1.f : 4.f)+1.5f*C.B);
            REQUIRE(P[2]==(Mirrored ? 2.f : 1.5f)+.5f*C.G);
            REQUIRE(C.A==C.R+.5f*C.G+.25f*C.B && V.UV0[0]==C.G);
            REQUIRE(std::abs(V.Normal[0]+A)<1e-5f && std::abs(V.Normal[2]-2.f/std::sqrt(5.f))<1e-5f);
            REQUIRE(std::abs(V.Tangent[0]-2.f*A)<1e-5f && std::abs(V.Tangent[2]-1.f/std::sqrt(5.f))<1e-5f);
            Signs[Mirrored] = V.Tangent[3];
            const auto& Next = Colors[Lod.Indices[S.IndexOffset+(J+1)%3]];
            const float Winding = C.R*Next.G + C.G*Next.B + C.B*Next.R;
            REQUIRE(Winding==(Mirrored ? 0.f : 1.f));
            Seen |= C.R==1 ? 1u : C.G==1 ? 2u : C.B==1 ? 4u : 0u;
            const float X=P[0]-Part.Center[0], Y=P[1]-Part.Center[1], Z=P[2]-Part.Center[2];
            REQUIRE(X*X+Y*Y+Z*Z<=Part.Radius*Part.Radius+1e-5f);
        }
        REQUIRE(Seen==7u);
    }
    REQUIRE(Signs[0]*Signs[1]==-1.f);
    const auto Warm = Cook();
    REQUIRE(Warm.bSucceeded && Warm.Outputs[0].bDdcStepBHit && Read()==Image);
    Json.replace(Json.find("[-1,1,1]"),8,"[0,1,1]");
    REQUIRE(WriteTextFile(Source,Json));
    const auto Rejected = Cook();
    REQUIRE(!Rejected.bSucceeded && !Rejected.Error.empty() && Read()==Image);
    return 0;
}

int TestRigPublication(const std::filesystem::path& Root)
{
    namespace Fs = std::filesystem;
    using namespace Maho;
    using namespace Maho::AssetCompiler;
    const auto Raw = Root / "RigInput", Output = Root / "RigCooked";
    const auto Source = Raw / "Panel.glb", Meta = Raw / "Panel.glb.meta";
    FCompileOptions Options;
    Options.VirtualRoot = "/Rig";
    Options.bEnableCompression = false;
    Options.DdcDirectory = Root / "RigCache";
    const auto Cook = [&] { return CompileSingleFile(Source,Raw,Output,Options); };
    const auto Read = [](const Fs::path& Path)
    {
        std::ifstream F(Path,std::ios::binary | std::ios::ate);
        const auto Size = static_cast<std::streamoff>(F.tellg());
        std::vector<std::byte> Bytes(Size>0 ? static_cast<std::size_t>(Size) : 0u);
        F.seekg(0);
        if (Size>0 && !F.read(reinterpret_cast<char*>(Bytes.data()),Size)) Bytes.clear();
        return Bytes;
    };
    REQUIRE(GenerateTestRiggedGlb(Source) && WriteTextFile(Meta,R"({"scaleFactor":1})"));
    const auto Initial = Cook();
    REQUIRE(Initial.bSucceeded && Initial.Outputs.size()==3);
    auto Files = GetVFS();
    auto Assets = GetAssetService();
    REQUIRE(Files && Assets);
    const auto Mount = Files->MountPhysical("/Rig",Output.string(),10,true);
    REQUIRE(Mount.IsValid() && Assets->ScanContentRoot("/Rig")==3);
    std::array<FAssetRecord,3> Records;
    std::array<std::vector<std::byte>,3> Original;
    for (std::size_t I=0; I<3; ++I)
    {
        REQUIRE(Assets->FindRecordByGuid(Initial.Outputs[I].Guid,Records[I]));
        Original[I] = Read(Initial.Outputs[I].OutputFilePath);
        REQUIRE(Original[I].size()==Records[I].FileSizeBytes && Records[I].SourceHash64==Records[0].SourceHash64);
    }

    // The skeleton is valid but the later mesh metadata is not. No member
    // of this failed cook should be published or returned to the caller.
    REQUIRE(WriteTextFile(Meta,R"({"scaleFactor":0.5})"));
    REQUIRE(GenerateTestRiggedGlb(Source,false,std::string(600,'A').c_str()));
    const auto Broken = Cook();
    REQUIRE(!Broken.bSucceeded && Broken.Error.find("material slot metadata")!=Broken.Error.npos);
    REQUIRE(Broken.Outputs.empty());
    for (std::size_t I=0; I<3; ++I) REQUIRE(Read(Initial.Outputs[I].OutputFilePath)==Original[I]);
    REQUIRE(GenerateTestRiggedGlb(Source));
    const auto Scaled = Cook();
    REQUIRE(Scaled.bSucceeded && Scaled.Outputs.size()==3);
    const auto Load = [&](const FAssetRecord& Record, EAssetLoadState Expected)
    {
        FAssetLoadOptions ReadOne;
        ReadOne.bLoadDependencies = false;
        const auto Handle = Assets->LoadAsync(Record.Guid,ReadOne);
        REQUIRE(Handle.IsValid());
        Assets->FlushAsyncLoads();
        const bool Good = Assets->GetLoadState(Handle)==Expected
            && bool(Assets->GetAsset(Handle))==(Expected==EAssetLoadState::Ready);
        REQUIRE(Assets->Release(Handle));
        (void)Assets->CollectGarbage(0);
        REQUIRE(Good);
        return 0;
    };
    for (const auto& Record : Records) REQUIRE(Load(Record,EAssetLoadState::Failed)==0);
    REQUIRE(Assets->ScanContentRoot("/Rig")==3);
    std::uint64_t Identity{};
    for (const auto& Old : Records)
    {
        FAssetRecord New;
        REQUIRE(Assets->FindRecordByGuid(Old.Guid,New) && New.VirtualPath==Old.VirtualPath);
        REQUIRE(New.ChunkCount==Old.ChunkCount && New.FileSizeBytes==Old.FileSizeBytes
            && New.Dependencies==Old.Dependencies && New.SourceHash64!=Old.SourceHash64);
        if (!Identity) Identity = New.SourceHash64;
        REQUIRE(New.SourceHash64==Identity && Load(New,EAssetLoadState::Ready)==0);
    }
    REQUIRE(Files->Unmount(Mount));

    // Same source and effective settings at a different physical location,
    // with the DDC disabled, must produce exactly the same three files.
    const auto Clone = Root / "RigClone";
    REQUIRE(GenerateTestRiggedGlb(Clone / "Panel.glb"));
    REQUIRE(WriteTextFile(Clone / "Panel.glb.meta",R"({"scaleFactor":0.50})"));
    auto Direct = Options;
    Direct.DdcDirectory.clear();
    const auto Rebuilt = CompileSingleFile(Clone / "Panel.glb",Clone,Root / "Copy",Direct);
    REQUIRE(Rebuilt.bSucceeded && Rebuilt.Outputs.size()==3);
    for (std::size_t I=0; I<3; ++I)
        REQUIRE(Read(Scaled.Outputs[I].OutputFilePath)==Read(Rebuilt.Outputs[I].OutputFilePath));

    // An invalid companion destination must fail during staging.
    REQUIRE(WriteTextFile(Meta,R"({"scaleFactor":1})"));
    const auto Blocked = Output / "Panel.anim_0.masset";
    Fs::rename(Blocked,Root / "Held");
    REQUIRE(Fs::create_directory(Blocked));
    const auto Failed = Cook();
    REQUIRE(!Failed.bSucceeded && Failed.Outputs.empty());
    for (const auto& Item : Rebuilt.Outputs)
        if (Item.AssetType!=EAssetType::AnimationClip)
            REQUIRE(Read(Output / Item.OutputFilePath.filename())==Read(Item.OutputFilePath));
    REQUIRE(Fs::remove(Blocked));
    Fs::rename(Root / "Held",Blocked);

    // The primary is published last. On Windows an open input stream allows
    // inspection but prevents replacement, after both companions have changed.
    // Probe rename semantics on this volume. POSIX permits renaming open files.
    const auto Primary = Output / "Panel.masset";
    const auto Clean = [&] { return std::distance(Fs::directory_iterator(Output),Fs::directory_iterator{})==3; };
    {
        std::ifstream Reader(Primary,std::ios::binary);
        REQUIRE(Reader.is_open());
        std::error_code RenameError;
        Fs::rename(Primary,Root / "Held",RenameError);
        if (RenameError)
        {
            const auto Interrupted = Cook();
            REQUIRE(!Interrupted.bSucceeded && Interrupted.Outputs.empty());
            REQUIRE(Interrupted.Error.starts_with("Could not publish mesh bundle:"));
            REQUIRE(Clean());
            for (std::size_t I=0; I<3; ++I)
            {
                const auto Expected = Read(Rebuilt.Outputs[I].OutputFilePath);
                REQUIRE(Expected!=Original[I] && Read(Scaled.Outputs[I].OutputFilePath)==Expected);
            }
            std::printf("Mesh bundle rollback verified after blocked primary replacement\n");
        }
        else
        {
            Fs::rename(Root / "Held",Primary);
        }
    }
    const auto Restored = Cook();
    REQUIRE(Restored.bSucceeded && Restored.Outputs.size()==3 && Clean());
    for (std::size_t I=0; I<3; ++I)
        REQUIRE(Restored.Outputs[I].bDdcStepBHit && Read(Restored.Outputs[I].OutputFilePath)==Original[I]);
    for (const auto& Entry : Fs::directory_iterator(Options.DdcDirectory / "MeshStepB"))
    {
        auto Bad = Read(Entry.path());
        REQUIRE(Bad.size()>32);
        Bad[Bad.size()-20] ^= std::byte{1};
        REQUIRE(WriteFile(Entry.path(),Bad));
    }
    const auto Repaired = Cook();
    REQUIRE(Repaired.bSucceeded && Repaired.Outputs.size()==3);
    for (std::size_t I=0; I<3; ++I)
        REQUIRE(!Repaired.Outputs[I].bDdcStepBHit && Read(Repaired.Outputs[I].OutputFilePath)==Original[I]);
    return 0;
}

int TestMeshMaterialSlots(const std::filesystem::path& Root, bool Skinned)
{
    using namespace Maho;
    using namespace Maho::AssetCompiler;
    const auto Raw = Root / "SlotInputs";
    const auto Cooked = Root / "SlotOutputs";
    const auto Source = Raw / (Skinned ? "Split.glb" : "Panels.obj");
    const auto Sidecar = Raw / (Skinned ? "Split.glb.meta" : "Panels.obj.meta");
    REQUIRE(Skinned ? GenerateTestRiggedGlb(Source, true) : GeneratePanelMesh(Source));
    FCompileOptions Options{};
    Options.DdcDirectory = Root / "SlotCache";
    Options.bEnableCompression = false;
    const auto Compile = [&] { return CompileSingleFile(Source, Raw, Cooked, Options); };
    std::vector<FMeshMaterialSlot> Expected;
    const auto CheckCook = [&](bool ExpectCache) -> int
    {
        const auto Result = Compile();
        if (!Result.bSucceeded) { std::fprintf(stderr, "Slot cook: %s\n", Result.Error.c_str()); }
        REQUIRE(Result.bSucceeded);
        const auto Type = Skinned ? EAssetType::SkeletalMesh : EAssetType::StaticMesh;
        const auto It = std::find_if(Result.Outputs.begin(), Result.Outputs.end(),
            [Type](const auto& Output) { return Output.AssetType == Type; });
        REQUIRE(It != Result.Outputs.end() && It->bDdcStepBHit == ExpectCache);
        std::ifstream F(It->OutputFilePath, std::ios::binary);
        std::vector<std::byte> Image(static_cast<std::size_t>(It->OutputBytes));
        REQUIRE(F.read(reinterpret_cast<char*>(Image.data()), static_cast<std::streamsize>(Image.size())));
        FAssetHeader Header{};
        REQUIRE(ParseAssetHeader(Image, Header, Image.size()) && Header.SchemaVersion == KMeshSchemaVersion);
        const auto Chunk = [&](EAssetChunkKind Kind, std::uint32_t Level) -> std::span<const std::byte>
        {
            for (const auto& C : Header.Chunks)
            {
                if (C.Kind == Kind && C.LevelIndex == Level && C.Compression == EAssetCompressionType::None)
                {
                    return std::span<const std::byte>(Image).subspan(
                        static_cast<std::size_t>(C.FileOffset), static_cast<std::size_t>(C.CompressedSize));
                }
            }
            return {};
        };
        FMeshAssetMeta Meta{};
        REQUIRE(DeserializeMeshMeta(Chunk(EAssetChunkKind::Metadata, 0), Meta));
        REQUIRE(Meta.bIsSkinned == Skinned && !Meta.Lods.empty());
        if (!Skinned)
        {
            REQUIRE(Meta.Lods.size() >= 2 && Meta.Lods.back().IndexCount < Meta.Lods.front().IndexCount);
        }
        if (Expected.empty())
        {
            // Importers can add unused slots. Get their actual ordering on the first cook.
            REQUIRE(TestMeshMetaRejection(Meta) == 0);
            Expected = Meta.MaterialSlots;
            for (const auto& Slot : Expected) { REQUIRE(!Slot.DefaultMaterial.IsValid()); }
        }
        REQUIRE(Meta.MaterialSlots == Expected);
        std::vector<FAssetGuid> Dependencies;
        if (Skinned)
        {
            REQUIRE(Meta.SkeletonGuid.IsValid());
            Dependencies.push_back(Meta.SkeletonGuid);
        }
        for (const auto& Slot : Expected)
        {
            if (Slot.DefaultMaterial.IsValid()
                && std::find(Dependencies.begin(), Dependencies.end(), Slot.DefaultMaterial) == Dependencies.end())
            {
                Dependencies.push_back(Slot.DefaultMaterial);
            }
        }
        std::sort(Dependencies.begin(), Dependencies.end());
        std::sort(Header.Dependencies.begin(), Header.Dependencies.end());
        REQUIRE(Header.Dependencies == Dependencies);
        for (const auto& Lod : Meta.Lods)
        {
            FMeshletPayload Clusters{};
            REQUIRE(DeserializeMeshlets(Chunk(EAssetChunkKind::Meshlets, Lod.LodIndex), Clusters));
            const auto Payload = Chunk(EAssetChunkKind::MeshLod, Lod.LodIndex);
            if (Skinned)
            {
                FSkinnedMeshLodPayload Data{};
                REQUIRE(DeserializeSkinnedMeshLod(Payload, Data));
                REQUIRE(CheckSectionGeometry(Meta, Lod, Data, Clusters) == 0);
            }
            else
            {
                FStaticMeshLodPayload Data{};
                REQUIRE(DeserializeStaticMeshLod(Payload, Data));
                REQUIRE(CheckSectionGeometry(Meta, Lod, Data, Clusters) == 0);
            }
        }
        return 0;
    };

    REQUIRE(CheckCook(false) == 0);
    const auto Stone = FAssetGuid::FromPath("/Content/Stone.masset");
    const auto Glass = FAssetGuid::FromPath("/Content/Glass.masset");
    for (const auto Other : {Glass, Stone})
    {
        std::string Defaults;
        for (auto& Slot : Expected)
        {
            if (!Defaults.empty()) { Defaults += ","; }
            if (Slot.Name == "Stone") { Slot.DefaultMaterial = Stone; }
            if (Slot.Name == "Glass") { Slot.DefaultMaterial = Other; }
            Defaults += Slot.DefaultMaterial.IsValid() ? "\"" + Slot.DefaultMaterial.ToString() + "\"" : "null";
        }
        REQUIRE(WriteTextFile(Sidecar, "{\"defaultMaterials\":[" + Defaults + "]}"));
        REQUIRE(CheckCook(false) == 0); // A slot-only edit invalidates the bundle cache.
        REQUIRE(CheckCook(true) == 0);
        if (!Skinned && Other == Glass)
        {
            // Change only the external library, retaining its byte length. OBJ faces
            // follow material names, while the sidecar defaults stay at their indices.
            REQUIRE(WriteTextFile(Raw / "Panels.mtl",
                "newmtl Glass\nKd 0 1 0\nnewmtl Stone\nKd 1 0 0\n"));
            for (auto& Slot : Expected)
            {
                if (Slot.Name == "Stone") { Slot.Name = "Glass"; }
                else if (Slot.Name == "Glass") { Slot.Name = "Stone"; }
            }
            REQUIRE(CheckCook(false) == 0);
            REQUIRE(CheckCook(true) == 0);
        }
    }
    REQUIRE(WriteTextFile(Sidecar, R"({"defaultMaterials":["invalid"]})"));
    REQUIRE(!Compile().bSucceeded);
    REQUIRE(WriteTextFile(Sidecar, R"({"defaultMaterials":["00000000000000000000000000000000"]})"));
    REQUIRE(!Compile().bSucceeded);
    const auto Self = Stone.ToString();
    REQUIRE(WriteTextFile(Sidecar, "{\"guid\":\"" + Self + "\",\"defaultMaterials\":[\"" + Self + "\"]}"));
    REQUIRE(!Compile().bSucceeded);
    std::string TooMany = "null";
    for (std::size_t I = 0; I < Expected.size(); ++I) { TooMany += ",null"; }
    REQUIRE(WriteTextFile(Sidecar, "{\"defaultMaterials\":[" + TooMany + "]}"));
    REQUIRE(!Compile().bSucceeded);
    return 0;
}

/// @brief Generates a valid stereo 44.1 kHz 16-bit PCM `.wav` (12,000 frames -> 3 streaming pages @ 4096).
bool GenerateTestWav(const std::filesystem::path& Path, std::uint32_t SampleRate,
    std::uint16_t Channels, std::uint32_t FrameCount)
{
    const std::uint32_t DataBytes = FrameCount * Channels * 2u;
    std::vector<std::byte> Wav;
    Wav.reserve(44u + DataBytes);
    auto WriteTag = [&](const char Tag[4])
    {
        for (int I = 0; I < 4; ++I) { Wav.push_back(static_cast<std::byte>(Tag[I])); }
    };
    WriteTag("RIFF");
    AppendU32LE(Wav, 36u + DataBytes);
    WriteTag("WAVE");
    WriteTag("fmt ");
    AppendU32LE(Wav, 16u);
    AppendU16LE(Wav, 1u); // PCM
    AppendU16LE(Wav, Channels);
    AppendU32LE(Wav, SampleRate);
    AppendU32LE(Wav, SampleRate * Channels * 2u);
    AppendU16LE(Wav, static_cast<std::uint16_t>(Channels * 2u));
    AppendU16LE(Wav, 16u);
    WriteTag("data");
    AppendU32LE(Wav, DataBytes);

    for (std::uint32_t F = 0; F < FrameCount; ++F)
    {
        const double T = static_cast<double>(F) / static_cast<double>(SampleRate);
        const std::int16_t Sample = static_cast<std::int16_t>(
            std::sin(2.0 * 3.1415926535 * 440.0 * T) * 16000.0);
        for (std::uint16_t C = 0; C < Channels; ++C)
        {
            AppendU16LE(Wav, static_cast<std::uint16_t>(Sample));
        }
    }
    return WriteFile(Path, Wav);
}

/// @brief Custom factory to prove Decode runs on `AssetIO` background thread and Finalize runs on Main thread.
class FThreadVerifyingTextureFactory final : public Maho::IAssetFactory
{
public:
    explicit FThreadVerifyingTextureFactory(std::thread::id InMainTid) : MainTid(InMainTid) {}

    class FCustomTextureAsset final : public Maho::IAssetObject
    {
    public:
        FCustomTextureAsset(Maho::FAssetHeader H, std::vector<Maho::FAssetChunkData>&& C,
            Maho::FTextureAssetMeta M)
            : Header(std::move(H)), Chunks(std::move(C)), Meta(std::move(M)) {}

        [[nodiscard]] Maho::FAssetGuid GetGuid() const noexcept override { return Header.Guid; }
        [[nodiscard]] Maho::EAssetType GetAssetType() const noexcept override { return Header.AssetType; }
        [[nodiscard]] std::uint64_t GetMemoryFootprintBytes() const noexcept override
        {
            std::uint64_t Sum = sizeof(FCustomTextureAsset);
            for (const auto& C : Chunks) { Sum += C.Bytes.size(); }
            return Sum;
        }
        [[nodiscard]] const Maho::FAssetHeader& GetHeader() const noexcept override { return Header; }
        [[nodiscard]] const Maho::FAssetChunkData* FindChunk(Maho::EAssetChunkKind Kind,
            std::uint16_t Level) const noexcept override
        {
            for (const auto& C : Chunks) { if (C.Kind == Kind && C.LevelIndex == Level) { return &C; } }
            return nullptr;
        }
        [[nodiscard]] std::span<const Maho::FAssetChunkData> GetResidentChunks() const noexcept override { return Chunks; }

        void AppendChunk(const Maho::FAssetChunkData& C)
        {
            for (auto& Existing : Chunks)
            {
                if (Existing.Kind == C.Kind && Existing.LevelIndex == C.LevelIndex) { Existing = C; return; }
            }
            Chunks.push_back(C);
        }

        Maho::FAssetHeader                 Header;
        std::vector<Maho::FAssetChunkData> Chunks;
        Maho::FTextureAssetMeta            Meta;
        bool                               bFinalizedOnMain = false;
    };

    std::shared_ptr<Maho::IAssetObject> DecodeOnIOThread(const Maho::FAssetHeader& Header,
        std::vector<Maho::FAssetChunkData>&& InitialChunks, std::string& OutError) override
    {
        DecodeThreadId.store(std::hash<std::thread::id>{}(std::this_thread::get_id()));
        bDecodedOffMainThread.store(std::this_thread::get_id() != MainTid);
        Maho::FTextureAssetMeta Meta{};
        bool bFoundMeta = false;
        for (const auto& C : InitialChunks)
        {
            if (C.Kind == Maho::EAssetChunkKind::Metadata)
            {
                if (!Maho::DeserializeTextureMeta(C.Bytes, Meta))
                {
                    OutError = "DeserializeTextureMeta failed";
                    return nullptr;
                }
                bFoundMeta = true;
                break;
            }
        }
        if (!bFoundMeta) { OutError = "missing texture metadata chunk"; return nullptr; }
        return std::make_shared<FCustomTextureAsset>(Header, std::move(InitialChunks), std::move(Meta));
    }

    bool FinalizeOnMainThread(Maho::IAssetObject& Asset, std::string&) override
    {
        bFinalizedOnMainThread.store(std::this_thread::get_id() == MainTid);
        if (auto* Tex = dynamic_cast<FCustomTextureAsset*>(&Asset))
        {
            Tex->bFinalizedOnMain = (std::this_thread::get_id() == MainTid);
        }
        return true;
    }

    void OnChunkStreamedOnMainThread(Maho::IAssetObject& Asset, const Maho::FAssetChunkData& Chunk) override
    {
        if (std::this_thread::get_id() == MainTid)
        {
            StreamedChunkCountOnMain.fetch_add(1u);
            if (auto* Tex = dynamic_cast<FCustomTextureAsset*>(&Asset))
            {
                Tex->AppendChunk(Chunk);
            }
            if (EvictOnChunk)
            {
                auto Service = Maho::GetAssetService();
                Evicted = Service && Service->TryEvictUnreferenced(Asset.GetGuid());
            }
        }
    }

    std::thread::id          MainTid;
    std::atomic<std::size_t> DecodeThreadId{ 0 };
    std::atomic<bool>        bDecodedOffMainThread{ false };
    std::atomic<bool>        bFinalizedOnMainThread{ false };
    std::atomic<std::size_t> StreamedChunkCountOnMain{ 0 };
    bool EvictOnChunk = false;
    bool Evicted = false;
};

int TestCellOwnership()
{
    using namespace Maho;
    using namespace std::chrono_literals;
    std::promise<void> Started, Resume;
    auto StartedSignal = Started.get_future();
    auto ResumeSignal = Resume.get_future();
    std::atomic<bool> TimedOut{false};
    std::vector<FEntity> Owned;
    std::size_t Released = 0;
    constexpr auto Dim = ESpaceDimType::Space3D;
    TSceneFeature<Dim> Scene({.bWorldPartition = true});
    TGameplayWorld<Dim> World;
    REQUIRE(World.Initialize() && World.AttachExternalFeature(&Scene));
    auto& Reg = World.GetRegistry();
    const auto Sentinel = Reg.CreateEntityInPartition(1);
    Reg.SetPartitionGroupActive(2, false);
    REQUIRE(Sentinel.IsValid());
    auto* Bridge = Scene.GetStreamingBridge();
    auto* Partition = Scene.GetPartition();
    REQUIRE(Bridge && Partition);
    FGridDesc Grid{};
    Grid.Name = "Ownership";
    Grid.AxisPlane = EPartitionAxisPlaneType::XZ_Horizontal;
    Grid.CellSize = 100;
    Grid.LoadingRange = 200;
    FCellDescriptor A{}, B{};
    A.Bounds = {{0, -50, 0}, {100, 50, 100}};
    B.Key.CoordX = 1;
    B.Bounds = {{100, -50, 0}, {200, 50, 100}};
    FStreamingSourceDesc Source{};
    Source.Name = "Observer";
    Source.Location = {90, 0, 50};
    REQUIRE(Partition->RegisterGrid(Grid) && Partition->RegisterCell(A));
    Partition->SetStreamingSources({&Source, 1});
    auto Capture = std::make_shared<int>(1);
    std::weak_ptr<int> Retained = Capture;
    Bridge->SetCellLoader([Token = std::move(Capture), &Started, &ResumeSignal, &TimedOut](
        const FCellKey&, const FCellDescriptor&, FCellLoadedPayload&)
    {
        Started.set_value();
        TimedOut.store(ResumeSignal.wait_for(5s) != std::future_status::ready);
        return *Token == 1;
    });
    Bridge->SetCellMaterializer([&Owned](const FCellKey&, FChunkGroupId Group,
        IECSRegistry& Registry, const FCellLoadedPayload&)
    {
        Owned.push_back(Registry.CreateEntityInPartition(Group));
        return Owned.back().IsValid();
    });
    Bridge->SetCellAfterUnloadCallback([&Released](const FCellKey&, FChunkGroupId, IECSRegistry&) { ++Released; });
    REQUIRE(World.Tick({}) == EGameplayTickResult::Success);
    REQUIRE(StartedSignal.wait_for(5s) == std::future_status::ready);
    // Replacing the loader and posting another request cannot wait on the first callback.
    Bridge->SetCellLoader([](const FCellKey&, const FCellDescriptor&, FCellLoadedPayload&) { return true; });
    REQUIRE(Partition->RegisterCell(B));
    REQUIRE(World.Tick({}) == EGameplayTickResult::Success);
    REQUIRE(Bridge->GetPendingAsyncLoadCount() == 2 && !Retained.expired());
    Resume.set_value();
    Bridge->FlushAsyncCellLoads();
    REQUIRE(!TimedOut.load() && Retained.expired());
    REQUIRE(Owned.size() == 2 && Reg.IsAlive(Owned[0]) && Reg.IsAlive(Owned[1]));
    REQUIRE(Reg.IsAlive(Sentinel) && Reg.IsPartitionGroupActive(1) && !Reg.IsPartitionGroupActive(2));
    REQUIRE(World.Tick({}) == EGameplayTickResult::Success);
    REQUIRE(Bridge->PromoteToGlobalGroup(Owned[0]));
    REQUIRE(World.DetachExternalFeature(&Scene));
    REQUIRE(Released == 2 && !Reg.IsAlive(Owned[1]) && Reg.IsAlive(Owned[0]));
    REQUIRE(Reg.IsAlive(Sentinel) && Reg.IsPartitionGroupActive(1) && !Reg.IsPartitionGroupActive(2));

    REQUIRE(World.AttachExternalFeature(&Scene));
    Partition = Scene.GetPartition();
    Bridge = Scene.GetStreamingBridge();
    REQUIRE(Partition && Bridge && Partition->RegisterGrid(Grid) && Partition->RegisterCell(A));
    Partition->SetStreamingSources({&Source, 1});
    REQUIRE(World.Tick({}) == EGameplayTickResult::Success);
    REQUIRE(Bridge->FindCellChunkGroup(A.Key) > 2);
    Source.Location = {5000, 0, 0};
    Partition->SetStreamingSources({&Source, 1});
    REQUIRE(World.Tick({}) == EGameplayTickResult::Success);
    REQUIRE(Bridge->FindCellChunkGroup(A.Key) == KGlobalChunkGroup);
    REQUIRE(Reg.IsAlive(Sentinel) && Reg.IsAlive(Owned[0]) && Released == 2);
    return 0;
}

class FAssetPipelineTestApp final : public Maho::FEngineBase
{
protected:
    unsigned GetWorkerCount() const noexcept override { return 2; }

    int OnRun() override
    {
        REQUIRE(TestCellOwnership() == 0);
        const std::thread::id MainTid = std::this_thread::get_id();

        auto VFS   = Maho::GetVFS();
        auto Asset = Maho::GetAssetService();
        REQUIRE(static_cast<bool>(VFS));
        REQUIRE(static_cast<bool>(Asset));
        REQUIRE(Asset->IsAsyncIOActive()); // Dedicated AssetIO thread MUST be running!

        // Create isolated temp workspace (avoiding Windows MAX_PATH and weird system temp ACLs)
        const auto Stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        const std::filesystem::path Root = std::filesystem::current_path()
            / ("_maho_asset_test_" + std::to_string(Stamp));
        {
            std::error_code MkEc;
            std::filesystem::create_directories(Root, MkEc);
        }
        const std::filesystem::path SrcDir     = Root / "RawDCC";
        const std::filesystem::path OutWinDir  = Root / "CookedWindows";
        const std::filesystem::path OutAndDir  = Root / "CookedAndroid";
        const std::filesystem::path DdcDir     = Root / "DDC";
        const std::filesystem::path WinPakPath = Root / "GameContent_Win.mpak";
        const std::filesystem::path AndPakPath = Root / "GameContent_Android.mpak";

        struct FCleanupGuard
        {
            std::filesystem::path Dir;
            ~FCleanupGuard()
            {
                std::error_code Ec;
                std::filesystem::remove_all(Dir, Ec);
            }
        } Cleanup{ Root };

        REQUIRE(TestMeshMaterialSlots(Root, false) == 0);
        REQUIRE(TestMeshMaterialSlots(Root, true) == 0);
        REQUIRE(TestStaticMeshNodes(Root) == 0);

        // ── 1. Generate real DCC fixtures ────────────────────────────────────────────────────
        REQUIRE(GenerateTestTga(SrcDir / "Textures" / "Albedo.tga", 64, 64));
        REQUIRE(GenerateTestObjSphere(SrcDir / "Meshes" / "Sphere.obj", 12, 16));
        REQUIRE(GenerateTestRiggedGlb(SrcDir / "Characters" / "Hero.glb"));
        const auto RigMeta = SrcDir / "Characters" / "Hero.glb.meta";
        REQUIRE(WriteTextFile(RigMeta, R"({"scaleFactor":0.5})"));
        REQUIRE(GenerateTestWav(SrcDir / "Audio" / "Theme.wav", 44100, 2, 12000));
        REQUIRE(WriteTextFile(SrcDir / "Data" / "Config.json",
            "{\"$type\":\"FGameConfigData\",\"$version\":1,\"maxPlayers\":64,\"map\":\"Island\"}"));

        // ── 2. Single-pass Compile for Windows (BC7 + MeshOpt LODs + Meshlets + Rig + Audio) ─
        Maho::AssetCompiler::FCompileOptions WinOpts{};
        WinOpts.TargetPlatform    = Maho::EAssetTargetPlatform::Windows;
        WinOpts.DdcDirectory      = DdcDir;
        WinOpts.bWriteSidecarMeta = true;
        WinOpts.bEnableCompression = true;
        WinOpts.VirtualRoot       = "/Content";

        const auto WinSum1 = Maho::AssetCompiler::CompileDirectory(SrcDir, OutWinDir, WinOpts, WinPakPath);
        REQUIRE(WinSum1.bSucceeded);
        REQUIRE(WinSum1.SourceFilesProcessed == 5u);
        // 5 sources -> Albedo(Texture) + Sphere(StaticMesh) + Hero(SkeletalMesh + Skeleton + Anim_0)
        //              + Theme(AudioClip) + Config(DataAsset) = 7 cooked `.masset` files!
        REQUIRE(WinSum1.AssetsProduced == 7u);
        REQUIRE(WinSum1.DdcStepBHits == 0u);
        REQUIRE(std::filesystem::is_regular_file(SrcDir / "Textures/Albedo.tga.meta"));
        REQUIRE(std::filesystem::is_regular_file(WinPakPath));

        // Second compile with identical inputs MUST hit Step B DDC for every asset!
        const auto WinSum2 = Maho::AssetCompiler::CompileDirectory(SrcDir, OutWinDir, WinOpts);
        REQUIRE(WinSum2.bSucceeded);
        REQUIRE(WinSum2.AssetsProduced == 7u);
        REQUIRE(WinSum2.DdcStepBHits == 7u);

        // A units-only edit invalidates the entire mesh/skeleton/clip bundle.
        for (const bool Restore : {false, true})
        {
            REQUIRE(WriteTextFile(RigMeta, Restore ? R"({"scaleFactor":0.5})" : R"({"scaleFactor":1})"));
            const auto Rig = Maho::AssetCompiler::CompileSingleFile(SrcDir / "Characters/Hero.glb",
                SrcDir, OutWinDir, WinOpts);
            REQUIRE(Rig.bSucceeded && Rig.Outputs.size()==3);
            for (const auto& Item : Rig.Outputs) { REQUIRE(Item.bDdcStepBHit==Restore); }
        }

        // Cross-platform compile for Android (ASTC 4x4) MUST reuse Step A DDC for Texture!
        Maho::AssetCompiler::FCompileOptions AndOpts = WinOpts;
        AndOpts.TargetPlatform = Maho::EAssetTargetPlatform::Android;
        const auto AndSum = Maho::AssetCompiler::CompileDirectory(SrcDir, OutAndDir, AndOpts, AndPakPath);
        if (!AndSum.bSucceeded)
        {
            for (const auto& E : AndSum.Errors) { std::fprintf(stderr, "AndSum ERR: %s\n", E.c_str()); }
        }
        REQUIRE(AndSum.bSucceeded);
        REQUIRE(AndSum.AssetsProduced == 7u);
        bool bAndroidTexReusedStepA = false;
        for (const auto& Out : AndSum.Outputs)
        {
            if (Out.AssetType == Maho::EAssetType::Texture)
            {
                REQUIRE(Out.bDdcStepAHit);
                REQUIRE(!Out.bDdcStepBHit);
                bAndroidTexReusedStepA = true;
            }
        }
        REQUIRE(bAndroidTexReusedStepA);

        // ── 3. Mount Windows `.mpak` into VFS & run header-only ScanContentRoot ──────────────
        const auto WinPakMount = VFS->MountPak("/Content", WinPakPath.string(), 10);
        REQUIRE(WinPakMount.IsValid());

        const std::uint64_t PakFileSize = std::filesystem::file_size(WinPakPath);
        const std::size_t Scanned = Asset->ScanContentRoot("/Content");
        REQUIRE(Scanned == 7u);
        REQUIRE(Asset->GetRegisteredAssetCount() == 7u);
        // Header-only scan MUST read strictly less than the full `.mpak` bulk payload!
        REQUIRE(Asset->GetStats().TotalBytesReadFromVFS < PakFileSize);

        // ── 4. Register custom Texture factory & verify real AssetIO background thread ───────
        auto TexFactory = std::make_shared<FThreadVerifyingTextureFactory>(MainTid);
        REQUIRE(Asset->RegisterFactory(Maho::EAssetType::Texture, TexFactory));

        // Progressive Texture streaming: load Metadata + Tail Mip (Mip 6: 1x1) first
        Maho::FAssetLoadOptions ProgOpts{};
        ProgOpts.bLoadAllChunks = false;

        std::atomic<bool> bTexReadyCb{ false };
        const Maho::FAssetHandle TexHandle = Asset->LoadAsyncByPath("/Content/Textures/Albedo.masset",
            ProgOpts,
            [&](const Maho::FAssetLoadCompletion& Comp)
            {
                if (std::this_thread::get_id() == MainTid && Comp.State == Maho::EAssetLoadState::Ready)
                {
                    bTexReadyCb.store(true);
                }
            });
        REQUIRE(TexHandle.IsValid());
        Asset->FlushAsyncLoads();
        REQUIRE(bTexReadyCb.load());
        REQUIRE(TexFactory->bDecodedOffMainThread.load());
        REQUIRE(TexFactory->bFinalizedOnMainThread.load());

        auto TexObj = std::dynamic_pointer_cast<FThreadVerifyingTextureFactory::FCustomTextureAsset>(
            Asset->GetAsset(TexHandle));
        REQUIRE(TexObj != nullptr);
        REQUIRE(TexObj->bFinalizedOnMain);
        REQUIRE(TexObj->Meta.Width == 64u && TexObj->Meta.Height == 64u);
        REQUIRE(TexObj->Meta.MipCount == 7u); // 64, 32, 16, 8, 4, 2, 1
        REQUIRE(TexObj->Meta.Format == Maho::EAssetTextureFormat::BC7_SRGB);
        // Only tail mip (level 6) should be resident initially; Mip 0 not yet resident!
        REQUIRE(TexObj->FindChunk(Maho::EAssetChunkKind::TextureMip, 6u) != nullptr);
        REQUIRE(TexObj->FindChunk(Maho::EAssetChunkKind::TextureMip, 0u) == nullptr);

        // Stream Mip 0 progressively via `RequestChunkAsync` on `AssetIO`
        bool bMip0Streamed = false;
        const auto MipReq = Asset->RequestChunkAsync(TexHandle, Maho::EAssetChunkKind::TextureMip, 0u,
            Maho::EAssetLoadPriority::High,
            [&](const Maho::FAssetChunkCompletion& C)
            {
                // 64x64 BC7 = 16x16 blocks * 16 bytes = 4096 bytes
                bMip0Streamed = (C.bSucceeded && C.LevelIndex == 0u && C.Chunk.Bytes.size() == 4096u);
            });
        REQUIRE(MipReq.IsValid());
        Asset->FlushAsyncLoads();
        REQUIRE(bMip0Streamed);
        REQUIRE(TexFactory->StreamedChunkCountOnMain.load() == 1u);
        REQUIRE(TexObj->FindChunk(Maho::EAssetChunkKind::TextureMip, 0u) != nullptr);

        // Verify Android ASTC 4x4 `.mpak` mounts and carries real ASTC 4x4 compressed blocks!
        const auto AndPakMount = VFS->MountPak("/ContentAndroid", AndPakPath.string(), 20);
        REQUIRE(AndPakMount.IsValid());
        {
            std::vector<std::byte> AndBytes;
            REQUIRE(VFS->ReadFile("/ContentAndroid/Textures/Albedo.masset", AndBytes));
            Maho::FAssetHeader AndHdr{};
            REQUIRE(Maho::ParseAssetHeader(AndBytes, AndHdr, AndBytes.size()));
            REQUIRE(AndHdr.TargetPlatform == Maho::EAssetTargetPlatform::Android);
            REQUIRE(AndHdr.TypeTag == "ASTC_4x4_SRGB");
            REQUIRE(AndHdr.Chunks.size() == 8u); // Metadata + 7 mip levels
        }
        REQUIRE(VFS->Unmount(AndPakMount));

        // ── 5. StaticMesh progressive LOD + Meshlet streaming ────────────────────────────────
        const Maho::FAssetHandle SphereHandle = Asset->LoadAsyncByPath(
            "/Content/Meshes/Sphere.masset", ProgOpts);
        REQUIRE(SphereHandle.IsValid());
        Asset->FlushAsyncLoads();
        auto SphereObj = Asset->GetAsset(SphereHandle);
        REQUIRE(SphereObj != nullptr);
        Maho::FMeshAssetMeta SphereMeta{};
        const auto* SphereMetaChunk = SphereObj->FindChunk(Maho::EAssetChunkKind::Metadata, 0u);
        REQUIRE(SphereMetaChunk != nullptr);
        REQUIRE(Maho::DeserializeMeshMeta(SphereMetaChunk->Bytes, SphereMeta));
        REQUIRE(!SphereMeta.bIsSkinned);
        REQUIRE(SphereMeta.Lods.size() >= 2u);
        REQUIRE(SphereMeta.Lods[0].MeshletCount > 0u);
        REQUIRE(SphereMeta.BoundingRadius > 0.9f && SphereMeta.BoundingRadius < 1.1f);
        // Coarsest LOD loaded initially; stream LOD0 + Meshlets on demand
        const std::uint16_t CoarsestLod = static_cast<std::uint16_t>(SphereMeta.Lods.size() - 1u);
        REQUIRE(SphereObj->FindChunk(Maho::EAssetChunkKind::MeshLod, CoarsestLod) != nullptr);
        REQUIRE(SphereObj->FindChunk(Maho::EAssetChunkKind::MeshLod, 0u) == nullptr);

        REQUIRE(Asset->RequestChunkAsync(SphereHandle, Maho::EAssetChunkKind::MeshLod, 0u).IsValid());
        REQUIRE(Asset->RequestChunkAsync(SphereHandle, Maho::EAssetChunkKind::Meshlets, 0u).IsValid());
        Asset->FlushAsyncLoads();

        const auto* Lod0Chunk = SphereObj->FindChunk(Maho::EAssetChunkKind::MeshLod, 0u);
        const auto* MletChunk = SphereObj->FindChunk(Maho::EAssetChunkKind::Meshlets, 0u);
        REQUIRE(Lod0Chunk != nullptr && MletChunk != nullptr);
        Maho::FStaticMeshLodPayload Lod0Payload{};
        Maho::FMeshletPayload MletPayload{};
        REQUIRE(Maho::DeserializeStaticMeshLod(Lod0Chunk->Bytes, Lod0Payload));
        REQUIRE(Maho::DeserializeMeshlets(MletChunk->Bytes, MletPayload));
        REQUIRE(Lod0Payload.Vertices.size() == SphereMeta.Lods[0].VertexCount);
        REQUIRE(Lod0Payload.Indices.size() == SphereMeta.Lods[0].IndexCount);
        REQUIRE(MletPayload.Meshlets.size() == SphereMeta.Lods[0].MeshletCount);

        // ── 6. SkeletalMesh + Automatic Skeleton Dependency + AnimationClip ──────────────────
        const Maho::FAssetHandle HeroHandle = Asset->LoadAsyncByPath("/Content/Characters/Hero.masset");
        REQUIRE(HeroHandle.IsValid());
        Asset->FlushAsyncLoads();
        auto HeroObj = Asset->GetAsset(HeroHandle);
        REQUIRE(HeroObj != nullptr);
        REQUIRE(HeroObj->GetAssetType() == Maho::EAssetType::SkeletalMesh);

        Maho::FMeshAssetMeta HeroMeta{};
        REQUIRE(Maho::DeserializeMeshMeta(
            HeroObj->FindChunk(Maho::EAssetChunkKind::Metadata, 0u)->Bytes, HeroMeta));
        REQUIRE(HeroMeta.bIsSkinned);
        REQUIRE(HeroMeta.SkeletonGuid.IsValid());

        // Skeleton dependency was automatically loaded!
        auto SkelObj = Asset->FindLoadedAsset(HeroMeta.SkeletonGuid);
        REQUIRE(SkelObj != nullptr);
        Maho::FSkeletonAssetData SkelData{};
        REQUIRE(Maho::DeserializeSkeletonData(
            SkelObj->FindChunk(Maho::EAssetChunkKind::Skeleton, 0u)->Bytes, SkelData));
        REQUIRE(SkelData.Bones.size() >= 2u);

        // Load skinned vertices and confirm normalized bone weights sum to 65535
        Maho::FSkinnedMeshLodPayload SkinnedLod{};
        REQUIRE(Maho::DeserializeSkinnedMeshLod(
            HeroObj->FindChunk(Maho::EAssetChunkKind::MeshLod, 0u)->Bytes, SkinnedLod));
        REQUIRE(SkinnedLod.Vertices.size() == 4u);
        for (const auto& V : SkinnedLod.Vertices)
        {
            const std::uint32_t WSum = V.BoneWeights[0] + V.BoneWeights[1] + V.BoneWeights[2] + V.BoneWeights[3];
            REQUIRE(WSum == 65535u);
        }

        // Load AnimationClip and verify keyframes
        const Maho::FAssetHandle AnimHandle = Asset->LoadAsyncByPath("/Content/Characters/Hero.anim_0.masset");
        REQUIRE(AnimHandle.IsValid());
        Asset->FlushAsyncLoads();
        auto AnimObj = Asset->GetAsset(AnimHandle);
        REQUIRE(AnimObj != nullptr);
        Maho::FAnimationClipMeta AnimMeta{};
        Maho::FAnimationClipTrackPayload AnimTracks{};
        REQUIRE(Maho::DeserializeAnimationMeta(
            AnimObj->FindChunk(Maho::EAssetChunkKind::Metadata, 0u)->Bytes, AnimMeta));
        REQUIRE(Maho::DeserializeAnimationTracks(
            AnimObj->FindChunk(Maho::EAssetChunkKind::AnimTrack, 0u)->Bytes, AnimTracks));
        REQUIRE(AnimMeta.ClipName == "Wave");
        REQUIRE(AnimMeta.DurationSeconds > 0.9f && AnimMeta.DurationSeconds < 1.1f);
        REQUIRE(AnimTracks.Channels.size() == 1u);
        REQUIRE(AnimTracks.Channels[0].BoneName == "UpperArm");
        REQUIRE(AnimTracks.Channels[0].RotationKeys.size() == 3u);
        // At half scale, the rest pivot must be y=.5. At the middle key
        // the arm turns 45 degrees and translates .125 in X about that pivot.
        const auto& Arm = AnimTracks.Channels[0];
        REQUIRE(AnimMeta.SkeletonGuid==HeroMeta.SkeletonGuid && Arm.BoneIndex>=0);
        REQUIRE(static_cast<std::size_t>(Arm.BoneIndex)<SkelData.Bones.size() && Arm.PositionKeys.size()==3);
        const auto& Bind = SkelData.Bones[static_cast<std::size_t>(Arm.BoneIndex)];
        REQUIRE(Bind.Name==Arm.BoneName && Bind.LocalRestPos[1]==.5f && Bind.InverseBindMat[13]==-.5f);
        REQUIRE(Bind.LocalRestScale[1]==1.f && Bind.InverseBindMat[5]==1.f && Bind.InverseBindMat[15]==1.f);
        REQUIRE(HeroMeta.BoundsMax[0]==.25f && HeroMeta.BoundsMax[1]==1.f);
        const auto& MoveKey = Arm.PositionKeys[1];
        const auto& Q = Arm.RotationKeys[1];
        REQUIRE(MoveKey.Time==.5f && Q.Time==MoveKey.Time && MoveKey.Value[0]==.125f && MoveKey.Value[1]==.5f);
        const float X = HeroMeta.BoundsMax[0] + Bind.InverseBindMat[12];
        const float Y = HeroMeta.BoundsMax[1] + Bind.InverseBindMat[13];
        const float Cos = 1.f - 2.f*Q.Value[2]*Q.Value[2], Sin = 2.f*Q.Value[2]*Q.Value[3];
        REQUIRE(std::abs((MoveKey.Value[0]+Cos*X-Sin*Y) - (.125f-.25f/std::sqrt(2.f))) < 1e-5f);
        REQUIRE(std::abs((MoveKey.Value[1]+Sin*X+Cos*Y) - (.5f+.75f/std::sqrt(2.f))) < 1e-5f);

        // ── 7. AudioClip progressive PCM page streaming ──────────────────────────────────────
        const Maho::FAssetHandle AudioHandle = Asset->LoadAsyncByPath("/Content/Audio/Theme.masset", ProgOpts);
        REQUIRE(AudioHandle.IsValid());
        Asset->FlushAsyncLoads();
        auto AudioObj = Asset->GetAsset(AudioHandle);
        REQUIRE(AudioObj != nullptr);
        Maho::FAudioClipMeta AudioMeta{};
        REQUIRE(Maho::DeserializeAudioMeta(
            AudioObj->FindChunk(Maho::EAssetChunkKind::Metadata, 0u)->Bytes, AudioMeta));
        REQUIRE(AudioMeta.SampleRate == 44100u && AudioMeta.Channels == 2u);
        REQUIRE(AudioMeta.TotalFrames == 12000u);
        REQUIRE(AudioMeta.PageCount == 3u);
        // Page 0 resident; Page 1 & 2 streamed on demand
        REQUIRE(AudioObj->FindChunk(Maho::EAssetChunkKind::AudioPcm, 0u) != nullptr);
        REQUIRE(AudioObj->FindChunk(Maho::EAssetChunkKind::AudioPcm, 2u) == nullptr);
        REQUIRE(Asset->RequestChunkAsync(AudioHandle, Maho::EAssetChunkKind::AudioPcm, 2u).IsValid());
        Asset->FlushAsyncLoads();
        const auto* Page2 = AudioObj->FindChunk(Maho::EAssetChunkKind::AudioPcm, 2u);
        REQUIRE(Page2 != nullptr);
        // Page 2 has 12000 - 8192 = 3808 stereo int16 frames = 15232 bytes
        REQUIRE(Page2->Bytes.size() == 3808u * 2u * 2u);

        // ── 8. DataAsset (JSON) verification ─────────────────────────────────────────────────
        const Maho::FAssetHandle DataHandle = Asset->LoadAsyncByPath("/Content/Data/Config.masset");
        REQUIRE(DataHandle.IsValid());
        Asset->FlushAsyncLoads();
        auto DataObj = Asset->GetAsset(DataHandle);
        REQUIRE(DataObj != nullptr);
        Maho::FDataAssetMeta DataMeta{};
        REQUIRE(Maho::DeserializeDataAssetMeta(
            DataObj->FindChunk(Maho::EAssetChunkKind::Metadata, 0u)->Bytes, DataMeta));
        REQUIRE(DataMeta.Encoding == Maho::EAssetDataEncoding::Json);
        REQUIRE(DataMeta.ReflectedTypeName == "FGameConfigData");
        const auto* Blob = DataObj->FindChunk(Maho::EAssetChunkKind::DataBlob, 0u);
        REQUIRE(Blob != nullptr);
        const std::string_view JsonText(reinterpret_cast<const char*>(Blob->Bytes.data()), Blob->Bytes.size());
        REQUIRE(JsonText.find("\"Island\"") != std::string_view::npos);

        // ── 9. Corrupt chunk hash detection & LRU eviction ───────────────────────────────────
        {
            const auto MemMount = VFS->MountMemory("/Corrupt", 50);
            REQUIRE(MemMount.IsValid());
            std::vector<std::byte> GoodBytes;
            REQUIRE(VFS->ReadFile("/Content/Data/Config.masset", GoodBytes));
            Maho::FAssetHeader GoodHdr{};
            REQUIRE(Maho::ParseAssetHeader(GoodBytes, GoodHdr, GoodBytes.size()));
            REQUIRE(!GoodHdr.Chunks.empty());
            Maho::FAssetRecord BadRec{};
            BadRec.Guid        = Maho::FAssetGuid::FromPath("/Corrupt/Bad.masset", 0xBADu);
            BadRec.AssetType   = Maho::EAssetType::DataAsset;
            BadRec.VirtualPath = "/Corrupt/Bad.masset";
            REQUIRE(Asset->RegisterAssetRecord(BadRec));
            const auto Rejected = [&](std::string_view Reason)
            {
                bool Detected = false;
                const auto BadHandle = Asset->LoadAsync(BadRec.Guid, {}, [&](const Maho::FAssetLoadCompletion& Done)
                {
                    Detected = Done.State == Maho::EAssetLoadState::Failed && !Done.Asset
                        && Done.Error.find(Reason) != std::string::npos;
                });
                Asset->FlushAsyncLoads();
                return BadHandle.IsValid() && Asset->Release(BadHandle) && Detected;
            };
            // A valid file at the wrong registry identity must fail before decoding.
            REQUIRE(VFS->WriteFile(BadRec.VirtualPath, GoodBytes));
            REQUIRE(Rejected("identity"));
            GoodHdr.Guid = BadRec.Guid;
            GoodHdr.VirtualPath = BadRec.VirtualPath;
            Maho::FAssetChunkWriteInput Damaged;
            Damaged.Kind = Maho::EAssetChunkKind::DataBlob;
            Damaged.StoredBytes = Blob->Bytes;
            REQUIRE(!Damaged.StoredBytes.empty());
            Damaged.UncompressedSize = Damaged.StoredBytes.size();
            Damaged.ContentHash64 = Maho::ComputeAssetHash64(Damaged.StoredBytes.data(), Damaged.StoredBytes.size());
            Damaged.StoredBytes.front() ^= std::byte{0xFF};
            REQUIRE(Maho::BuildAssetFileImage(GoodHdr, { &Damaged, 1 }, GoodBytes));
            REQUIRE(VFS->WriteFile(BadRec.VirtualPath, GoodBytes));
            REQUIRE(Rejected("hash"));
            REQUIRE(VFS->Unmount(MemMount));
        }

        // Release all handles & verify CollectGarbage evicts unreferenced assets cleanly
        REQUIRE(Asset->Release(TexHandle));
        REQUIRE(Asset->Release(SphereHandle));
        REQUIRE(Asset->Release(HeroHandle));
        REQUIRE(Asset->Release(AnimHandle));
        REQUIRE(Asset->Release(AudioHandle));
        REQUIRE(Asset->Release(DataHandle));
        TexObj.reset();
        SphereObj.reset();
        HeroObj.reset();
        SkelObj.reset();
        AnimObj.reset();
        AudioObj.reset();
        DataObj.reset();

        const std::size_t Evicted = Asset->CollectGarbage(0u);
        REQUIRE(Evicted >= 6u);
        REQUIRE(Asset->GetStats().ResidentAssets == 0u);

        // ── 10. WorldPartition <-> FCellAssetStreamer bridge E2E ─────────────────────────────
        {
            Maho::FCellAssetStreamer CellStreamer;
            CellStreamer.Initialize(Maho::GetServiceRegistry());

            Maho::FAssetRecord SphereRec{};
            REQUIRE(Asset->FindRecordByPath("/Content/Meshes/Sphere.masset", SphereRec));
            std::size_t Requests = 0;
            // The world owns the callbacks. Captured state above it survives every failure exit.
            constexpr auto Dim = Maho::ESpaceDimType::Space3D;
            Maho::TGameplayWorld<Dim> World;
            auto* Scene = World.AddFeature<Maho::TSceneFeature<Dim>>(
                Maho::FSceneFeatureDesc{ .bWorldPartition = true });
            REQUIRE(Scene && World.Initialize({"AssetPipeline"}));
            auto* Partition = Scene->GetPartition();
            auto* Bridge = Scene->GetStreamingBridge();
            REQUIRE(Partition && Bridge && !Scene->GetSpatialIndex());
            Maho::FGridDesc Grid{};
            Grid.Name = "Assets";
            Grid.AxisPlane = Maho::EPartitionAxisPlaneType::XZ_Horizontal;
            Grid.CellSize = 100.0;
            Grid.LoadingRange = 150.0;
            REQUIRE(Partition->RegisterGrid(Grid));
            Maho::FCellDescriptor Cell{};
            Cell.Key = { 0u, 0, 1, 0, 2 };
            Cell.Bounds = { {100.0, -50.0, 200.0}, {200.0, 50.0, 300.0} };
            REQUIRE(Partition->RegisterCell(Cell));
            Bridge->SetCellMaterializer([&CellStreamer, &Requests, Guid = SphereRec.Guid](
                const Maho::FCellKey& Key, Maho::FChunkGroupId, Maho::IECSRegistry&,
                const Maho::FCellLoadedPayload&)
            {
                const auto Acquired = CellStreamer.AcquireCellAssets(Key, { &Guid, 1 });
                Requests += Acquired;
                return Acquired == 1;
            });
            Bridge->SetCellBeforeUnloadCallback([&CellStreamer](
                const Maho::FCellKey& Key, Maho::FChunkGroupId, Maho::IECSRegistry&)
            {
                CellStreamer.ReleaseCellAssets(Key);
            });
            Maho::FStreamingSourceDesc Source{};
            Source.Name = "Observer";
            Source.Location = {150.0, 0.0, 250.0};
            Partition->SetStreamingSources({ &Source, 1 });
            REQUIRE(World.Tick({}) == Maho::EGameplayTickResult::Success);
            REQUIRE(Requests == 1u && CellStreamer.GetTrackedCellCount() == 1u);
            Asset->FlushAsyncLoads();
            REQUIRE(CellStreamer.AreCellAssetsReady(Cell.Key));
            REQUIRE(World.Tick({}) == Maho::EGameplayTickResult::Success);
            REQUIRE(Partition->GetCellState(Cell.Key) == Maho::ECellStateType::Activated);
            REQUIRE(Asset->CollectGarbage(0u) == 0u);

            Source.Location = {5000.0, 0.0, 250.0};
            Partition->SetStreamingSources({ &Source, 1 });
            REQUIRE(World.Tick({}) == Maho::EGameplayTickResult::Success);
            REQUIRE(Partition->GetCellState(Cell.Key) == Maho::ECellStateType::Unloaded);
            REQUIRE(CellStreamer.GetTrackedCellCount() == 0u);
            REQUIRE(Asset->CollectGarbage(0u) >= 1u);
        }

        // ── 11. Concurrent async streaming storm + CancelLoad + soft LRU MemoryBudget ────────
        {
            Asset->SetMemoryBudgetBytes(4096u); // Tight soft budget to exercise automatic LRU eviction
            std::vector<Maho::FAssetRecord> AllRecs;
            Asset->EnumerateRegisteredAssets(AllRecs);
            REQUIRE(AllRecs.size() >= 7u);

            // Burst-submit concurrent async loads on AssetIO
            std::atomic<std::size_t> CompletedCount{ 0 };
            std::vector<Maho::FAssetHandle> Handles;
            Handles.reserve(AllRecs.size());
            for (const auto& R : AllRecs)
            {
                if (R.VirtualPath.rfind("/Content/", 0) != 0) { continue; }
                const auto H = Asset->LoadAsync(R.Guid, {},
                    [&](const Maho::FAssetLoadCompletion& C)
                    {
                        if (C.State == Maho::EAssetLoadState::Ready)
                        {
                            CompletedCount.fetch_add(1u);
                        }
                    });
                REQUIRE(H.IsValid());
                Handles.push_back(H);
            }
            REQUIRE(Handles.size() == 7u);
            Asset->FlushAsyncLoads();
            REQUIRE(CompletedCount.load() == 7u);

            // Release all handles; next PumpCompleted enforces soft LRU budget automatically!
            for (const auto H : Handles) { REQUIRE(Asset->Release(H)); }
            (void)Asset->PumpCompleted();
            REQUIRE(Asset->GetStats().ResidentMemoryBytes <= 4096u);
            Asset->SetMemoryBudgetBytes(0u);

            // Verify CancelLoad drops stale IO completions cleanly
            const auto CancelH = Asset->LoadAsyncByPath("/Content/Textures/Albedo.masset");
            REQUIRE(CancelH.IsValid());
            (void)Asset->CancelLoad(CancelH); // May cancel while queued/loading or after fast finish
            Asset->FlushAsyncLoads();
            REQUIRE(Asset->Release(CancelH));
            (void)Asset->CollectGarbage(0u);
        }

        // The factory hook is an external call: it may retire a now-idle
        // asset before its chunk callback would otherwise be dispatched.
        Maho::FAssetRecord Record;
        REQUIRE(Asset->FindRecordByPath("/Content/Textures/Albedo.masset", Record));
        const auto ChunkOwner = Asset->LoadSync(Record.Guid);
        REQUIRE(ChunkOwner.IsValid() && Asset->GetAsset(ChunkOwner));
        bool LateChunk = false;
        TexFactory->EvictOnChunk = true;
        REQUIRE(Asset->RequestChunkAsync(ChunkOwner, Maho::EAssetChunkKind::TextureMip, 0u,
            Maho::EAssetLoadPriority::Normal, [&](const auto&) { LateChunk = true; }).IsValid());
        REQUIRE(Asset->Release(ChunkOwner));
        Asset->FlushAsyncLoads();
        REQUIRE(TexFactory->Evicted && !LateChunk && !Asset->GetAsset(ChunkOwner));

        // Unregister custom factory before shutdown (R0-3)
        Asset->UnregisterFactory(Maho::EAssetType::Texture);
        REQUIRE(VFS->Unmount(WinPakMount));
        REQUIRE(TestRigPublication(Root)==0);
        return 0;
    }
};

} // namespace

MAHO_IMPLEMENT_ENGINE(FAssetPipelineTestApp)
