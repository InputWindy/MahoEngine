// Copyright (c) 2026 Maho Engine contributors.
/// @file
/// @brief Pure-value asset vocabulary: `FAssetGuid`, `EAssetType`, `EAssetTargetPlatform`,
///        `EAssetCompressionType`, `EAssetChunkKind`, `FAssetChunkDesc`, `FAssetHeader`,
///        and binary `.masset` v1 wire format constants.
///
/// Header-only, zero third-party includes; shared identically by runtime `Plugins/Asset`
/// and offline `Tools/AssetCompiler`.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

namespace Maho
{

// ── Binary Wire Format Constants (`.masset` v1) ──────────────────────────────────────────────

inline constexpr std::array<std::byte, 4> KAssetFileMagic = {
    std::byte{ 'M' }, std::byte{ 'A' }, std::byte{ 'S' }, std::byte{ 'T' }
};
inline constexpr std::uint32_t KAssetFormatVersion    = 1u;
inline constexpr std::size_t   KAssetFixedHeaderBytes = 64u;
inline constexpr std::size_t   KAssetChunkDescBytes   = 40u;
inline constexpr std::uint32_t KAssetMaxChunks        = 4096u;
inline constexpr std::uint32_t KAssetMaxDependencies  = 16384u;
inline constexpr std::size_t   KAssetMaxPathBytes     = 1024u;

/// @brief 64-bit FNV-1a checksum helper (matches VFS `.mpak` convention).
[[nodiscard]] inline std::uint64_t ComputeAssetHash64(const void* Data, std::size_t Size) noexcept
{
    std::uint64_t H = 14695981039346656037ull;
    const auto* Bytes = static_cast<const std::uint8_t*>(Data);
    for (std::size_t I = 0; I < Size; ++I)
    {
        H ^= static_cast<std::uint64_t>(Bytes[I]);
        H *= 1099511628211ull;
    }
    return H;
}

// ── Stable 128-bit Asset GUID ────────────────────────────────────────────────────────────────

struct FAssetGuid
{
    std::uint64_t High = 0;
    std::uint64_t Low  = 0;

    [[nodiscard]] constexpr bool IsValid() const noexcept { return High != 0 || Low != 0; }
    [[nodiscard]] constexpr bool operator==(const FAssetGuid&) const noexcept = default;
    [[nodiscard]] constexpr bool operator!=(const FAssetGuid&) const noexcept = default;
    [[nodiscard]] constexpr bool operator<(const FAssetGuid& Rhs) const noexcept
    {
        return (High != Rhs.High) ? (High < Rhs.High) : (Low < Rhs.Low);
    }

    [[nodiscard]] constexpr std::uint64_t Hash() const noexcept
    {
        std::uint64_t Mixed = High * 0x9E3779B97F4A7C15ull
            ^ (Low + 0x7F4A7C159E3779B9ull + (High << 6) + (High >> 2));
        Mixed ^= Mixed >> 30;
        Mixed *= 0xBF58476D1CE4E5B9ull;
        Mixed ^= Mixed >> 27;
        Mixed *= 0x94D049BB133111EBull;
        Mixed ^= Mixed >> 31;
        return Mixed;
    }

    [[nodiscard]] std::string ToString() const
    {
        static constexpr char KDigits[] = "0123456789abcdef";
        std::string Text;
        Text.reserve(32);
        for (const std::uint64_t Half : { High, Low })
        {
            for (int Shift = 60; Shift >= 0; Shift -= 4)
            {
                Text.push_back(KDigits[(Half >> Shift) & 0x0Full]);
            }
        }
        return Text;
    }

    [[nodiscard]] static bool Parse(std::string_view Text, FAssetGuid& Out) noexcept
    {
        std::uint64_t Halves[2] = { 0, 0 };
        std::size_t   Digits    = 0;
        for (const char C : Text)
        {
            if (C == '-')
            {
                continue;
            }
            std::uint64_t Nibble = 0;
            if (C >= '0' && C <= '9')      { Nibble = static_cast<std::uint64_t>(C - '0'); }
            else if (C >= 'a' && C <= 'f') { Nibble = static_cast<std::uint64_t>(C - 'a') + 10ull; }
            else if (C >= 'A' && C <= 'F') { Nibble = static_cast<std::uint64_t>(C - 'A') + 10ull; }
            else { return false; }

            if (Digits >= 32) { return false; }
            Halves[Digits / 16] = (Halves[Digits / 16] << 4) | Nibble;
            ++Digits;
        }
        if (Digits != 32) { return false; }
        Out.High = Halves[0];
        Out.Low  = Halves[1];
        return true;
    }

    [[nodiscard]] static FAssetGuid FromPath(std::string_view CanonicalPath, std::uint64_t Salt = 0) noexcept
    {
        const auto Mix = [](std::uint64_t V) noexcept -> std::uint64_t
        {
            V ^= V >> 30; V *= 0xBF58476D1CE4E5B9ull;
            V ^= V >> 27; V *= 0x94D049BB133111EBull;
            V ^= V >> 31; return V;
        };
        std::uint64_t HLow  = 14695981039346656037ull;
        std::uint64_t HHigh = 14695981039346656037ull ^ 0x9E3779B97F4A7C15ull;
        for (const char C : CanonicalPath)
        {
            const std::uint64_t B = static_cast<std::uint64_t>(static_cast<unsigned char>(C));
            HLow  = (HLow ^ B) * 1099511628211ull;
            HHigh = (HHigh ^ B) * 1099511628211ull;
        }
        HLow  ^= Salt;
        HHigh += Salt * 0x9E3779B97F4A7C15ull;
        FAssetGuid Result{ Mix(HHigh), Mix(HLow) };
        if (!Result.IsValid()) { Result.Low = 1; }
        return Result;
    }
};

static_assert(sizeof(FAssetGuid) == 16 && std::is_trivially_copyable_v<FAssetGuid>,
    "FAssetGuid must remain a 16-byte POD");

struct FAssetGuidHasher
{
    [[nodiscard]] std::size_t operator()(const FAssetGuid& G) const noexcept
    {
        const std::uint64_t H = G.Hash();
        return static_cast<std::size_t>(H ^ (H >> 32));
    }
};

// Materials are indexed by the mesh, independently of LOD and section order.
inline constexpr std::uint32_t KMaxMeshMaterialSlots = 4096u;

struct FMeshMaterialSlot
{
    std::string Name;
    FAssetGuid DefaultMaterial{}; ///< Empty when no default was authored.
    bool operator==(const FMeshMaterialSlot&) const = default;
};

// ── Enums ────────────────────────────────────────────────────────────────────────────────────

enum class EAssetType : std::uint16_t
{
    Unknown       = 0,
    Texture       = 1,
    StaticMesh    = 2,
    SkeletalMesh  = 3,
    Skeleton      = 4,
    AnimationClip = 5,
    AudioClip     = 6,
    DataAsset     = 7,
    Material      = 8,
    WorldCell     = 9,
    Custom        = 1000,
};

[[nodiscard]] constexpr const char* ToString(EAssetType Type) noexcept
{
    switch (Type)
    {
    case EAssetType::Texture:       return "Texture";
    case EAssetType::StaticMesh:    return "StaticMesh";
    case EAssetType::SkeletalMesh:  return "SkeletalMesh";
    case EAssetType::Skeleton:      return "Skeleton";
    case EAssetType::AnimationClip: return "AnimationClip";
    case EAssetType::AudioClip:     return "AudioClip";
    case EAssetType::DataAsset:     return "DataAsset";
    case EAssetType::Material:      return "Material";
    case EAssetType::WorldCell:     return "WorldCell";
    case EAssetType::Custom:        return "Custom";
    case EAssetType::Unknown:
    default:                        return "Unknown";
    }
}

enum class EAssetTargetPlatform : std::uint16_t
{
    Neutral = 0, ///< Platform-independent data (meshes, animations, audio, JSON/MARC data)
    Windows = 1, ///< PC desktop (BC1/BC7 preferred for textures)
    Linux   = 2, ///< PC desktop (BC1/BC7 preferred)
    MacOS   = 3, ///< Desktop/Apple Silicon (BC7 or ASTC)
    Android = 4, ///< Mobile (ASTC 4x4/6x6 preferred)
    IOS     = 5, ///< Mobile (ASTC 4x4/6x6 preferred)
};

[[nodiscard]] constexpr const char* ToString(EAssetTargetPlatform Platform) noexcept
{
    switch (Platform)
    {
    case EAssetTargetPlatform::Windows: return "Windows";
    case EAssetTargetPlatform::Linux:   return "Linux";
    case EAssetTargetPlatform::MacOS:   return "MacOS";
    case EAssetTargetPlatform::Android: return "Android";
    case EAssetTargetPlatform::IOS:     return "IOS";
    case EAssetTargetPlatform::Neutral:
    default:                            return "Neutral";
    }
}

enum class EAssetCompressionType : std::uint8_t
{
    None = 0,
    LZ4  = 1,
};

enum class EAssetChunkKind : std::uint16_t
{
    Metadata   = 0, ///< Small structured metadata (always loaded first)
    TextureMip = 1, ///< LevelIndex = mip level (0 = largest)
    MeshLod    = 2, ///< LevelIndex = LOD index (0 = highest detail)
    Skeleton   = 3, ///< Bone hierarchy + inverse bind matrices
    AnimTrack  = 4, ///< Keyframe channels / pose stream
    AudioPcm   = 5, ///< LevelIndex = streaming PCM page index (0..N-1)
    DataBlob   = 6, ///< MARC v1 / UTF-8 JSON / raw custom payload
    Meshlets   = 7, ///< Optional GPU-driven meshlet cluster data (LevelIndex = LOD)
    MeshColor0 = 8, ///< Optional linear RGBA per static vertex (LevelIndex = corresponding MeshLod)
};

enum class EAssetLoadState : std::uint8_t
{
    Unloaded  = 0,
    Queued    = 1,
    Loading   = 2,
    Ready     = 3,
    Failed    = 4,
    Cancelled = 5,
};

enum class EAssetLoadPriority : std::uint8_t
{
    Low      = 0,
    Normal   = 1,
    High     = 2,
    Critical = 3,
};

/// @brief Pixel encoding stored inside a cooked `Texture` `.masset` (aligns 1:1 with `ERHIFormat`).
enum class EAssetTextureFormat : std::uint16_t
{
    Unknown       = 0,
    RGBA8_UNorm   = 1,
    RGBA8_SRGB    = 2,
    RGBA16_Float  = 3,
    RGBA32_Float  = 4,
    BC1_UNorm     = 10,
    BC1_SRGB      = 11,
    BC7_UNorm     = 12,
    BC7_SRGB      = 13,
    ASTC_4x4_UNorm = 20,
    ASTC_4x4_SRGB  = 21,
    ASTC_6x6_UNorm = 22,
    ASTC_6x6_SRGB  = 23,
};

[[nodiscard]] constexpr const char* ToString(EAssetTextureFormat Fmt) noexcept
{
    switch (Fmt)
    {
    case EAssetTextureFormat::RGBA8_UNorm:    return "RGBA8_UNorm";
    case EAssetTextureFormat::RGBA8_SRGB:     return "RGBA8_SRGB";
    case EAssetTextureFormat::RGBA16_Float:   return "RGBA16_Float";
    case EAssetTextureFormat::RGBA32_Float:   return "RGBA32_Float";
    case EAssetTextureFormat::BC1_UNorm:      return "BC1_UNorm";
    case EAssetTextureFormat::BC1_SRGB:       return "BC1_SRGB";
    case EAssetTextureFormat::BC7_UNorm:      return "BC7_UNorm";
    case EAssetTextureFormat::BC7_SRGB:       return "BC7_SRGB";
    case EAssetTextureFormat::ASTC_4x4_UNorm: return "ASTC_4x4_UNorm";
    case EAssetTextureFormat::ASTC_4x4_SRGB:  return "ASTC_4x4_SRGB";
    case EAssetTextureFormat::ASTC_6x6_UNorm: return "ASTC_6x6_UNorm";
    case EAssetTextureFormat::ASTC_6x6_SRGB:  return "ASTC_6x6_SRGB";
    case EAssetTextureFormat::Unknown:
    default:                                  return "Unknown";
    }
}

enum class EAssetAudioFormat : std::uint16_t
{
    Unknown   = 0,
    PCM16     = 1, ///< Interleaved signed 16-bit PCM
    PCMFloat32 = 2, ///< Interleaved 32-bit IEEE float PCM
};

enum class EAssetDataEncoding : std::uint16_t
{
    Raw     = 0,
    Json    = 1,
    MarcV1  = 2,
};

// ── Chunk Descriptor & Parsed Asset Header ───────────────────────────────────────────────────

struct FAssetChunkDesc
{
    EAssetChunkKind       Kind             = EAssetChunkKind::Metadata;
    std::uint16_t         LevelIndex       = 0; ///< Mip / LOD / AudioPage index
    EAssetCompressionType Compression      = EAssetCompressionType::None;
    std::uint8_t          Flags            = 0;
    std::uint16_t         Reserved         = 0;
    std::uint64_t         FileOffset       = 0; ///< Byte offset from start of `.masset`
    std::uint64_t         CompressedSize   = 0; ///< Stored byte count in file
    std::uint64_t         UncompressedSize = 0; ///< Decoded byte count
    std::uint64_t         ContentHash64    = 0; ///< FNV-1a 64 over UNCOMPRESSED bytes
};

struct FAssetHeader
{
    std::uint32_t                FormatVersion   = KAssetFormatVersion;
    EAssetType                   AssetType       = EAssetType::Unknown;
    EAssetTargetPlatform         TargetPlatform  = EAssetTargetPlatform::Neutral;
    std::uint32_t                SchemaVersion   = 1u;
    std::uint32_t                Flags           = 0u;
    FAssetGuid                   Guid{};
    std::uint64_t                SourceHash64    = 0; ///< Hash of source DCC + meta + compiler version
    std::uint64_t                TotalHeaderSize = 0; ///< Exact byte offset where chunk payloads begin
    std::string                  VirtualPath;         ///< Canonical VFS path, e.g. `/Content/Textures/Hero.masset`
    std::string                  TypeTag;             ///< Optional custom/reflected type name
    std::vector<FAssetGuid>      Dependencies;
    std::vector<FAssetChunkDesc> Chunks;
};

/// @brief Compact registry metadata entry produced by header-only scanning (zero bulk IO).
struct FAssetRecord
{
    FAssetGuid              Guid{};
    EAssetType              AssetType      = EAssetType::Unknown;
    EAssetTargetPlatform    TargetPlatform = EAssetTargetPlatform::Neutral;
    std::uint32_t           SchemaVersion  = 1u;
    std::uint64_t           SourceHash64   = 0;
    std::uint64_t           FileSizeBytes  = 0;
    std::string             VirtualPath;
    std::string             TypeTag;
    std::vector<FAssetGuid> Dependencies;
    std::uint32_t           ChunkCount     = 0;
};

// ── Generational Asset Handle (8-byte POD, ABA-safe) ─────────────────────────────────────────

struct FAssetHandle
{
    std::uint32_t Index      = 0;
    std::uint32_t Generation = 0; ///< 0 == invalid

    [[nodiscard]] constexpr bool IsValid() const noexcept { return Generation != 0; }
    [[nodiscard]] constexpr bool operator==(const FAssetHandle&) const noexcept = default;
    [[nodiscard]] constexpr bool operator!=(const FAssetHandle&) const noexcept = default;
};

static_assert(sizeof(FAssetHandle) == 8 && std::is_trivially_copyable_v<FAssetHandle>,
    "FAssetHandle must stay an 8-byte POD");

struct FAssetChunkRequestId
{
    std::uint64_t Value = 0;

    [[nodiscard]] constexpr bool IsValid() const noexcept { return Value != 0; }
    [[nodiscard]] constexpr bool operator==(const FAssetChunkRequestId&) const noexcept = default;
    [[nodiscard]] constexpr bool operator!=(const FAssetChunkRequestId&) const noexcept = default;
};

// ── Streaming Statistics & Budget ────────────────────────────────────────────────────────────

struct FAssetStreamingStats
{
    std::size_t   RegisteredAssets      = 0;
    std::size_t   ResidentAssets        = 0;
    std::size_t   InFlightAssetLoads    = 0;
    std::size_t   InFlightChunkLoads    = 0;
    std::size_t   PendingCompletions    = 0;
    std::uint64_t ResidentMemoryBytes   = 0;
    std::uint64_t MemoryBudgetBytes     = 0;
    std::uint64_t TotalAssetsLoaded     = 0;
    std::uint64_t TotalAssetsFailed     = 0;
    std::uint64_t TotalAssetsEvicted    = 0;
    std::uint64_t TotalChunksStreamed   = 0;
    std::uint64_t TotalBytesReadFromVFS = 0;
    std::uint64_t TotalBytesDecompressed = 0;
};

/// @brief Read-only runtime snapshot of one live/loading/failed slot in `IAssetService`.
struct FAssetSlotInspectInfo
{
    FAssetHandle    Handle{};
    FAssetGuid      Guid{};
    std::string     VirtualPath;
    EAssetType      AssetType            = EAssetType::Unknown;
    EAssetLoadState State                = EAssetLoadState::Unloaded;
    std::uint32_t   RefCount             = 0;
    std::uint64_t   LoadGen              = 0;
    std::uint64_t   LastUseSeq           = 0;
    std::uint64_t   MemoryFootprintBytes = 0;
    std::uint32_t   ResidentChunkCount   = 0;
    std::string     LastError;
};

} // namespace Maho
