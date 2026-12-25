// Copyright (c) 2026 Maho Engine contributors.
/// @file
/// @brief Pure C++20 8-bit 256-colour `.pcx` (RLE) decoder for RA2 load screens / UI art.
///
/// Verified against the shipped PCX corpus: `ra2/load/dbak6440.pcx` = 269,684 bytes,
/// manufacturer 0x0A, version 5, encoding 1, 8 bpp, 1 plane, `bytesPerLine` 640, image
/// 640x400, tail `0x0C` + 768-byte palette; `ra2/local/arbi.pcx` = 1361 bytes, 47x23,
/// `bytesPerLine` 48. 124 of 162 files carry the tail palette; the remainder are UI tiles
/// whose palette is supplied externally (e.g. `ra2/cache/shell.pal`).
#pragma once

#include "RA2AssetTypes.h"
#include "RA2PaletteDecoder.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <string>
#include <vector>

namespace ClassicRTS::RA2::Assets
{

struct FPcxImage
{
    std::uint16_t Width  = 0;
    std::uint16_t Height = 0;
    std::uint16_t XMin   = 0;
    std::uint16_t YMin   = 0;
    std::uint16_t BytesPerLine = 0;
    std::vector<std::uint8_t> Indices; ///< row-major, `Width * Height` bytes (indexed images)
    /// 24-bit images (3 planes, 8 bpp) store `Width * Height * 3` interleaved RGB bytes here.
    std::vector<std::uint8_t> DirectRgb;
    std::array<std::uint8_t, 768> PaletteBytes{}; ///< tail VGA palette, 8-bit per channel
    bool bHasEmbeddedPalette = false;
    bool bIsDirectColor = false;

    [[nodiscard]] bool IsValid() const noexcept
    {
        if (Width == 0u || Height == 0u)
        {
            return false;
        }
        if (bIsDirectColor)
        {
            return DirectRgb.size() == static_cast<std::size_t>(Width) * Height * 3u;
        }
        return Indices.size() == static_cast<std::size_t>(Width) * Height;
    }

    /// @brief Expands the embedded 8-bit VGA palette (not 6-bit!).
    [[nodiscard]] FPalette256 MakePalette() const noexcept
    {
        FPalette256 Result{};
        if (!bHasEmbeddedPalette)
        {
            return Result;
        }
        for (std::size_t Index = 0; Index < 256u; ++Index)
        {
            Result.Colors[Index].R = PaletteBytes[Index * 3u + 0u];
            Result.Colors[Index].G = PaletteBytes[Index * 3u + 1u];
            Result.Colors[Index].B = PaletteBytes[Index * 3u + 2u];
        }
        return Result;
    }
};

namespace RA2PcxDetail
{
inline void SetError(std::string* OutError, const char* Message)
{
    if (OutError != nullptr)
    {
        *OutError = Message;
    }
}

inline std::uint16_t ReadU16(const std::uint8_t* Data) noexcept
{
    return static_cast<std::uint16_t>(Data[0] | (static_cast<std::uint16_t>(Data[1]) << 8u));
}
} // namespace RA2PcxDetail

/// @brief Decodes a PCX file. Supports 8-bit single-plane RLE (encoding 1) and raw (encoding 0).
[[nodiscard]] inline bool TryDecodePcx(std::span<const std::uint8_t> Bytes, FPcxImage& Out,
    std::string* OutError = nullptr)
{
    using namespace RA2PcxDetail;

    Out = FPcxImage{};
    const std::uint8_t* Data = Bytes.data();
    const std::size_t Size   = Bytes.size();
    if (Data == nullptr || Size < 128u)
    {
        SetError(OutError, "Truncated PCX header");
        return false;
    }
    if (Data[0] != 0x0Au)
    {
        SetError(OutError, "Invalid PCX manufacturer byte");
        return false;
    }
    const std::uint8_t Encoding = Data[2];
    const std::uint8_t BitsPerPixel = Data[3];
    const std::uint8_t Planes = Data[65];
    const std::uint16_t BytesPerLine = ReadU16(Data + 66);
    if (BitsPerPixel != 8u || (Planes != 1u && Planes != 3u) || (Encoding != 0u && Encoding != 1u))
    {
        SetError(OutError, "Unsupported PCX format (8-bit indexed or 24-bit RGB only)");
        return false;
    }
    const std::uint16_t XMin = ReadU16(Data + 4);
    const std::uint16_t YMin = ReadU16(Data + 6);
    const std::uint16_t XMax = ReadU16(Data + 8);
    const std::uint16_t YMax = ReadU16(Data + 10);
    if (XMax < XMin || YMax < YMin)
    {
        SetError(OutError, "Invalid PCX dimensions");
        return false;
    }
    const std::uint32_t Width  = static_cast<std::uint32_t>(XMax - XMin) + 1u;
    const std::uint32_t Height = static_cast<std::uint32_t>(YMax - YMin) + 1u;
    if (Width == 0u || Height == 0u || Width > 8192u || Height > 8192u || BytesPerLine < Width)
    {
        SetError(OutError, "Unsupported PCX geometry");
        return false;
    }

    Out.Width        = static_cast<std::uint16_t>(Width);
    Out.Height       = static_cast<std::uint16_t>(Height);
    Out.XMin         = XMin;
    Out.YMin         = YMin;
    Out.BytesPerLine = BytesPerLine;
    Out.bIsDirectColor = (Planes == 3u);
    if (Out.bIsDirectColor)
    {
        Out.DirectRgb.assign(static_cast<std::size_t>(Width) * Height * 3u, 0u);
    }
    else
    {
        Out.Indices.assign(static_cast<std::size_t>(Width) * Height, 0u);
    }

    std::size_t Cursor = 128u;
    // PCX RLE is a single byte stream over the whole image: each scanline holds
    // `Planes * BytesPerLine` bytes. A run may cross a plane boundary inside a scanline, so the
    // stream is expanded first and de-interleaved afterwards.
    const std::size_t TotalPlaneBytes = static_cast<std::size_t>(Height) * Planes * BytesPerLine;
    std::vector<std::uint8_t> Stream(TotalPlaneBytes, 0u);
    if (Encoding == 0u)
    {
        if (Size - Cursor < TotalPlaneBytes)
        {
            SetError(OutError, "Truncated raw PCX image");
            return false;
        }
        std::memcpy(Stream.data(), Data + Cursor, TotalPlaneBytes);
        Cursor += TotalPlaneBytes;
    }
    else
    {
        std::size_t Produced = 0u;
        while (Produced < TotalPlaneBytes)
        {
            if (Cursor >= Size)
            {
                SetError(OutError, "Truncated RLE PCX scanline");
                return false;
            }
            const std::uint8_t Control = Data[Cursor++];
            if ((Control & 0xC0u) == 0xC0u)
            {
                const std::size_t Run = static_cast<std::size_t>(Control & 0x3Fu);
                if (Cursor >= Size)
                {
                    SetError(OutError, "Truncated RLE PCX run");
                    return false;
                }
                const std::uint8_t Value = Data[Cursor++];
                for (std::size_t Index = 0; Index < Run && Produced < TotalPlaneBytes; ++Index)
                {
                    Stream[Produced++] = Value;
                }
            }
            else
            {
                Stream[Produced++] = Control;
            }
        }
    }

    for (std::uint32_t Y = 0; Y < Height; ++Y)
    {
        if (!Out.bIsDirectColor)
        {
            std::memcpy(Out.Indices.data() + static_cast<std::size_t>(Y) * Width,
                Stream.data() + static_cast<std::size_t>(Y) * BytesPerLine, Width);
            continue;
        }
        for (std::uint32_t Plane = 0; Plane < 3u; ++Plane)
        {
            const std::uint8_t* Source = Stream.data()
                + (static_cast<std::size_t>(Y) * 3u + Plane) * BytesPerLine;
            for (std::uint32_t X = 0; X < Width; ++X)
            {
                Out.DirectRgb[(static_cast<std::size_t>(Y) * Width + X) * 3u + Plane] = Source[X];
            }
        }
    }

    // Tail palette: 0x0C marker followed by 768 VGA bytes (indexed images only).
    if (!Out.bIsDirectColor && Size >= 769u && Data[Size - 769u] == 0x0Cu)
    {
        Out.bHasEmbeddedPalette = true;
        std::memcpy(Out.PaletteBytes.data(), Data + Size - 768u, 768u);
    }
    return true;
}

/// @brief Non-failing convenience overload.
[[nodiscard]] inline FPcxImage DecodePcx(std::span<const std::uint8_t> Bytes, std::string* OutError = nullptr)
{
    FPcxImage Result;
    if (!TryDecodePcx(Bytes, Result, OutError))
    {
        Result = FPcxImage{};
    }
    return Result;
}

/// @brief Converts 8-bit indices to RGBA using the embedded palette or an explicit override.
///
/// Returns an empty image when no palette is available. `bIndexZeroTransparent` defaults to
/// `false`: PCX UI art is a full opaque background, unlike SHP/TMP sprites.
[[nodiscard]] inline FRgbaImage PcxToRgba(const FPcxImage& Image, const FPalette256* PaletteOverride = nullptr,
    bool bIndexZeroTransparent = false)
{
    FRgbaImage Result;
    if (!Image.IsValid())
    {
        return Result;
    }

    if (Image.bIsDirectColor)
    {
        Result.Allocate(Image.Width, Image.Height, 0, 0);
        for (std::uint32_t Y = 0; Y < Image.Height; ++Y)
        {
            for (std::uint32_t X = 0; X < Image.Width; ++X)
            {
                const std::uint8_t* Source = Image.DirectRgb.data()
                    + (static_cast<std::size_t>(Y) * Image.Width + X) * 3u;
                Result.SetPixel(X, Y, FRgb8{ Source[0], Source[1], Source[2] });
            }
        }
        return Result;
    }

    FPalette256 Palette{};
    if (PaletteOverride != nullptr)
    {
        Palette = *PaletteOverride;
    }
    else if (Image.bHasEmbeddedPalette)
    {
        Palette = Image.MakePalette();
    }
    else
    {
        return Result;
    }

    Result.Allocate(Image.Width, Image.Height, 0, 0);
    for (std::uint32_t Y = 0; Y < Image.Height; ++Y)
    {
        for (std::uint32_t X = 0; X < Image.Width; ++X)
        {
            const std::uint8_t Index = Image.Indices[static_cast<std::size_t>(Y) * Image.Width + X];
            if (Index == KPaletteTransparentIndex && bIndexZeroTransparent)
            {
                continue;
            }
            Result.SetPixel(X, Y, Palette[Index]);
        }
    }
    return Result;
}

} // namespace ClassicRTS::RA2::Assets
