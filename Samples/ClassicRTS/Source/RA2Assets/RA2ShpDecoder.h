// Copyright (c) 2026 Maho Engine contributors.
/// @file
/// @brief TS/RA2 `.shp` (SHP Type 2) sprite decoder with exact frame anchors.
///
/// Binary layout verified against 2,171 shipped `.shp` files (59,564 frames):
///   * file header: 8 bytes = `u16 reserved(0), u16 width, u16 height, u16 frameCount`
///     (`ra2/conquer/mouse.shp` = 0, 55, 43, 450; `language/cameo/*icon.shp` = 0, 64, 48, 2);
///   * 24-byte frame header: `i16 x, i16 y, u16 width, u16 height, u32 flags,
///     u8 radarColor[3], u8 padding, u32 reserved2, u32 dataOffset`;
///     `flags & 0xFF` selects the scanline codec (0/1 raw, 2 literal rows, 3 RLE-Zero).
///     High flag bytes carry legacy padding (`0xCCCC0000` in cameo icons) and are ignored,
///     matching the shipped data where only the low byte varies;
///   * frame payloads are padded to 8-byte alignment (observed payload = width*height + 0..7);
///   * `x/y` are the crop origin inside the file-wide canvas.
/// All frames are returned as stored. No shadow pairing or composition is inferred.
#pragma once

#include "RA2AssetTypes.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <string>
#include <vector>

namespace ClassicRTS::RA2::Assets
{

inline constexpr std::uint32_t KShpFrameHeaderSize = 24u;
inline constexpr std::uint16_t KShpMaxDimension     = 4096u;
inline constexpr std::uint16_t KShpMaxFrames        = 4096u;

struct FShpFrameHeader
{
    std::int16_t  X         = 0;
    std::int16_t  Y         = 0;
    std::uint16_t Width     = 0;
    std::uint16_t Height    = 0;
    std::uint32_t RawFlags  = 0;      ///< full 32-bit field as stored
    std::uint8_t  Compression = 0;    ///< `RawFlags & 0xFF`
    std::uint8_t  RadarColor[3] = { 0u, 0u, 0u };
    std::uint32_t DataOffset = 0;
};

struct FShpFrame
{
    FShpFrameHeader Header;
    /// `Width * Height` palette indices. Empty when the frame carries no payload
    /// (`width == 0`, `height == 0`, or `dataOffset == 0`).
    std::vector<std::uint8_t> Pixels;

    [[nodiscard]] bool IsEmpty() const noexcept
    {
        return Header.Width == 0u || Header.Height == 0u || Header.DataOffset == 0u;
    }
    [[nodiscard]] bool HasPixels() const noexcept
    {
        return !Pixels.empty()
            && Pixels.size() == static_cast<std::size_t>(Header.Width) * Header.Height;
    }
};

struct FShpFile
{
    std::uint16_t Width      = 0;
    std::uint16_t Height     = 0;
    std::uint32_t FrameCount = 0;
    std::vector<FShpFrame> Frames;

    [[nodiscard]] bool IsValid() const noexcept
    {
        return Width != 0u && Height != 0u && FrameCount == Frames.size() && !Frames.empty();
    }
};

namespace RA2ShpDetail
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

inline std::int16_t ReadI16(const std::uint8_t* Data) noexcept
{
    return static_cast<std::int16_t>(ReadU16(Data));
}

inline std::uint32_t ReadU32(const std::uint8_t* Data) noexcept
{
    return static_cast<std::uint32_t>(Data[0])
        | (static_cast<std::uint32_t>(Data[1]) << 8u)
        | (static_cast<std::uint32_t>(Data[2]) << 16u)
        | (static_cast<std::uint32_t>(Data[3]) << 24u);
}
} // namespace RA2ShpDetail

/// @brief Decodes one SHP Type 2 file. All reads are bounds checked; malformed input fails closed.
[[nodiscard]] inline bool TryDecodeShp(std::span<const std::uint8_t> Bytes, FShpFile& Out,
    std::string* OutError = nullptr)
{
    using namespace RA2ShpDetail;

    Out = FShpFile{};
    const std::uint8_t* Data = Bytes.data();
    const std::size_t Size   = Bytes.size();

    if (Data == nullptr || Size < 8u)
    {
        SetError(OutError, "Truncated SHP header");
        return false;
    }

    // File header: u16 reserved, u16 width, u16 height, u16 frameCount. Every shipped file
    // stores zero in the reserved field, matching the reference decoder's validation.
    const std::uint16_t Reserved = ReadU16(Data + 0);
    Out.Width      = ReadU16(Data + 2);
    Out.Height     = ReadU16(Data + 4);
    Out.FrameCount = ReadU16(Data + 6);

    if (Reserved != 0u)
    {
        SetError(OutError, "Invalid SHP header (reserved field is not zero)");
        return false;
    }

    if (Out.Width == 0u || Out.Height == 0u || Out.Width > KShpMaxDimension || Out.Height > KShpMaxDimension)
    {
        SetError(OutError, "Invalid SHP dimensions");
        return false;
    }
    if (Out.FrameCount == 0u || Out.FrameCount > KShpMaxFrames)
    {
        SetError(OutError, "Invalid SHP frame count");
        return false;
    }

    const std::uint64_t TableEnd = 8ull + static_cast<std::uint64_t>(Out.FrameCount) * KShpFrameHeaderSize;
    if (TableEnd > Size)
    {
        SetError(OutError, "Truncated SHP frame table");
        return false;
    }

    // ── Frame table ────────────────────────────────────────────────────────────────────────────
    Out.Frames.resize(Out.FrameCount);
    std::vector<std::uint32_t> DataOffsets;
    DataOffsets.reserve(Out.FrameCount);
    std::uint64_t TotalPixels = 0u;

    for (std::uint32_t FrameIndex = 0; FrameIndex < Out.FrameCount; ++FrameIndex)
    {
        const std::uint8_t* Raw = Data + 8u + static_cast<std::size_t>(FrameIndex) * KShpFrameHeaderSize;
        FShpFrame& Frame = Out.Frames[FrameIndex];
        Frame.Header.X           = ReadI16(Raw + 0);
        Frame.Header.Y           = ReadI16(Raw + 2);
        Frame.Header.Width       = ReadU16(Raw + 4);
        Frame.Header.Height      = ReadU16(Raw + 6);
        Frame.Header.RawFlags    = ReadU32(Raw + 8);
        Frame.Header.Compression = static_cast<std::uint8_t>(Frame.Header.RawFlags & 0xFFu);
        Frame.Header.RadarColor[0] = Raw[12];
        Frame.Header.RadarColor[1] = Raw[13];
        Frame.Header.RadarColor[2] = Raw[14];
        Frame.Header.DataOffset  = ReadU32(Raw + 20);

        if (Frame.Header.Width > KShpMaxDimension || Frame.Header.Height > KShpMaxDimension)
        {
            SetError(OutError, "SHP frame exceeds the dimension limit");
            return false;
        }

        const bool bHasPayload = Frame.Header.Width != 0u && Frame.Header.Height != 0u && Frame.Header.DataOffset != 0u;
        if (!bHasPayload)
        {
            // Empty frames stay transparent. Their unused format bytes are ignored on purpose.
            continue;
        }

        if (Frame.Header.X < 0 || Frame.Header.Y < 0
            || static_cast<std::uint32_t>(Frame.Header.X) + Frame.Header.Width > Out.Width
            || static_cast<std::uint32_t>(Frame.Header.Y) + Frame.Header.Height > Out.Height)
        {
            SetError(OutError, "SHP frame crop exceeds the canvas");
            return false;
        }
        if (Frame.Header.Compression > 3u)
        {
            SetError(OutError, "Unsupported SHP frame compression");
            return false;
        }
        if (Frame.Header.DataOffset < TableEnd || Frame.Header.DataOffset >= Size)
        {
            SetError(OutError, "SHP frame data offset is out of range");
            return false;
        }
        DataOffsets.push_back(Frame.Header.DataOffset);

        TotalPixels += static_cast<std::uint64_t>(Frame.Header.Width) * Frame.Header.Height;
        if (TotalPixels > 256ull * 1024ull * 1024ull)
        {
            SetError(OutError, "SHP decoded pixel budget exceeded");
            return false;
        }
    }

    std::sort(DataOffsets.begin(), DataOffsets.end());
    DataOffsets.erase(std::unique(DataOffsets.begin(), DataOffsets.end()), DataOffsets.end());

    auto FindPayloadEnd = [&DataOffsets, Size](std::uint32_t Offset) noexcept -> std::size_t
    {
        const auto It = std::upper_bound(DataOffsets.begin(), DataOffsets.end(), Offset);
        return (It == DataOffsets.end()) ? Size : static_cast<std::size_t>(*It);
    };

    // ── Frame payloads ────────────────────────────────────────────────────────────────────────
    for (std::uint32_t FrameIndex = 0; FrameIndex < Out.FrameCount; ++FrameIndex)
    {
        FShpFrame& Frame = Out.Frames[FrameIndex];
        const bool bHasPayload = Frame.Header.Width != 0u && Frame.Header.Height != 0u && Frame.Header.DataOffset != 0u;
        if (!bHasPayload)
        {
            continue;
        }

        const std::uint32_t Width  = Frame.Header.Width;
        const std::uint32_t Height = Frame.Header.Height;
        const std::size_t PixelCount = static_cast<std::size_t>(Width) * Height;
        const std::size_t PayloadEnd = FindPayloadEnd(Frame.Header.DataOffset);
        std::size_t Cursor = Frame.Header.DataOffset;
        Frame.Pixels.assign(PixelCount, 0u);

        const std::uint8_t Compression = Frame.Header.Compression;
        if (Compression <= 1u)
        {
            if (PayloadEnd - Cursor < PixelCount)
            {
                SetError(OutError, "Truncated uncompressed SHP frame");
                return false;
            }
            std::memcpy(Frame.Pixels.data(), Data + Cursor, PixelCount);
            continue;
        }

        if (Compression == 2u)
        {
            // Literal scanlines: each row is prefixed by a u16 length that includes itself.
            for (std::uint32_t Row = 0; Row < Height; ++Row)
            {
                if (PayloadEnd - Cursor < 2u)
                {
                    SetError(OutError, "Truncated literal SHP scanline header");
                    return false;
                }
                const std::uint32_t RowLength = ReadU16(Data + Cursor);
                Cursor += 2u;
                if (RowLength != Width + 2u || PayloadEnd - Cursor < Width)
                {
                    SetError(OutError, "Invalid literal SHP scanline length");
                    return false;
                }
                std::memcpy(Frame.Pixels.data() + static_cast<std::size_t>(Row) * Width, Data + Cursor, Width);
                Cursor += Width;
            }
            continue;
        }

        // Compression == 3: RLE-Zero scanlines, again length-prefixed by a u16 including itself.
        for (std::uint32_t Row = 0; Row < Height; ++Row)
        {
            if (PayloadEnd - Cursor < 2u)
            {
                SetError(OutError, "Truncated RLE-Zero SHP row header");
                return false;
            }
            const std::uint32_t RowLength = ReadU16(Data + Cursor);
            Cursor += 2u;
            if (RowLength < 2u || RowLength > (Width + 1u) * 2u + 2u || PayloadEnd - Cursor < RowLength - 2u)
            {
                SetError(OutError, "Invalid RLE-Zero SHP row length");
                return false;
            }

            const std::uint8_t* Encoded = Data + Cursor;
            const std::size_t EncodedSize = RowLength - 2u;
            Cursor += EncodedSize;

            std::vector<std::uint8_t> Line;
            Line.reserve(static_cast<std::size_t>(Width) + 1u);
            std::size_t Pos = 0u;
            while (Pos < EncodedSize)
            {
                const std::uint8_t Value = Encoded[Pos++];
                if (Value == 0u)
                {
                    if (Pos >= EncodedSize)
                    {
                        SetError(OutError, "Truncated RLE-Zero SHP run");
                        return false;
                    }
                    const std::uint32_t Run = Encoded[Pos++];
                    Line.insert(Line.end(), Run, 0u);
                }
                else
                {
                    Line.push_back(Value);
                }

                if (Line.size() > Width)
                {
                    // Retail data occasionally encodes one transparent pixel past the crop edge
                    // at the very end of a scanline. Drop it instead of shifting the next row.
                    if (Line.size() == static_cast<std::size_t>(Width) + 1u && Pos == EncodedSize)
                    {
                        Line.pop_back();
                    }
                    else
                    {
                        SetError(OutError, "RLE-Zero SHP row exceeds the frame width");
                        return false;
                    }
                }
            }
            if (Line.size() < Width)
            {
                Line.resize(Width, 0u);
            }
            std::memcpy(Frame.Pixels.data() + static_cast<std::size_t>(Row) * Width, Line.data(), Width);
        }
    }

    return true;
}

} // namespace ClassicRTS::RA2::Assets
