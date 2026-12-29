// Copyright (c) 2026 Maho Engine contributors.
/// @file
/// @brief Pure-value binary serializer/deserializer for `.masset` v1 headers, chunk tables,
///        and built-in asset metadata payloads (Texture, StaticMesh, SkeletalMesh, Skeleton,
///        AnimationClip, AudioClip, DataAsset).
///
/// Header-only, zero third-party includes (compression/decompression is supplied by the caller).
#pragma once

#include <Asset/AssetTypes.h>

#include <algorithm>
#include <cmath>
#include <utility>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

namespace Maho
{

// ── Low-level Little-Endian Binary Writer / Reader ───────────────────────────────────────────

class FAssetBinaryWriter
{
public:
    explicit FAssetBinaryWriter(std::vector<std::byte>& InBuffer) : Buffer(InBuffer) {}

    void WriteU8(std::uint8_t V) { Buffer.push_back(static_cast<std::byte>(V)); }

    void WriteU16(std::uint16_t V)
    {
        WriteU8(static_cast<std::uint8_t>(V & 0xFFu));
        WriteU8(static_cast<std::uint8_t>((V >> 8u) & 0xFFu));
    }

    void WriteU32(std::uint32_t V)
    {
        for (unsigned Shift = 0; Shift < 32u; Shift += 8u)
        {
            WriteU8(static_cast<std::uint8_t>((V >> Shift) & 0xFFu));
        }
    }

    void WriteI32(std::int32_t V) { WriteU32(static_cast<std::uint32_t>(V)); }

    void WriteU64(std::uint64_t V)
    {
        for (unsigned Shift = 0; Shift < 64u; Shift += 8u)
        {
            WriteU8(static_cast<std::uint8_t>((V >> Shift) & 0xFFu));
        }
    }

    void WriteF32(float V)
    {
        std::uint32_t Bits = 0;
        std::memcpy(&Bits, &V, sizeof(Bits));
        WriteU32(Bits);
    }

    void WriteF64(double V)
    {
        std::uint64_t Bits = 0;
        std::memcpy(&Bits, &V, sizeof(Bits));
        WriteU64(Bits);
    }

    void WriteGuid(const FAssetGuid& G)
    {
        WriteU64(G.High);
        WriteU64(G.Low);
    }

    void WriteBytes(std::span<const std::byte> Data)
    {
        if (!Data.empty())
        {
            Buffer.insert(Buffer.end(), Data.begin(), Data.end());
        }
    }

    void WriteString(std::string_view Str)
    {
        WriteU32(static_cast<std::uint32_t>(Str.size()));
        if (!Str.empty())
        {
            const auto* Ptr = reinterpret_cast<const std::byte*>(Str.data());
            Buffer.insert(Buffer.end(), Ptr, Ptr + Str.size());
        }
    }

    template <typename T>
    void WritePodArray(std::span<const T> Items)
    {
        static_assert(std::is_trivially_copyable_v<T>, "WritePodArray requires trivially copyable T");
        WriteU32(static_cast<std::uint32_t>(Items.size()));
        if (!Items.empty())
        {
            const auto* Ptr = reinterpret_cast<const std::byte*>(Items.data());
            Buffer.insert(Buffer.end(), Ptr, Ptr + Items.size() * sizeof(T));
        }
    }

    [[nodiscard]] std::size_t Size() const noexcept { return Buffer.size(); }

private:
    std::vector<std::byte>& Buffer;
};

inline constexpr std::size_t KAssetMaxPodElements = 16u * 1024u * 1024u;

class FAssetBinaryReader
{
public:
    explicit FAssetBinaryReader(std::span<const std::byte> InBytes) : Bytes(InBytes) {}

    [[nodiscard]] std::size_t Remaining() const noexcept { return Bytes.size() - Cursor; }
    [[nodiscard]] std::size_t Position() const noexcept { return Cursor; }

    [[nodiscard]] bool ReadU8(std::uint8_t& Out) noexcept
    {
        if (Remaining() < 1u) { return false; }
        Out = static_cast<std::uint8_t>(Bytes[Cursor++]);
        return true;
    }

    [[nodiscard]] bool ReadU16(std::uint16_t& Out) noexcept
    {
        if (Remaining() < 2u) { return false; }
        Out = static_cast<std::uint16_t>(
            static_cast<std::uint16_t>(Bytes[Cursor])
            | (static_cast<std::uint16_t>(Bytes[Cursor + 1]) << 8u));
        Cursor += 2u;
        return true;
    }

    [[nodiscard]] bool ReadU32(std::uint32_t& Out) noexcept
    {
        if (Remaining() < 4u) { return false; }
        std::uint32_t V = 0;
        for (std::size_t I = 0; I < 4u; ++I)
        {
            V |= static_cast<std::uint32_t>(Bytes[Cursor + I]) << (I * 8u);
        }
        Cursor += 4u;
        Out = V;
        return true;
    }

    [[nodiscard]] bool ReadI32(std::int32_t& Out) noexcept
    {
        std::uint32_t U = 0;
        if (!ReadU32(U)) { return false; }
        Out = static_cast<std::int32_t>(U);
        return true;
    }

    [[nodiscard]] bool ReadU64(std::uint64_t& Out) noexcept
    {
        if (Remaining() < 8u) { return false; }
        std::uint64_t V = 0;
        for (std::size_t I = 0; I < 8u; ++I)
        {
            V |= static_cast<std::uint64_t>(Bytes[Cursor + I]) << (I * 8u);
        }
        Cursor += 8u;
        Out = V;
        return true;
    }

    [[nodiscard]] bool ReadF32(float& Out) noexcept
    {
        std::uint32_t Bits = 0;
        if (!ReadU32(Bits)) { return false; }
        std::memcpy(&Out, &Bits, sizeof(Out));
        return true;
    }

    [[nodiscard]] bool ReadF64(double& Out) noexcept
    {
        std::uint64_t Bits = 0;
        if (!ReadU64(Bits)) { return false; }
        std::memcpy(&Out, &Bits, sizeof(Out));
        return true;
    }

    [[nodiscard]] bool ReadGuid(FAssetGuid& Out) noexcept
    {
        return ReadU64(Out.High) && ReadU64(Out.Low);
    }

    [[nodiscard]] bool ReadBytes(std::size_t Count, std::span<const std::byte>& Out) noexcept
    {
        if (Remaining() < Count) { return false; }
        Out = Bytes.subspan(Cursor, Count);
        Cursor += Count;
        return true;
    }

    [[nodiscard]] bool ReadString(std::string& Out, std::size_t MaxLen = 1024u * 1024u)
    {
        std::uint32_t Len = 0;
        if (!ReadU32(Len) || Len > MaxLen || Remaining() < Len) { return false; }
        Out.assign(reinterpret_cast<const char*>(Bytes.data() + Cursor), Len);
        Cursor += Len;
        return true;
    }

    template <typename T>
    [[nodiscard]] bool ReadPodArray(std::vector<T>& Out, std::size_t MaxCount = KAssetMaxPodElements)
    {
        static_assert(std::is_trivially_copyable_v<T>, "ReadPodArray requires trivially copyable T");
        std::uint32_t Count = 0;
        if (!ReadU32(Count) || Count > MaxCount) { return false; }
        const std::size_t TotalBytes = static_cast<std::size_t>(Count) * sizeof(T);
        if (Remaining() < TotalBytes) { return false; }
        Out.resize(Count);
        if (TotalBytes > 0u)
        {
            std::memcpy(Out.data(), Bytes.data() + Cursor, TotalBytes);
            Cursor += TotalBytes;
        }
        return true;
    }

private:
    std::span<const std::byte> Bytes;
    std::size_t                Cursor = 0;
};

// ── `.masset` v1 Fixed Header Peek & Full Header Parse/Write ─────────────────────────────────

struct FAssetFixedHeaderInfo
{
    std::uint32_t        FormatVersion   = 0;
    EAssetType           AssetType       = EAssetType::Unknown;
    EAssetTargetPlatform TargetPlatform  = EAssetTargetPlatform::Neutral;
    std::uint32_t        SchemaVersion   = 0;
    std::uint32_t        Flags           = 0;
    FAssetGuid           Guid{};
    std::uint64_t        SourceHash64    = 0;
    std::uint32_t        TotalHeaderSize = 0;
    std::uint32_t        DependencyCount = 0;
    std::uint32_t        ChunkCount      = 0;
    std::uint32_t        Reserved        = 0;
};

/// @brief Peeks the 64-byte fixed header so VFS can issue a bounded `ReadFileRange` for the exact header.
[[nodiscard]] inline bool PeekAssetFixedHeader(std::span<const std::byte> Prefix,
    FAssetFixedHeaderInfo& OutInfo) noexcept
{
    OutInfo = FAssetFixedHeaderInfo{};
    if (Prefix.size() < KAssetFixedHeaderBytes) { return false; }
    for (std::size_t I = 0; I < KAssetFileMagic.size(); ++I)
    {
        if (Prefix[I] != KAssetFileMagic[I]) { return false; }
    }
    FAssetBinaryReader R(Prefix.subspan(4u));
    std::uint16_t TypeU16 = 0;
    std::uint16_t PlatU16 = 0;
    std::uint32_t Reserved2 = 0;
    if (!R.ReadU32(OutInfo.FormatVersion)
        || OutInfo.FormatVersion != KAssetFormatVersion
        || !R.ReadU16(TypeU16)
        || !R.ReadU16(PlatU16)
        || !R.ReadU32(OutInfo.SchemaVersion)
        || !R.ReadU32(OutInfo.Flags)
        || !R.ReadGuid(OutInfo.Guid)
        || !R.ReadU64(OutInfo.SourceHash64)
        || !R.ReadU32(OutInfo.TotalHeaderSize)
        || !R.ReadU32(OutInfo.DependencyCount)
        || !R.ReadU32(OutInfo.ChunkCount)
        || !R.ReadU32(OutInfo.Reserved)
        || !R.ReadU32(Reserved2))
    {
        return false;
    }
    if (OutInfo.TotalHeaderSize < KAssetFixedHeaderBytes
        || OutInfo.DependencyCount > KAssetMaxDependencies
        || OutInfo.ChunkCount > KAssetMaxChunks)
    {
        return false;
    }
    OutInfo.AssetType      = static_cast<EAssetType>(TypeU16);
    OutInfo.TargetPlatform = static_cast<EAssetTargetPlatform>(PlatU16);
    return true;
}

/// @brief Parses a complete `.masset` v1 header (from a header-only buffer or full file image).
///        When `TotalFileSizeBytes > 0`, also validates that every chunk lies strictly inside the file.
[[nodiscard]] inline bool ParseAssetHeader(std::span<const std::byte> HeaderBytes,
    FAssetHeader& OutHeader, std::uint64_t TotalFileSizeBytes = 0)
{
    OutHeader = FAssetHeader{};
    FAssetFixedHeaderInfo Fixed{};
    if (!PeekAssetFixedHeader(HeaderBytes, Fixed)) { return false; }
    if (HeaderBytes.size() < Fixed.TotalHeaderSize) { return false; }
    if (TotalFileSizeBytes > 0u && Fixed.TotalHeaderSize > TotalFileSizeBytes) { return false; }

    OutHeader.FormatVersion   = Fixed.FormatVersion;
    OutHeader.AssetType       = Fixed.AssetType;
    OutHeader.TargetPlatform  = Fixed.TargetPlatform;
    OutHeader.SchemaVersion   = Fixed.SchemaVersion;
    OutHeader.Flags           = Fixed.Flags;
    OutHeader.Guid            = Fixed.Guid;
    OutHeader.SourceHash64    = Fixed.SourceHash64;
    OutHeader.TotalHeaderSize = Fixed.TotalHeaderSize;

    FAssetBinaryReader R(HeaderBytes.subspan(KAssetFixedHeaderBytes,
        Fixed.TotalHeaderSize - KAssetFixedHeaderBytes));
    if (!R.ReadString(OutHeader.VirtualPath, KAssetMaxPathBytes)
        || !R.ReadString(OutHeader.TypeTag, KAssetMaxPathBytes))
    {
        return false;
    }

    OutHeader.Dependencies.resize(Fixed.DependencyCount);
    for (std::uint32_t I = 0; I < Fixed.DependencyCount; ++I)
    {
        if (!R.ReadGuid(OutHeader.Dependencies[I])) { return false; }
    }

    OutHeader.Chunks.resize(Fixed.ChunkCount);
    for (std::uint32_t I = 0; I < Fixed.ChunkCount; ++I)
    {
        FAssetChunkDesc& C = OutHeader.Chunks[I];
        std::uint16_t KindU16 = 0;
        std::uint8_t  CompU8  = 0;
        if (!R.ReadU16(KindU16)
            || !R.ReadU16(C.LevelIndex)
            || !R.ReadU8(CompU8)
            || !R.ReadU8(C.Flags)
            || !R.ReadU16(C.Reserved)
            || !R.ReadU64(C.FileOffset)
            || !R.ReadU64(C.CompressedSize)
            || !R.ReadU64(C.UncompressedSize)
            || !R.ReadU64(C.ContentHash64))
        {
            return false;
        }
        C.Kind        = static_cast<EAssetChunkKind>(KindU16);
        C.Compression = static_cast<EAssetCompressionType>(CompU8);
        if (C.FileOffset < Fixed.TotalHeaderSize) { return false; }
        if (TotalFileSizeBytes > 0u)
        {
            if (C.FileOffset > TotalFileSizeBytes
                || C.CompressedSize > TotalFileSizeBytes - C.FileOffset)
            {
                return false;
            }
        }
    }
    return true;
}

/// @brief Input chunk payload for building a `.masset` v1 binary image.
struct FAssetChunkWriteInput
{
    EAssetChunkKind        Kind             = EAssetChunkKind::Metadata;
    std::uint16_t          LevelIndex       = 0;
    EAssetCompressionType  Compression      = EAssetCompressionType::None;
    std::uint8_t           Flags            = 0;
    std::uint64_t          UncompressedSize = 0;
    std::uint64_t          ContentHash64    = 0;
    std::vector<std::byte> StoredBytes; ///< Already compressed if `Compression != None`
};

/// @brief Assembles a complete `.masset` v1 file image (header + aligned chunk payloads).
[[nodiscard]] inline bool BuildAssetFileImage(const FAssetHeader& HeaderTemplate,
    std::span<const FAssetChunkWriteInput> Chunks,
    std::vector<std::byte>& OutImage)
{
    OutImage.clear();
    if (!HeaderTemplate.Guid.IsValid()
        || HeaderTemplate.VirtualPath.size() > KAssetMaxPathBytes
        || HeaderTemplate.TypeTag.size() > KAssetMaxPathBytes
        || HeaderTemplate.Dependencies.size() > KAssetMaxDependencies
        || Chunks.size() > KAssetMaxChunks)
    {
        return false;
    }

    const std::size_t VarHeaderBytes =
        4u + HeaderTemplate.VirtualPath.size()
        + 4u + HeaderTemplate.TypeTag.size()
        + HeaderTemplate.Dependencies.size() * 16u
        + Chunks.size() * KAssetChunkDescBytes;

    // 16-byte align the payload start for SIMD/DMA friendliness.
    const std::size_t UnalignedHeaderSize = KAssetFixedHeaderBytes + VarHeaderBytes;
    const std::size_t AlignedHeaderSize   = (UnalignedHeaderSize + 15u) & ~std::size_t{ 15u };
    if (AlignedHeaderSize > 0xFFFFFFFFu) { return false; }

    std::size_t TotalPayloadBytes = 0;
    std::vector<std::uint64_t> Offsets(Chunks.size(), 0);
    std::uint64_t Cursor = static_cast<std::uint64_t>(AlignedHeaderSize);
    for (std::size_t I = 0; I < Chunks.size(); ++I)
    {
        Offsets[I] = Cursor;
        const std::uint64_t StoredLen = static_cast<std::uint64_t>(Chunks[I].StoredBytes.size());
        const std::uint64_t PaddedLen = (StoredLen + 15u) & ~std::uint64_t{ 15u };
        Cursor += PaddedLen;
        TotalPayloadBytes += static_cast<std::size_t>(PaddedLen);
    }

    OutImage.reserve(AlignedHeaderSize + TotalPayloadBytes);
    FAssetBinaryWriter W(OutImage);

    // Fixed 64-byte header (4+4+2+2+4+4 + 16 + 8 + 4+4+4+4 = 60? Wait: 4+4+2+2+4+4=20, +16=36, +8=44, +16=60 -> +4 pad = 64!)
    W.WriteBytes(KAssetFileMagic);
    W.WriteU32(KAssetFormatVersion);
    W.WriteU16(static_cast<std::uint16_t>(HeaderTemplate.AssetType));
    W.WriteU16(static_cast<std::uint16_t>(HeaderTemplate.TargetPlatform));
    W.WriteU32(HeaderTemplate.SchemaVersion);
    W.WriteU32(HeaderTemplate.Flags);
    W.WriteGuid(HeaderTemplate.Guid);
    W.WriteU64(HeaderTemplate.SourceHash64);
    W.WriteU32(static_cast<std::uint32_t>(AlignedHeaderSize));
    W.WriteU32(static_cast<std::uint32_t>(HeaderTemplate.Dependencies.size()));
    W.WriteU32(static_cast<std::uint32_t>(Chunks.size()));
    W.WriteU32(0u); // Reserved1
    W.WriteU32(0u); // Reserved2 -> brings fixed header to exact 64 bytes (KAssetFixedHeaderBytes)

    // Variable header
    W.WriteString(HeaderTemplate.VirtualPath);
    W.WriteString(HeaderTemplate.TypeTag);
    for (const FAssetGuid& Dep : HeaderTemplate.Dependencies)
    {
        W.WriteGuid(Dep);
    }
    for (std::size_t I = 0; I < Chunks.size(); ++I)
    {
        const FAssetChunkWriteInput& C = Chunks[I];
        W.WriteU16(static_cast<std::uint16_t>(C.Kind));
        W.WriteU16(C.LevelIndex);
        W.WriteU8(static_cast<std::uint8_t>(C.Compression));
        W.WriteU8(C.Flags);
        W.WriteU16(0u);
        W.WriteU64(Offsets[I]);
        W.WriteU64(static_cast<std::uint64_t>(C.StoredBytes.size()));
        W.WriteU64(C.UncompressedSize);
        W.WriteU64(C.ContentHash64);
    }
    while (OutImage.size() < AlignedHeaderSize)
    {
        OutImage.push_back(std::byte{ 0 });
    }

    // Payloads (16-byte aligned)
    for (std::size_t I = 0; I < Chunks.size(); ++I)
    {
        W.WriteBytes(Chunks[I].StoredBytes);
        while ((OutImage.size() & 15u) != 0u)
        {
            OutImage.push_back(std::byte{ 0 });
        }
    }
    return true;
}

// ── Built-in Decoded Asset Metadata / Payload Structures ─────────────────────────────────────

// 1. Texture
struct FTextureMipDesc
{
    std::uint32_t Width         = 0;
    std::uint32_t Height        = 0;
    std::uint32_t RowPitchBytes = 0;
    std::uint32_t DataSizeBytes = 0;
};

struct FTextureAssetMeta
{
    std::uint32_t                Width          = 0;
    std::uint32_t                Height         = 0;
    std::uint32_t                Channels       = 4;
    std::uint32_t                MipCount       = 1;
    EAssetTextureFormat          Format         = EAssetTextureFormat::RGBA8_UNorm;
    bool                         bSRGB          = false;
    bool                         bIsNormalMap   = false;
    std::uint16_t                TailMipLevel   = 0; ///< Smallest mip kept always-resident with metadata
    std::vector<FTextureMipDesc> Mips;
};

inline void SerializeTextureMeta(const FTextureAssetMeta& Meta, std::vector<std::byte>& Out)
{
    Out.clear();
    FAssetBinaryWriter W(Out);
    W.WriteU32(Meta.Width);
    W.WriteU32(Meta.Height);
    W.WriteU32(Meta.Channels);
    W.WriteU32(Meta.MipCount);
    W.WriteU16(static_cast<std::uint16_t>(Meta.Format));
    W.WriteU8(Meta.bSRGB ? 1u : 0u);
    W.WriteU8(Meta.bIsNormalMap ? 1u : 0u);
    W.WriteU16(Meta.TailMipLevel);
    W.WriteU16(0u);
    W.WriteU32(static_cast<std::uint32_t>(Meta.Mips.size()));
    for (const FTextureMipDesc& M : Meta.Mips)
    {
        W.WriteU32(M.Width);
        W.WriteU32(M.Height);
        W.WriteU32(M.RowPitchBytes);
        W.WriteU32(M.DataSizeBytes);
    }
}

[[nodiscard]] inline bool DeserializeTextureMeta(std::span<const std::byte> Bytes, FTextureAssetMeta& Out)
{
    Out = FTextureAssetMeta{};
    FAssetBinaryReader R(Bytes);
    std::uint16_t FmtU16 = 0;
    std::uint8_t  SrgbU8 = 0;
    std::uint8_t  NormU8 = 0;
    std::uint16_t PadU16 = 0;
    std::uint32_t Count  = 0;
    if (!R.ReadU32(Out.Width) || !R.ReadU32(Out.Height) || !R.ReadU32(Out.Channels)
        || !R.ReadU32(Out.MipCount) || !R.ReadU16(FmtU16) || !R.ReadU8(SrgbU8)
        || !R.ReadU8(NormU8) || !R.ReadU16(Out.TailMipLevel) || !R.ReadU16(PadU16)
        || !R.ReadU32(Count) || Count > 32u)
    {
        return false;
    }
    Out.Format       = static_cast<EAssetTextureFormat>(FmtU16);
    Out.bSRGB        = (SrgbU8 != 0u);
    Out.bIsNormalMap = (NormU8 != 0u);
    Out.Mips.resize(Count);
    for (std::uint32_t I = 0; I < Count; ++I)
    {
        if (!R.ReadU32(Out.Mips[I].Width) || !R.ReadU32(Out.Mips[I].Height)
            || !R.ReadU32(Out.Mips[I].RowPitchBytes) || !R.ReadU32(Out.Mips[I].DataSizeBytes))
        {
            return false;
        }
    }
    return true;
}

// 2. Static & Skeletal Mesh (Right-handed, +Y up, -Z forward)
struct FStaticMeshVertex
{
    float Position[3] = { 0.0f, 0.0f, 0.0f };
    float Normal[3]   = { 0.0f, 1.0f, 0.0f };
    float Tangent[4]  = { 1.0f, 0.0f, 0.0f, 1.0f }; ///< xyz + bitangent sign
    float UV0[2]      = { 0.0f, 0.0f };
};
static_assert(sizeof(FStaticMeshVertex) == 48 && std::is_trivially_copyable_v<FStaticMeshVertex>);

struct FSkinnedMeshVertex
{
    float         Position[3]  = { 0.0f, 0.0f, 0.0f };
    float         Normal[3]    = { 0.0f, 1.0f, 0.0f };
    float         Tangent[4]   = { 1.0f, 0.0f, 0.0f, 1.0f };
    float         UV0[2]       = { 0.0f, 0.0f };
    std::uint16_t BoneIndices[4] = { 0, 0, 0, 0 };
    std::uint16_t BoneWeights[4] = { 65535, 0, 0, 0 }; ///< Normalized UNorm16 (sum ~= 65535)
};
static_assert(sizeof(FSkinnedMeshVertex) == 64 && std::is_trivially_copyable_v<FSkinnedMeshVertex>);

inline constexpr std::uint32_t KMeshSchemaVersion = 2u;
inline constexpr std::uint32_t KMaxMeshSections = 4096u;
inline constexpr std::uint32_t KMaxMeshLods = 16u;

struct FMeshSubmeshDesc
{
    std::uint32_t IndexOffset   = 0;
    std::uint32_t IndexCount    = 0;
    std::uint32_t MaterialSlot  = 0;
    std::uint32_t MeshletOffset = 0;
    std::uint32_t MeshletCount  = 0;
};

struct FMeshLodDesc
{
    std::uint32_t                 LodIndex       = 0;
    std::uint32_t                 VertexCount    = 0;
    std::uint32_t                 IndexCount     = 0;
    std::uint32_t                 MeshletCount   = 0;
    float                         ScreenSizeHint = 1.0f;
    std::vector<FMeshSubmeshDesc> Submeshes;
};

struct FMeshAssetMeta
{
    bool                      bIsSkinned = false;
    float                     BoundsMin[3] = { 0.0f, 0.0f, 0.0f };
    float                     BoundsMax[3] = { 0.0f, 0.0f, 0.0f };
    float                     BoundingRadius = 0.0f;
    FAssetGuid                SkeletonGuid{}; ///< Valid when `bIsSkinned`
    std::vector<FMeshMaterialSlot> MaterialSlots;
    std::vector<FMeshLodDesc> Lods;
};

struct FMeshletDesc
{
    std::uint32_t VertexOffset   = 0;
    std::uint32_t TriangleOffset = 0;
    std::uint32_t VertexCount    = 0;
    std::uint32_t TriangleCount  = 0;
    float         Center[3]      = { 0.0f, 0.0f, 0.0f };
    float         Radius         = 0.0f;
};
static_assert(sizeof(FMeshletDesc) == 32 && std::is_trivially_copyable_v<FMeshletDesc>);

/// Linear COLOR_0. An absent chunk leaves the existing vertex layout and
/// material default unchanged. A present stream covers the full matching LOD.
struct FMeshColor0
{
    float R = 1.f, G = 1.f, B = 1.f, A = 1.f;
};
static_assert(sizeof(FMeshColor0) == 16 && std::is_trivially_copyable_v<FMeshColor0>);

[[nodiscard]] inline bool IsFiniteMeshColor0(const FMeshColor0& C) noexcept
{
    return std::isfinite(C.R) && std::isfinite(C.G) && std::isfinite(C.B) && std::isfinite(C.A);
}

[[nodiscard]] inline bool SerializeMeshColor0(std::span<const FMeshColor0> Values,
    std::uint32_t VertexCount, std::vector<std::byte>& Out)
{
    if (!VertexCount || VertexCount > KAssetMaxPodElements || Values.size() != VertexCount
        || !std::all_of(Values.begin(), Values.end(), IsFiniteMeshColor0)) { return false; }
    std::vector<std::byte> Bytes;
    FAssetBinaryWriter Writer(Bytes);
    Writer.WriteU32(1); // COLOR_0 version, independent of the base LOD layout
    Writer.WritePodArray<FMeshColor0>(Values);
    Out.swap(Bytes);
    return true;
}

[[nodiscard]] inline bool DeserializeMeshColor0(std::span<const std::byte> Bytes,
    std::uint32_t VertexCount, std::vector<FMeshColor0>& Out)
{
    FAssetBinaryReader Reader(Bytes);
    std::uint32_t Version{};
    std::vector<FMeshColor0> Values;
    if (!VertexCount || VertexCount > KAssetMaxPodElements || !Reader.ReadU32(Version) || Version != 1
        || !Reader.ReadPodArray<FMeshColor0>(Values, VertexCount) || Values.size() != VertexCount
        || Reader.Remaining() || !std::all_of(Values.begin(), Values.end(), IsFiniteMeshColor0)) { return false; }
    Out.swap(Values);
    return true;
}

struct FStaticMeshLodPayload
{
    std::vector<FStaticMeshVertex> Vertices;
    std::vector<std::uint32_t>     Indices;
};

struct FSkinnedMeshLodPayload
{
    std::vector<FSkinnedMeshVertex> Vertices;
    std::vector<std::uint32_t>      Indices;
};

struct FMeshletPayload
{
    std::vector<FMeshletDesc>  Meshlets;
    std::vector<std::uint32_t> MeshletVertices;
    std::vector<std::uint8_t>  MeshletTriangles;
};

/// Sections share mesh-wide slots. Each LOD covers its indices and optional
/// meshlet stream exactly once, without gaps or overlapping draw ranges.
[[nodiscard]] inline bool IsValidMeshLod(const FMeshLodDesc& Lod, std::size_t SlotCount) noexcept
{
    // Counts must fit the corresponding LOD payload's ReadPodArray limits.
    // The per-section triangle checks below also bound the meshlet count.
    if (!Lod.VertexCount || Lod.VertexCount > KAssetMaxPodElements
        || Lod.IndexCount > KAssetMaxPodElements || Lod.Submeshes.empty()
        || Lod.Submeshes.size() > KMaxMeshSections || !std::isfinite(Lod.ScreenSizeHint)) { return false; }
    std::uint32_t Indices = 0;
    std::uint32_t Meshlets = 0;
    for (const auto& Sub : Lod.Submeshes)
    {
        if (Sub.MaterialSlot >= SlotCount || !Sub.IndexCount || Sub.IndexCount % 3u
            || Sub.IndexOffset != Indices || Sub.IndexCount > Lod.IndexCount - Indices
            || Sub.MeshletOffset != Meshlets || Sub.MeshletCount > Lod.MeshletCount - Meshlets
            || (Lod.MeshletCount && !Sub.MeshletCount) || Sub.MeshletCount > Sub.IndexCount / 3u)
        {
            return false;
        }
        Indices += Sub.IndexCount;
        Meshlets += Sub.MeshletCount;
    }
    if (Indices != Lod.IndexCount || Meshlets != Lod.MeshletCount) { return false; }
    return true;
}

[[nodiscard]] inline bool IsValidMeshMeta(const FMeshAssetMeta& Meta) noexcept
{
    if (Meta.MaterialSlots.empty() || Meta.MaterialSlots.size() > KMaxMeshMaterialSlots
        || Meta.Lods.empty() || Meta.Lods.size() > KMaxMeshLods
        || (Meta.bIsSkinned && !Meta.SkeletonGuid.IsValid())
        || !std::isfinite(Meta.BoundingRadius) || Meta.BoundingRadius < 0.0f) { return false; }
    for (int Axis = 0; Axis < 3; ++Axis)
    {
        if (!std::isfinite(Meta.BoundsMin[Axis]) || !std::isfinite(Meta.BoundsMax[Axis])
            || Meta.BoundsMin[Axis] > Meta.BoundsMax[Axis]) { return false; }
    }
    for (const auto& Slot : Meta.MaterialSlots)
    {
        if (Slot.Name.empty() || Slot.Name.size() > 512u) { return false; }
    }
    for (std::size_t I = 0; I < Meta.Lods.size(); ++I)
    {
        const auto& Lod = Meta.Lods[I];
        if (Lod.LodIndex != I || !IsValidMeshLod(Lod, Meta.MaterialSlots.size())) { return false; }
    }
    return true;
}

[[nodiscard]] inline bool SerializeMeshMeta(const FMeshAssetMeta& Meta, std::vector<std::byte>& Out)
{
    Out.clear();
    if (!IsValidMeshMeta(Meta)) { return false; }
    FAssetBinaryWriter W(Out);
    W.WriteU8(KMeshSchemaVersion);
    W.WriteU8(Meta.bIsSkinned ? 1u : 0u);
    W.WriteU16(0u);
    for (int I = 0; I < 3; ++I) { W.WriteF32(Meta.BoundsMin[I]); }
    for (int I = 0; I < 3; ++I) { W.WriteF32(Meta.BoundsMax[I]); }
    W.WriteF32(Meta.BoundingRadius);
    W.WriteGuid(Meta.SkeletonGuid);
    W.WriteU32(static_cast<std::uint32_t>(Meta.MaterialSlots.size()));
    for (const auto& Slot : Meta.MaterialSlots)
    {
        W.WriteString(Slot.Name);
        W.WriteGuid(Slot.DefaultMaterial);
    }
    W.WriteU32(static_cast<std::uint32_t>(Meta.Lods.size()));
    for (const FMeshLodDesc& L : Meta.Lods)
    {
        W.WriteU32(L.LodIndex);
        W.WriteU32(L.VertexCount);
        W.WriteU32(L.IndexCount);
        W.WriteU32(L.MeshletCount);
        W.WriteF32(L.ScreenSizeHint);
        W.WriteU32(static_cast<std::uint32_t>(L.Submeshes.size()));
        for (const FMeshSubmeshDesc& Sub : L.Submeshes)
        {
            W.WriteU32(Sub.IndexOffset);
            W.WriteU32(Sub.IndexCount);
            W.WriteU32(Sub.MaterialSlot);
            W.WriteU32(Sub.MeshletOffset);
            W.WriteU32(Sub.MeshletCount);
        }
    }
    return true;
}

[[nodiscard]] inline bool DeserializeMeshMeta(std::span<const std::byte> Bytes, FMeshAssetMeta& Out)
{
    FMeshAssetMeta Meta{};
    FAssetBinaryReader R(Bytes);
    std::uint8_t Version = 0, SkinnedU8 = 0;
    std::uint16_t Pad16 = 0;
    // Legacy payloads began with a skinning flag (0 or 1).
    if (!R.ReadU8(Version) || Version != KMeshSchemaVersion || !R.ReadU8(SkinnedU8)
        || SkinnedU8 > 1u || !R.ReadU16(Pad16) || Pad16 != 0u) { return false; }
    Meta.bIsSkinned = (SkinnedU8 != 0u);
    for (int I = 0; I < 3; ++I) { if (!R.ReadF32(Meta.BoundsMin[I])) { return false; } }
    for (int I = 0; I < 3; ++I) { if (!R.ReadF32(Meta.BoundsMax[I])) { return false; } }
    if (!R.ReadF32(Meta.BoundingRadius) || !R.ReadGuid(Meta.SkeletonGuid)) { return false; }
    std::uint32_t MatCount = 0;
    if (!R.ReadU32(MatCount) || MatCount > KMaxMeshMaterialSlots) { return false; }
    Meta.MaterialSlots.resize(MatCount);
    for (std::uint32_t I = 0; I < MatCount; ++I)
    {
        auto& Slot = Meta.MaterialSlots[I];
        if (!R.ReadString(Slot.Name, 512u) || !R.ReadGuid(Slot.DefaultMaterial)) { return false; }
    }
    std::uint32_t LodCount = 0;
    if (!R.ReadU32(LodCount) || LodCount > KMaxMeshLods) { return false; }
    Meta.Lods.resize(LodCount);
    for (std::uint32_t I = 0; I < LodCount; ++I)
    {
        FMeshLodDesc& L = Meta.Lods[I];
        std::uint32_t SubCount = 0;
        if (!R.ReadU32(L.LodIndex) || !R.ReadU32(L.VertexCount) || !R.ReadU32(L.IndexCount)
            || !R.ReadU32(L.MeshletCount) || !R.ReadF32(L.ScreenSizeHint)
            || !R.ReadU32(SubCount) || SubCount > KMaxMeshSections)
        {
            return false;
        }
        L.Submeshes.resize(SubCount);
        for (std::uint32_t S = 0; S < SubCount; ++S)
        {
            if (!R.ReadU32(L.Submeshes[S].IndexOffset) || !R.ReadU32(L.Submeshes[S].IndexCount)
                || !R.ReadU32(L.Submeshes[S].MaterialSlot)
                || !R.ReadU32(L.Submeshes[S].MeshletOffset) || !R.ReadU32(L.Submeshes[S].MeshletCount))
            {
                return false;
            }
        }
    }
    if (R.Remaining() || !IsValidMeshMeta(Meta)) { return false; }
    Out = std::move(Meta);
    return true;
}

inline void SerializeStaticMeshLod(const FStaticMeshLodPayload& Lod, std::vector<std::byte>& Out)
{
    Out.clear();
    FAssetBinaryWriter W(Out);
    W.WritePodArray<FStaticMeshVertex>(Lod.Vertices);
    W.WritePodArray<std::uint32_t>(Lod.Indices);
}

[[nodiscard]] inline bool DeserializeStaticMeshLod(std::span<const std::byte> Bytes, FStaticMeshLodPayload& Out)
{
    Out = FStaticMeshLodPayload{};
    FAssetBinaryReader R(Bytes);
    return R.ReadPodArray<FStaticMeshVertex>(Out.Vertices)
        && R.ReadPodArray<std::uint32_t>(Out.Indices);
}

inline void SerializeSkinnedMeshLod(const FSkinnedMeshLodPayload& Lod, std::vector<std::byte>& Out)
{
    Out.clear();
    FAssetBinaryWriter W(Out);
    W.WritePodArray<FSkinnedMeshVertex>(Lod.Vertices);
    W.WritePodArray<std::uint32_t>(Lod.Indices);
}

[[nodiscard]] inline bool DeserializeSkinnedMeshLod(std::span<const std::byte> Bytes, FSkinnedMeshLodPayload& Out)
{
    Out = FSkinnedMeshLodPayload{};
    FAssetBinaryReader R(Bytes);
    return R.ReadPodArray<FSkinnedMeshVertex>(Out.Vertices)
        && R.ReadPodArray<std::uint32_t>(Out.Indices);
}

inline void SerializeMeshlets(const FMeshletPayload& Payload, std::vector<std::byte>& Out)
{
    Out.clear();
    FAssetBinaryWriter W(Out);
    W.WritePodArray<FMeshletDesc>(Payload.Meshlets);
    W.WritePodArray<std::uint32_t>(Payload.MeshletVertices);
    W.WritePodArray<std::uint8_t>(Payload.MeshletTriangles);
}

[[nodiscard]] inline bool DeserializeMeshlets(std::span<const std::byte> Bytes, FMeshletPayload& Out)
{
    Out = FMeshletPayload{};
    FAssetBinaryReader R(Bytes);
    return R.ReadPodArray<FMeshletDesc>(Out.Meshlets)
        && R.ReadPodArray<std::uint32_t>(Out.MeshletVertices)
        && R.ReadPodArray<std::uint8_t>(Out.MeshletTriangles);
}

// 3. Skeleton & AnimationClip
struct FSkeletonBoneDesc
{
    std::string  Name;
    std::int32_t ParentIndex         = -1;
    float        InverseBindMat[16]  = {
        1, 0, 0, 0,
        0, 1, 0, 0,
        0, 0, 1, 0,
        0, 0, 0, 1
    };
    float        LocalRestPos[3]     = { 0, 0, 0 };
    float        LocalRestRot[4]     = { 0, 0, 0, 1 }; ///< xyzw quaternion
    float        LocalRestScale[3]   = { 1, 1, 1 };
};

struct FSkeletonAssetData
{
    std::vector<FSkeletonBoneDesc> Bones;
};

inline void SerializeSkeletonData(const FSkeletonAssetData& Skel, std::vector<std::byte>& Out)
{
    Out.clear();
    FAssetBinaryWriter W(Out);
    W.WriteU32(static_cast<std::uint32_t>(Skel.Bones.size()));
    for (const FSkeletonBoneDesc& B : Skel.Bones)
    {
        W.WriteString(B.Name);
        W.WriteI32(B.ParentIndex);
        for (int I = 0; I < 16; ++I) { W.WriteF32(B.InverseBindMat[I]); }
        for (int I = 0; I < 3; ++I)  { W.WriteF32(B.LocalRestPos[I]); }
        for (int I = 0; I < 4; ++I)  { W.WriteF32(B.LocalRestRot[I]); }
        for (int I = 0; I < 3; ++I)  { W.WriteF32(B.LocalRestScale[I]); }
    }
}

[[nodiscard]] inline bool DeserializeSkeletonData(std::span<const std::byte> Bytes, FSkeletonAssetData& Out)
{
    Out = FSkeletonAssetData{};
    FAssetBinaryReader R(Bytes);
    std::uint32_t Count = 0;
    if (!R.ReadU32(Count) || Count > 4096u) { return false; }
    Out.Bones.resize(Count);
    for (std::uint32_t I = 0; I < Count; ++I)
    {
        FSkeletonBoneDesc& B = Out.Bones[I];
        if (!R.ReadString(B.Name, 512u) || !R.ReadI32(B.ParentIndex)) { return false; }
        for (int K = 0; K < 16; ++K) { if (!R.ReadF32(B.InverseBindMat[K])) { return false; } }
        for (int K = 0; K < 3; ++K)  { if (!R.ReadF32(B.LocalRestPos[K])) { return false; } }
        for (int K = 0; K < 4; ++K)  { if (!R.ReadF32(B.LocalRestRot[K])) { return false; } }
        for (int K = 0; K < 3; ++K)  { if (!R.ReadF32(B.LocalRestScale[K])) { return false; } }
    }
    return true;
}

struct FAnimVec3Key
{
    float Time     = 0.0f;
    float Value[3] = { 0.0f, 0.0f, 0.0f };
};
static_assert(sizeof(FAnimVec3Key) == 16 && std::is_trivially_copyable_v<FAnimVec3Key>);

struct FAnimQuatKey
{
    float Time     = 0.0f;
    float Value[4] = { 0.0f, 0.0f, 0.0f, 1.0f }; ///< xyzw
};
static_assert(sizeof(FAnimQuatKey) == 20 && std::is_trivially_copyable_v<FAnimQuatKey>);

struct FAnimationChannelData
{
    std::string               BoneName;
    std::int32_t              BoneIndex = -1;
    std::vector<FAnimVec3Key> PositionKeys;
    std::vector<FAnimQuatKey> RotationKeys;
    std::vector<FAnimVec3Key> ScaleKeys;
};

struct FAnimationClipMeta
{
    std::string   ClipName;
    float         DurationSeconds = 0.0f;
    float         TicksPerSecond  = 30.0f;
    std::uint32_t ChannelCount    = 0;
    FAssetGuid    SkeletonGuid{};
};

struct FAnimationClipTrackPayload
{
    std::vector<FAnimationChannelData> Channels;
};

inline void SerializeAnimationMeta(const FAnimationClipMeta& Meta, std::vector<std::byte>& Out)
{
    Out.clear();
    FAssetBinaryWriter W(Out);
    W.WriteString(Meta.ClipName);
    W.WriteF32(Meta.DurationSeconds);
    W.WriteF32(Meta.TicksPerSecond);
    W.WriteU32(Meta.ChannelCount);
    W.WriteGuid(Meta.SkeletonGuid);
}

[[nodiscard]] inline bool DeserializeAnimationMeta(std::span<const std::byte> Bytes, FAnimationClipMeta& Out)
{
    Out = FAnimationClipMeta{};
    FAssetBinaryReader R(Bytes);
    return R.ReadString(Out.ClipName, 512u)
        && R.ReadF32(Out.DurationSeconds)
        && R.ReadF32(Out.TicksPerSecond)
        && R.ReadU32(Out.ChannelCount)
        && R.ReadGuid(Out.SkeletonGuid);
}

inline void SerializeAnimationTracks(const FAnimationClipTrackPayload& Tracks, std::vector<std::byte>& Out)
{
    Out.clear();
    FAssetBinaryWriter W(Out);
    W.WriteU32(static_cast<std::uint32_t>(Tracks.Channels.size()));
    for (const FAnimationChannelData& Ch : Tracks.Channels)
    {
        W.WriteString(Ch.BoneName);
        W.WriteI32(Ch.BoneIndex);
        W.WritePodArray<FAnimVec3Key>(Ch.PositionKeys);
        W.WritePodArray<FAnimQuatKey>(Ch.RotationKeys);
        W.WritePodArray<FAnimVec3Key>(Ch.ScaleKeys);
    }
}

[[nodiscard]] inline bool DeserializeAnimationTracks(std::span<const std::byte> Bytes,
    FAnimationClipTrackPayload& Out)
{
    Out = FAnimationClipTrackPayload{};
    FAssetBinaryReader R(Bytes);
    std::uint32_t Count = 0;
    if (!R.ReadU32(Count) || Count > 4096u) { return false; }
    Out.Channels.resize(Count);
    for (std::uint32_t I = 0; I < Count; ++I)
    {
        FAnimationChannelData& Ch = Out.Channels[I];
        if (!R.ReadString(Ch.BoneName, 512u)
            || !R.ReadI32(Ch.BoneIndex)
            || !R.ReadPodArray<FAnimVec3Key>(Ch.PositionKeys)
            || !R.ReadPodArray<FAnimQuatKey>(Ch.RotationKeys)
            || !R.ReadPodArray<FAnimVec3Key>(Ch.ScaleKeys))
        {
            return false;
        }
    }
    return true;
}

// 4. AudioClip
struct FAudioClipMeta
{
    std::uint32_t     SampleRate      = 44100;
    std::uint16_t     Channels        = 2;
    EAssetAudioFormat Format          = EAssetAudioFormat::PCM16;
    std::uint64_t     TotalFrames     = 0;
    std::uint32_t     PageFrames      = 0; ///< PCM frames per streaming AudioPcm chunk
    std::uint32_t     PageCount       = 0;
    float             DurationSeconds = 0.0f;
};

inline void SerializeAudioMeta(const FAudioClipMeta& Meta, std::vector<std::byte>& Out)
{
    Out.clear();
    FAssetBinaryWriter W(Out);
    W.WriteU32(Meta.SampleRate);
    W.WriteU16(Meta.Channels);
    W.WriteU16(static_cast<std::uint16_t>(Meta.Format));
    W.WriteU64(Meta.TotalFrames);
    W.WriteU32(Meta.PageFrames);
    W.WriteU32(Meta.PageCount);
    W.WriteF32(Meta.DurationSeconds);
}

[[nodiscard]] inline bool DeserializeAudioMeta(std::span<const std::byte> Bytes, FAudioClipMeta& Out)
{
    Out = FAudioClipMeta{};
    FAssetBinaryReader R(Bytes);
    std::uint16_t FmtU16 = 0;
    if (!R.ReadU32(Out.SampleRate) || !R.ReadU16(Out.Channels) || !R.ReadU16(FmtU16)
        || !R.ReadU64(Out.TotalFrames) || !R.ReadU32(Out.PageFrames)
        || !R.ReadU32(Out.PageCount) || !R.ReadF32(Out.DurationSeconds))
    {
        return false;
    }
    Out.Format = static_cast<EAssetAudioFormat>(FmtU16);
    return true;
}

// 5. Generic DataAsset (JSON / MARC v1 / Material / WorldCell)
struct FDataAssetMeta
{
    EAssetDataEncoding Encoding      = EAssetDataEncoding::Json;
    std::uint16_t      Reserved      = 0;
    std::uint32_t      PayloadBytes  = 0;
    std::string        ReflectedTypeName;
};

inline void SerializeDataAssetMeta(const FDataAssetMeta& Meta, std::vector<std::byte>& Out)
{
    Out.clear();
    FAssetBinaryWriter W(Out);
    W.WriteU16(static_cast<std::uint16_t>(Meta.Encoding));
    W.WriteU16(Meta.Reserved);
    W.WriteU32(Meta.PayloadBytes);
    W.WriteString(Meta.ReflectedTypeName);
}

[[nodiscard]] inline bool DeserializeDataAssetMeta(std::span<const std::byte> Bytes, FDataAssetMeta& Out)
{
    Out = FDataAssetMeta{};
    FAssetBinaryReader R(Bytes);
    std::uint16_t EncU16 = 0;
    if (!R.ReadU16(EncU16) || !R.ReadU16(Out.Reserved) || !R.ReadU32(Out.PayloadBytes)
        || !R.ReadString(Out.ReflectedTypeName, 512u))
    {
        return false;
    }
    Out.Encoding = static_cast<EAssetDataEncoding>(EncU16);
    return true;
}

} // namespace Maho
