// Copyright (c) 2026 Maho Engine contributors.
/// @file
/// @brief Decode a 768-byte palette without remapping any entries.
#pragma once

#include "RA2AssetTypes.h"

#include <cstddef>
#include <cstdint>

namespace ClassicRTS::RA2::Assets
{

/// Index used when the caller requests transparency in an indexed image.
inline constexpr std::uint8_t KPaletteTransparentIndex = 0u;

/// @brief Exact VGA 6-bit to 8-bit DAC expansion: `(c << 2) | (c >> 4)`.
[[nodiscard]] constexpr std::uint8_t ExpandVga6Bit(std::uint8_t Value) noexcept
{
    const std::uint8_t Six = static_cast<std::uint8_t>(Value & 0x3Fu);
    return static_cast<std::uint8_t>((Six << 2u) | (Six >> 4u));
}

/// @brief Decodes a 768-byte RA2 `.pal` (3 bytes per entry, 6-bit values).
[[nodiscard]] inline bool TryDecodePalette(const std::uint8_t* Data, std::size_t Size, FPalette256& Out) noexcept
{
    if (Data == nullptr || Size < 768u)
    {
        return false;
    }
    for (std::size_t Index = 0; Index < 256u; ++Index)
    {
        Out.Colors[Index].R = ExpandVga6Bit(Data[Index * 3u + 0u]);
        Out.Colors[Index].G = ExpandVga6Bit(Data[Index * 3u + 1u]);
        Out.Colors[Index].B = ExpandVga6Bit(Data[Index * 3u + 2u]);
    }
    return true;
}

} // namespace ClassicRTS::RA2::Assets
