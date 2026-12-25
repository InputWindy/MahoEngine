// Copyright (c) 2026 Maho Engine contributors.
/// @file
/// @brief VXL, HVA and VPL file decoding.
///
/// Binary layout verified against the shipped corpus (`ra2/local/1tnk.vxl` = 12,537 bytes,
/// `harv.vxl` = 50,469 bytes, `1tnk.hva` = 88 bytes, `voxels.vpl` = 8,976 bytes):
///   * VXL header: 16-byte signature "Voxel Animation\0", `u32 paletteCount`,
///     `u32 limbHeaderCount`, `u32 limbTailerCount`, `u32 bodySize`; 768-byte palette at +34;
///     `limbHeaderCount * 28` byte limb headers at +802 (16-byte name + 12 reserved bytes);
///     span body (bodySize bytes); at body end `limbTailerCount * 92` byte tailers:
///       +0 u32 start offset, +4 u32 end offset, +8 u32 data offset, +12 f32 scale,
///       +16 12x f32 matrix (3x4), +64 6x f32 bounds (min xyz, max xyz),
///       +88 u8 x/y/z sizes, +91 u8 normal type.
///     Every limb has one header and one tailer (`heads == tails` in all 184 shipped files).
///   * Span columns: `p = i32 at body[start + j*4]`, `end = i32 at body[end + j*4]`; both -1
///     means an empty column. Data is `[skip][count][color,normal]*count[count]` starting at
///     `dataOffset + p`, bounded by `dataOffset + end + 1`.
///   * HVA: 16-byte tool string, `u32 frameCount` at +16, `u32 limbCount` at +20, then
///     limbCount 16-byte names at +24 and `frameCount * limbCount` 3x4 matrices.
///   * VPL: `u32 firstRemap(16), u32 lastRemap(31), u32 sectionCount(32), u32 reserved`;
///     256x3 palette at +16; `sectionCount` 256-byte shade tables at +784.
#pragma once

#include "RA2AssetTypes.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace ClassicRTS::RA2::Assets
{

// ── VXL / HVA / VPL data ────────────────────────────────────────────────────────────────────────

inline constexpr std::uint32_t KVxlHeaderSize      = 802u;
inline constexpr std::uint32_t KVxlLimbHeaderSize  = 28u;
inline constexpr std::uint32_t KVxlLimbTailerSize  = 92u;
inline constexpr std::uint32_t KVxlMaxLimbs        = 128u;
inline constexpr std::uint32_t KVxlMaxVoxels       = 1000000u;

struct FVxlVoxel
{
    std::uint8_t X = 0;
    std::uint8_t Y = 0;
    std::uint8_t Z = 0;
    std::uint8_t Color = 0;
    std::uint8_t Normal = 0;
};

struct FVxlLimb
{
    std::string Name;
    float Scale = 1.0f;
    std::array<float, 12> Matrix{ 1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f };
    std::array<float, 3> Minimum{ 0.0f, 0.0f, 0.0f };
    std::array<float, 3> Maximum{ 0.0f, 0.0f, 0.0f };
    std::uint8_t SizeX = 1;
    std::uint8_t SizeY = 1;
    std::uint8_t SizeZ = 1;
    std::uint8_t NormalType = 2;
    std::vector<FVxlVoxel> Voxels;
};

struct FVxlModel
{
    FPalette256 Palette{};
    bool bHasPalette = false;
    std::vector<FVxlLimb> Limbs;

    [[nodiscard]] bool IsValid() const noexcept { return !Limbs.empty(); }
};

struct FHvaClip
{
    std::vector<std::string> LimbNames;
    std::uint32_t FrameCount = 0;
    /// `FrameCount * LimbNames.size()` row-major 3x4 matrices.
    std::vector<std::array<float, 12>> Matrices;
    std::string SourceName;

    [[nodiscard]] bool IsValid() const noexcept
    {
        return FrameCount != 0u && !LimbNames.empty()
            && Matrices.size() == static_cast<std::size_t>(FrameCount) * LimbNames.size();
    }

    [[nodiscard]] bool TryGetMatrix(std::uint32_t Frame, std::string_view LimbName,
        std::array<float, 12>& OutMatrix) const noexcept
    {
        if (!IsValid() || Frame >= FrameCount)
        {
            return false;
        }
        const auto It = std::find(LimbNames.begin(), LimbNames.end(), LimbName);
        if (It == LimbNames.end())
        {
            return false;
        }
        const auto Index = static_cast<std::size_t>(It - LimbNames.begin());
        OutMatrix = Matrices[static_cast<std::size_t>(Frame) * LimbNames.size() + Index];
        return true;
    }
};

/// @brief Westwood VPL palette + 32-page shade table (`ra2/local/voxels.vpl`).
struct FVplTable
{
    std::uint32_t FirstRemap = 0u;
    std::uint32_t LastRemap  = 0u;
    std::uint32_t SectionCount = 0u;
    FPalette256 Palette{};
    std::array<std::array<std::uint8_t, 256>, 32> Sections{};

    [[nodiscard]] bool IsValid() const noexcept { return SectionCount >= 1u && SectionCount <= 32u; }
};

namespace RA2VxlInternal
{
inline std::uint16_t ReadU16(const std::uint8_t* Data) noexcept
{
    return static_cast<std::uint16_t>(Data[0] | (static_cast<std::uint16_t>(Data[1]) << 8u));
}

inline std::uint32_t ReadU32(const std::uint8_t* Data) noexcept
{
    return static_cast<std::uint32_t>(Data[0])
        | (static_cast<std::uint32_t>(Data[1]) << 8u)
        | (static_cast<std::uint32_t>(Data[2]) << 16u)
        | (static_cast<std::uint32_t>(Data[3]) << 24u);
}

inline std::int32_t ReadI32(const std::uint8_t* Data) noexcept
{
    return static_cast<std::int32_t>(ReadU32(Data));
}

inline float ReadF32(const std::uint8_t* Data) noexcept
{
    const std::uint32_t Bits = ReadU32(Data);
    float Value = 0.0f;
    std::memcpy(&Value, &Bits, sizeof(Value));
    return Value;
}

inline void SetError(std::string* OutError, const char* Message)
{
    if (OutError != nullptr)
    {
        *OutError = Message;
    }
}

} // namespace RA2VxlInternal

// ── Decoders ───────────────────────────────────────────────────────────────────────────────────

/// @brief Decodes a `.vxl` voxel model. Fails closed on truncated or inconsistent data.
[[nodiscard]] inline bool TryDecodeVxl(std::span<const std::uint8_t> Bytes, FVxlModel& Out,
    std::string* OutError = nullptr)
{
    using namespace RA2VxlInternal;

    Out = FVxlModel{};
    const std::uint8_t* Data = Bytes.data();
    const std::size_t Size   = Bytes.size();
    if (Data == nullptr || Size < KVxlHeaderSize || std::memcmp(Data, "Voxel Animation", 15u) != 0)
    {
        SetError(OutError, "Invalid VXL signature or truncated header");
        return false;
    }

    const std::uint32_t PaletteCount = ReadU32(Data + 16);
    const std::uint32_t LimbHeads    = ReadU32(Data + 20);
    const std::uint32_t LimbTails    = ReadU32(Data + 24);
    const std::uint32_t BodySize     = ReadU32(Data + 28);
    if (PaletteCount != 1u || LimbHeads == 0u || LimbHeads != LimbTails || LimbHeads > KVxlMaxLimbs)
    {
        SetError(OutError, "Unsupported VXL layout");
        return false;
    }
    const std::uint64_t BodyStart = static_cast<std::uint64_t>(KVxlHeaderSize)
        + static_cast<std::uint64_t>(LimbHeads) * KVxlLimbHeaderSize;
    const std::uint64_t TailerStart = BodyStart + BodySize;
    const std::uint64_t TotalEnd = TailerStart + static_cast<std::uint64_t>(LimbTails) * KVxlLimbTailerSize;
    if (TotalEnd > Size || BodyStart > Size)
    {
        SetError(OutError, "Truncated VXL body or tailers");
        return false;
    }

    Out.bHasPalette = true;
    for (std::size_t Index = 0; Index < 256u; ++Index)
    {
        Out.Palette.Colors[Index].R = Data[34u + Index * 3u + 0u];
        Out.Palette.Colors[Index].G = Data[34u + Index * 3u + 1u];
        Out.Palette.Colors[Index].B = Data[34u + Index * 3u + 2u];
    }

    const std::uint8_t* Body = Data + BodyStart;
    std::uint64_t TotalVoxels = 0u;

    for (std::uint32_t LimbIndex = 0; LimbIndex < LimbHeads; ++LimbIndex)
    {
        const std::uint8_t* HeaderRaw = Data + KVxlHeaderSize + static_cast<std::size_t>(LimbIndex) * KVxlLimbHeaderSize;
        std::string LimbName;
        for (std::size_t Char = 0; Char < 16u && HeaderRaw[Char] != 0u; ++Char)
        {
            LimbName.push_back(static_cast<char>(HeaderRaw[Char]));
        }
        if (LimbName.empty())
        {
            SetError(OutError, "Empty VXL limb name");
            return false;
        }

        const std::uint8_t* Tailer = Data + TailerStart + static_cast<std::size_t>(LimbIndex) * KVxlLimbTailerSize;
        const std::uint32_t StartOffset = ReadU32(Tailer + 0);
        const std::uint32_t EndOffset   = ReadU32(Tailer + 4);
        const std::uint32_t DataOffset  = ReadU32(Tailer + 8);
        const float Scale = ReadF32(Tailer + 12);
        if (!std::isfinite(Scale) || Scale <= 0.0f)
        {
            SetError(OutError, "Invalid VXL limb scale");
            return false;
        }

        FVxlLimb Limb;
        Limb.Name   = std::move(LimbName);
        Limb.Scale  = Scale;
        for (std::size_t Value = 0; Value < 12u; ++Value)
        {
            Limb.Matrix[Value] = ReadF32(Tailer + 16u + Value * 4u);
            if (!std::isfinite(Limb.Matrix[Value]))
            {
                SetError(OutError, "Invalid VXL limb matrix");
                return false;
            }
        }
        for (std::size_t Value = 0; Value < 3u; ++Value)
        {
            Limb.Minimum[Value] = ReadF32(Tailer + 64u + Value * 4u);
            Limb.Maximum[Value] = ReadF32(Tailer + 76u + Value * 4u);
            if (!std::isfinite(Limb.Minimum[Value]) || !std::isfinite(Limb.Maximum[Value])
                || Limb.Maximum[Value] < Limb.Minimum[Value])
            {
                SetError(OutError, "Invalid VXL limb bounds");
                return false;
            }
        }
        Limb.SizeX      = Tailer[88];
        Limb.SizeY      = Tailer[89];
        Limb.SizeZ      = Tailer[90];
        Limb.NormalType = Tailer[91];
        if (Limb.SizeX == 0u || Limb.SizeY == 0u || Limb.SizeZ == 0u)
        {
            SetError(OutError, "Invalid VXL limb dimensions");
            return false;
        }

        const std::uint64_t ColumnCount = static_cast<std::uint64_t>(Limb.SizeX) * Limb.SizeY;
        if (static_cast<std::uint64_t>(StartOffset) + ColumnCount * 4ull > BodySize
            || static_cast<std::uint64_t>(EndOffset) + ColumnCount * 4ull > BodySize
            || static_cast<std::uint64_t>(DataOffset) > BodySize)
        {
            SetError(OutError, "Invalid VXL span table");
            return false;
        }

        for (std::uint64_t Column = 0; Column < ColumnCount; ++Column)
        {
            const std::int32_t SpanStart = ReadI32(Body + StartOffset + Column * 4u);
            const std::int32_t SpanEnd   = ReadI32(Body + EndOffset + Column * 4u);
            if (SpanStart == -1 && SpanEnd == -1)
            {
                continue;
            }
            if (SpanStart < 0 || SpanEnd < 0 || SpanStart > SpanEnd
                || static_cast<std::uint64_t>(SpanEnd) >= static_cast<std::uint64_t>(BodySize) - DataOffset)
            {
                SetError(OutError, "Invalid VXL span offset");
                return false;
            }

            std::uint64_t Cursor = static_cast<std::uint64_t>(SpanStart) + DataOffset;
            const std::uint64_t Limit = static_cast<std::uint64_t>(DataOffset) + static_cast<std::uint64_t>(SpanEnd) + 1ull;
            const std::uint32_t X = static_cast<std::uint32_t>(Column % Limb.SizeX);
            const std::uint32_t Y = static_cast<std::uint32_t>(Column / Limb.SizeX);
            std::uint32_t Z = 0u;

            while (Z < Limb.SizeZ)
            {
                if (Cursor >= Limit)
                {
                    SetError(OutError, "Truncated VXL span");
                    return false;
                }
                Z += Body[Cursor++];
                if (Z == Limb.SizeZ)
                {
                    break;
                }
                if (Z > Limb.SizeZ || Cursor >= Limit)
                {
                    SetError(OutError, "Invalid VXL span skip");
                    return false;
                }
                const std::uint32_t Count = Body[Cursor++];
                if (Z + Count > Limb.SizeZ || Cursor + 2ull * Count >= Limit)
                {
                    SetError(OutError, "Invalid VXL span run");
                    return false;
                }
                if (Body[Cursor + 2ull * Count] != Count)
                {
                    SetError(OutError, "Invalid VXL span terminator");
                    return false;
                }
                TotalVoxels += Count;
                if (TotalVoxels > KVxlMaxVoxels)
                {
                    SetError(OutError, "VXL voxel budget exceeded");
                    return false;
                }
                for (std::uint32_t Index = 0; Index < Count; ++Index)
                {
                    FVxlVoxel Voxel;
                    Voxel.X      = static_cast<std::uint8_t>(X);
                    Voxel.Y      = static_cast<std::uint8_t>(Y);
                    Voxel.Z      = static_cast<std::uint8_t>(Z + Index);
                    Voxel.Color  = Body[Cursor + Index * 2u + 0u];
                    Voxel.Normal = Body[Cursor + Index * 2u + 1u];
                    Limb.Voxels.push_back(Voxel);
                }
                Cursor += 2ull * Count + 1ull;
                Z += Count;
            }
        }
        Out.Limbs.push_back(std::move(Limb));
    }
    return true;
}

[[nodiscard]] inline FVxlModel DecodeVxl(std::span<const std::uint8_t> Bytes, std::string* OutError = nullptr)
{
    FVxlModel Result;
    if (!TryDecodeVxl(Bytes, Result, OutError))
    {
        Result = FVxlModel{};
    }
    return Result;
}

/// @brief Decodes an `.hva` motion clip.
[[nodiscard]] inline bool TryDecodeHva(std::span<const std::uint8_t> Bytes, FHvaClip& Out,
    std::string* OutError = nullptr)
{
    using namespace RA2VxlInternal;

    Out = FHvaClip{};
    const std::uint8_t* Data = Bytes.data();
    const std::size_t Size   = Bytes.size();
    if (Data == nullptr || Size < 24u)
    {
        SetError(OutError, "Truncated HVA header");
        return false;
    }
    const std::uint32_t FrameCount = ReadU32(Data + 16);
    const std::uint32_t LimbCount  = ReadU32(Data + 20);
    if (FrameCount == 0u || FrameCount > 4096u || LimbCount == 0u || LimbCount > KVxlMaxLimbs)
    {
        SetError(OutError, "Invalid HVA dimensions");
        return false;
    }
    const std::uint64_t Expected = 24ull + static_cast<std::uint64_t>(LimbCount) * 16ull
        + static_cast<std::uint64_t>(FrameCount) * LimbCount * 48ull;
    if (Expected != Size)
    {
        SetError(OutError, "HVA size does not match its frame/limb header");
        return false;
    }

    Out.FrameCount = FrameCount;
    Out.LimbNames.resize(LimbCount);
    for (std::uint32_t Limb = 0; Limb < LimbCount; ++Limb)
    {
        std::string Name;
        for (std::size_t Char = 0; Char < 16u && Data[24u + Limb * 16u + Char] != 0u; ++Char)
        {
            Name.push_back(static_cast<char>(Data[24u + Limb * 16u + Char]));
        }
        if (Name.empty())
        {
            SetError(OutError, "Empty HVA limb name");
            return false;
        }
        Out.LimbNames[static_cast<std::size_t>(Limb)] = std::move(Name);
    }

    const std::size_t MatrixCount = static_cast<std::size_t>(FrameCount) * LimbCount;
    Out.Matrices.resize(MatrixCount);
    const std::size_t MatrixStart = 24u + static_cast<std::size_t>(LimbCount) * 16u;
    for (std::size_t Index = 0; Index < MatrixCount; ++Index)
    {
        std::array<float, 12>& Matrix = Out.Matrices[Index];
        for (std::size_t Value = 0; Value < 12u; ++Value)
        {
            Matrix[Value] = ReadF32(Data + MatrixStart + Index * 48u + Value * 4u);
            if (!std::isfinite(Matrix[Value]) || std::fabs(Matrix[Value]) >= 1e6f)
            {
                SetError(OutError, "Invalid HVA transform value");
                return false;
            }
        }
    }
    return true;
}

[[nodiscard]] inline FHvaClip DecodeHva(std::span<const std::uint8_t> Bytes, std::string* OutError = nullptr)
{
    FHvaClip Result;
    if (!TryDecodeHva(Bytes, Result, OutError))
    {
        Result = FHvaClip{};
    }
    return Result;
}

/// @brief Decodes `voxels.vpl` (palette + shade pages).
[[nodiscard]] inline bool TryDecodeVpl(std::span<const std::uint8_t> Bytes, FVplTable& Out,
    std::string* OutError = nullptr)
{
    using namespace RA2VxlInternal;

    Out = FVplTable{};
    const std::uint8_t* Data = Bytes.data();
    const std::size_t Size   = Bytes.size();
    if (Data == nullptr || Size < 784u)
    {
        SetError(OutError, "Truncated VPL header");
        return false;
    }
    Out.FirstRemap   = ReadU32(Data + 0);
    Out.LastRemap    = ReadU32(Data + 4);
    Out.SectionCount = ReadU32(Data + 8);
    if (Out.FirstRemap > Out.LastRemap || Out.LastRemap > 255u || Out.SectionCount == 0u || Out.SectionCount > 32u)
    {
        SetError(OutError, "Unsupported VPL layout");
        return false;
    }
    const std::uint64_t Expected = 784ull + static_cast<std::uint64_t>(Out.SectionCount) * 256ull;
    if (Expected > Size)
    {
        SetError(OutError, "Truncated VPL shade tables");
        return false;
    }
    for (std::size_t Index = 0; Index < 256u; ++Index)
    {
        Out.Palette.Colors[Index].R = Data[16u + Index * 3u + 0u];
        Out.Palette.Colors[Index].G = Data[16u + Index * 3u + 1u];
        Out.Palette.Colors[Index].B = Data[16u + Index * 3u + 2u];
    }
    for (std::uint32_t Section = 0; Section < Out.SectionCount; ++Section)
    {
        std::memcpy(Out.Sections[Section].data(), Data + 784u + Section * 256u, 256u);
    }
    return true;
}

[[nodiscard]] inline FVplTable DecodeVpl(std::span<const std::uint8_t> Bytes, std::string* OutError = nullptr)
{
    FVplTable Result;
    if (!TryDecodeVpl(Bytes, Result, OutError))
    {
        Result = FVplTable{};
    }
    return Result;
}

} // namespace ClassicRTS::RA2::Assets
