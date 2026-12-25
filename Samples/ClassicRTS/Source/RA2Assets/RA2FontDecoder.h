// Copyright (c) 2026 Maho Engine contributors.
/// @file
/// @brief Pure C++20 decoder and value types for Westwood RA2 `.fnt` assets.
#pragma once

#include "RA2AssetTypes.h"

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace ClassicRTS::RA2::Assets
{

enum class ERA2FontFormat : std::uint8_t
{
    Unknown = 0,
    FonT,
    LegacyPacked,
};

/// @brief A validated RA2 font asset. The original bytes are retained because the shipped
/// formats contain renderer-specific glyph tables that must stay byte-faithful across builds.
struct FRA2FontFile
{
    ERA2FontFormat Format = ERA2FontFormat::Unknown;
    std::uint32_t Version = 0;
    std::uint32_t Height = 0;
    std::uint32_t Baseline = 0;
    std::uint32_t GlyphTableOffset = 0;
    std::uint32_t GlyphDataOffset = 0;
    std::uint32_t GlyphCount = 0;
    std::vector<std::uint8_t> Bytes;

    [[nodiscard]] bool IsValid() const noexcept
    {
        return Format != ERA2FontFormat::Unknown && Height != 0u && !Bytes.empty();
    }
};

namespace FontDetail
{
[[nodiscard]] inline std::uint32_t ReadU32(const std::uint8_t* Data) noexcept
{
    return static_cast<std::uint32_t>(Data[0]) | (static_cast<std::uint32_t>(Data[1]) << 8u)
        | (static_cast<std::uint32_t>(Data[2]) << 16u) | (static_cast<std::uint32_t>(Data[3]) << 24u);
}

[[nodiscard]] inline std::uint16_t ReadU16(const std::uint8_t* Data) noexcept
{
    return static_cast<std::uint16_t>(Data[0]) | (static_cast<std::uint16_t>(Data[1]) << 8u);
}
}

/// @brief Validates both RA2 `fonT` files and the older packed cache fonts used by RA2's UI.
[[nodiscard]] inline bool TryDecodeFont(std::span<const std::uint8_t> Bytes, FRA2FontFile& Out,
    std::string* OutError = nullptr)
{
    Out = FRA2FontFile{};
    auto Fail = [&](const char* Message) -> bool
    {
        if (OutError != nullptr) { *OutError = Message; }
        return false;
    };
    if (Bytes.size() < 32u)
    {
        return Fail("font header is truncated");
    }

    const std::uint8_t* Data = Bytes.data();
    if ((Data[0] == 'f' || Data[0] == 'F') && Data[1] == 'o' && (Data[2] == 'n' || Data[2] == 'N')
        && (Data[3] == 't' || Data[3] == 'T'))
    {
        const std::uint32_t Version = FontDetail::ReadU32(Data + 4u);
        const std::uint32_t Height = FontDetail::ReadU32(Data + 12u);
        const std::uint32_t Baseline = FontDetail::ReadU32(Data + 16u);
        const std::uint32_t DataOffset = FontDetail::ReadU32(Data + 20u);
        if (Version == 0u || Height == 0u || Height > 4096u || DataOffset >= Bytes.size())
        {
            return Fail("invalid fonT header");
        }
        Out.Format = ERA2FontFormat::FonT;
        Out.Version = Version;
        Out.Height = Height;
        Out.Baseline = Baseline;
        Out.GlyphTableOffset = 0x40u;
        Out.GlyphDataOffset = DataOffset;
        Out.GlyphCount = 256u;
    }
    else
    {
        // RA2 cache fonts (6point, 8point, grad6fnt, ...) use the packed legacy header.
        // Their first two words encode the nominal height and baseline, followed by a
        // renderer-specific 16-bit glyph table and bitmap payload.
        const std::uint16_t Height = FontDetail::ReadU16(Data + 4u);
        const std::uint16_t Baseline = FontDetail::ReadU16(Data + 6u);
        if (Height == 0u || Height > 4096u || Baseline == 0u || Baseline > 4096u)
        {
            return Fail("invalid legacy font header");
        }
        Out.Format = ERA2FontFormat::LegacyPacked;
        Out.Version = FontDetail::ReadU32(Data + 4u);
        Out.Height = Height;
        Out.Baseline = Baseline;
        Out.GlyphTableOffset = 0x14u;
        Out.GlyphDataOffset = 0u;
        Out.GlyphCount = 256u;
    }

    Out.Bytes.assign(Bytes.begin(), Bytes.end());
    if (OutError != nullptr) { OutError->clear(); }
    return true;
}

[[nodiscard]] inline std::size_t EstimateBytes(const FRA2FontFile& Font) noexcept
{
    return sizeof(FRA2FontFile) + Font.Bytes.size();
}

} // namespace ClassicRTS::RA2::Assets
