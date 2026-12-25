// Copyright (c) 2026 Maho Engine contributors.
/// @file
/// @brief RA2 isometric `.tmp` (`.tem` / `.sno` / `.urb`) terrain tile decoder.
///
/// Binary layout verified against the shipped tile corpus:
///   * 16-byte header: `u32 tileCountX, u32 tileCountY, u32 tileWidth(60), u32 tileHeight(30)`;
///   * `tileCountX * tileCountY` little-endian `u32` offsets at +16 (`0` = empty cell);
///     `ra2/isotemp/clear01.tem` = 1x1, first offset 20; `water01.tem` = 2x2, offsets 32/1884/3736/5588;
///   * 52-byte cell header (offsets relative to the cell start):
///       +0  i32 X, i32 Y
///       +8  u32 ExtraDataOffset, +12 u32 ZDataOffset, +16 u32 ExtraZDataOffset
///       +20 i32 ExtraX, +24 i32 ExtraY, +28 u32 ExtraWidth, +32 u32 ExtraHeight
///       +36 u8 Flags, +40 u8 Height, +41 u8 TerrainType, +42 u8 RampType
///       +43 u8 RadarColorLeft[3], +46 u8 RadarColorRight[3]
///     Bytes +37..+39 and +49..+51 are reserved (0xCD fill in the shipped files) and preserved
///     in `Reserved0`/`Reserved1` for diagnostics;
///   * +52  900-byte base diamond (rows of 4, 8, ..., 60, ..., 8, 4 pixels);
///   * +952 900-byte Z map (all shipped cells set ZDataOffset = 952; `flags & 0x02`);
///   * ExtraDataOffset points past the Z map (1852) when `flags & 0x01` and the cell carries
///     cliff/building extra pixels (`ExtraWidth * ExtraHeight` bytes).
///
/// Observed flags in the first 300 tile files are exactly 0xCA (no extra pixels) and 0xCB
/// (extra pixels present); the decoder only relies on bit 0 for that decision.
#pragma once

#include "RA2AssetTypes.h"
#include "RA2PaletteDecoder.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <string>
#include <vector>

namespace ClassicRTS::RA2::Assets
{

inline constexpr std::uint32_t KTmpHeaderSize       = 16u;
inline constexpr std::uint32_t KTmpCellHeaderSize   = 52u;
inline constexpr std::uint32_t KTmpBasePixelCount   = 900u;
inline constexpr std::uint32_t KTmpTileWidth        = 60u;
inline constexpr std::uint32_t KTmpTileHeight       = 30u;
inline constexpr std::uint8_t  KTmpFlagExtraData    = 0x01u;
inline constexpr std::uint8_t  KTmpFlagZData        = 0x02u;

struct FTmpCellHeader
{
    std::int32_t  X                 = 0;
    std::int32_t  Y                 = 0;
    std::uint32_t ExtraDataOffset   = 0;
    std::uint32_t ZDataOffset       = 0;
    std::uint32_t ExtraZDataOffset  = 0;
    std::int32_t  ExtraX            = 0;
    std::int32_t  ExtraY            = 0;
    std::uint32_t ExtraWidth        = 0;
    std::uint32_t ExtraHeight       = 0;
    std::uint8_t  Flags             = 0;
    std::uint8_t  Reserved0[3]      = { 0u, 0u, 0u };
    std::uint8_t  Height            = 0;
    std::uint8_t  TerrainType       = 0;
    std::uint8_t  RampType          = 0;
    std::uint8_t  RadarColorLeft[3] = { 0u, 0u, 0u };
    std::uint8_t  RadarColorRight[3]= { 0u, 0u, 0u };
    std::uint8_t  Reserved1[3]      = { 0u, 0u, 0u };
};

struct FTmpCell
{
    FTmpCellHeader Header;
    bool bEmpty = false;
    /// Exactly `KTmpBasePixelCount` palette indices when not empty.
    std::vector<std::uint8_t> BasePixels;
    /// Optional 900-byte per-pixel Z map (present when `ZDataOffset` is in range).
    std::vector<std::uint8_t> ZData;
    /// Optional cliff/building extra pixels, `ExtraWidth * ExtraHeight` indices.
    std::vector<std::uint8_t> ExtraPixels;

    [[nodiscard]] bool HasExtraPixels() const noexcept
    {
        return !ExtraPixels.empty()
            && ExtraPixels.size() == static_cast<std::size_t>(Header.ExtraWidth) * Header.ExtraHeight;
    }
};

struct FTmpFile
{
    std::uint32_t TileCountX = 0;
    std::uint32_t TileCountY = 0;
    std::uint32_t TileWidth  = 0;
    std::uint32_t TileHeight = 0;
    std::vector<FTmpCell> Cells;

    [[nodiscard]] bool IsValid() const noexcept
    {
        return TileCountX != 0u && TileCountY != 0u && TileWidth == KTmpTileWidth
            && TileHeight == KTmpTileHeight
            && Cells.size() == static_cast<std::size_t>(TileCountX) * TileCountY;
    }
};

struct FTmpImageOptions
{
    /// Palette index 0 is the transparent sentinel for TMP pixels.
    bool bIndexZeroTransparent = true;
    bool bDrawBasePixels       = true;
    bool bDrawExtraPixels      = true;
};

namespace RA2TmpDetail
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
} // namespace RA2TmpDetail

/// @brief Decodes one `.tem` / `.sno` / `.urb` file.
[[nodiscard]] inline bool TryDecodeTmp(std::span<const std::uint8_t> Bytes, FTmpFile& Out,
    std::string* OutError = nullptr)
{
    using namespace RA2TmpDetail;

    Out = FTmpFile{};
    const std::uint8_t* Data = Bytes.data();
    const std::size_t Size   = Bytes.size();
    if (Data == nullptr || Size < KTmpHeaderSize)
    {
        SetError(OutError, "Truncated TMP header");
        return false;
    }

    Out.TileCountX = ReadU32(Data + 0);
    Out.TileCountY = ReadU32(Data + 4);
    Out.TileWidth  = ReadU32(Data + 8);
    Out.TileHeight = ReadU32(Data + 12);

    const std::uint64_t CellCount = static_cast<std::uint64_t>(Out.TileCountX) * Out.TileCountY;
    const std::uint64_t TableEnd  = KTmpHeaderSize + CellCount * 4ull;
    if (Out.TileWidth != KTmpTileWidth || Out.TileHeight != KTmpTileHeight
        || CellCount == 0u || CellCount > 4096u || TableEnd > Size)
    {
        SetError(OutError, "Unsupported TMP geometry");
        return false;
    }

    Out.Cells.resize(static_cast<std::size_t>(CellCount));
    for (std::size_t CellIndex = 0; CellIndex < Out.Cells.size(); ++CellIndex)
    {
        const std::uint32_t CellOffset = ReadU32(Data + KTmpHeaderSize + CellIndex * 4u);
        FTmpCell& Cell = Out.Cells[CellIndex];
        if (CellOffset == 0u)
        {
            Cell.bEmpty = true;
            continue;
        }
        if (CellOffset < TableEnd || static_cast<std::uint64_t>(CellOffset) + KTmpCellHeaderSize + KTmpBasePixelCount > Size)
        {
            SetError(OutError, "Truncated TMP cell");
            return false;
        }

        const std::uint8_t* Raw = Data + CellOffset;
        FTmpCellHeader& Header = Cell.Header;
        Header.X                = ReadI32(Raw + 0);
        Header.Y                = ReadI32(Raw + 4);
        Header.ExtraDataOffset  = ReadU32(Raw + 8);
        Header.ZDataOffset      = ReadU32(Raw + 12);
        Header.ExtraZDataOffset = ReadU32(Raw + 16);
        Header.ExtraX           = ReadI32(Raw + 20);
        Header.ExtraY           = ReadI32(Raw + 24);
        Header.ExtraWidth       = ReadU32(Raw + 28);
        Header.ExtraHeight      = ReadU32(Raw + 32);
        Header.Flags            = Raw[36];
        Header.Reserved0[0]     = Raw[37];
        Header.Reserved0[1]     = Raw[38];
        Header.Reserved0[2]     = Raw[39];
        Header.Height           = Raw[40];
        Header.TerrainType      = Raw[41];
        Header.RampType         = Raw[42];
        Header.RadarColorLeft[0]  = Raw[43];
        Header.RadarColorLeft[1]  = Raw[44];
        Header.RadarColorLeft[2]  = Raw[45];
        Header.RadarColorRight[0] = Raw[46];
        Header.RadarColorRight[1] = Raw[47];
        Header.RadarColorRight[2] = Raw[48];
        Header.Reserved1[0]     = Raw[49];
        Header.Reserved1[1]     = Raw[50];
        Header.Reserved1[2]     = Raw[51];

        Cell.BasePixels.assign(Raw + KTmpCellHeaderSize, Raw + KTmpCellHeaderSize + KTmpBasePixelCount);

        // Optional Z map: 900 bytes at the cell-relative ZDataOffset.
        if (Header.ZDataOffset != 0u
            && static_cast<std::uint64_t>(CellOffset) + Header.ZDataOffset + KTmpBasePixelCount <= Size)
        {
            const std::uint8_t* ZRaw = Data + CellOffset + Header.ZDataOffset;
            Cell.ZData.assign(ZRaw, ZRaw + KTmpBasePixelCount);
        }

        // Optional extra pixels (cliffs, shorelines, building tops, ...).
        const std::uint64_t ExtraCount = static_cast<std::uint64_t>(Header.ExtraWidth) * Header.ExtraHeight;
        if ((Header.Flags & KTmpFlagExtraData) != 0u && ExtraCount != 0u)
        {
            if (ExtraCount > 4ull * 1024ull * 1024ull
                || Header.ExtraDataOffset < KTmpCellHeaderSize + KTmpBasePixelCount
                || static_cast<std::uint64_t>(CellOffset) + Header.ExtraDataOffset + ExtraCount > Size)
            {
                SetError(OutError, "Invalid TMP extra pixel extent");
                return false;
            }
            const std::uint8_t* ExtraRaw = Data + CellOffset + Header.ExtraDataOffset;
            Cell.ExtraPixels.assign(ExtraRaw, ExtraRaw + static_cast<std::size_t>(ExtraCount));
        }
        else if ((Header.Flags & KTmpFlagExtraData) != 0u && ExtraCount == 0u)
        {
            // Observed on cells whose ExtraWidth/Height were left as 0xCDCDCDCD without data.
            Cell.ExtraPixels.clear();
        }
    }
    return true;
}

/// @brief Non-failing convenience overload.
[[nodiscard]] inline FTmpFile DecodeTmp(std::span<const std::uint8_t> Bytes, std::string* OutError = nullptr)
{
    FTmpFile Result;
    if (!TryDecodeTmp(Bytes, Result, OutError))
    {
        Result = FTmpFile{};
    }
    return Result;
}

/// @brief Returns the width of base-diamond row `Row` (0..28): 4, 8, ..., 60, ..., 8, 4.
[[nodiscard]] constexpr std::uint32_t TmpDiamondRowWidth(std::uint32_t Row) noexcept
{
    const std::uint32_t Down = Row + 1u;
    const std::uint32_t Up   = (KTmpTileHeight - 1u) - Row; // 29 - row for a 29-row diamond
    return 4u * ((Down < Up) ? Down : Up);
}

/// @brief Renders one TMP cell (base diamond + optional extra pixels) as RGBA.
///
/// The image origin is the union of the base diamond and the extra-pixel rectangle in
/// cell-local space; `OffsetX/OffsetY` hold that union's origin, i.e. a consumer draws the
/// image at `cellOrigin + Offset` and the pixels land exactly where RA2 would place them.
[[nodiscard]] inline FRgbaImage RenderTmpCell(const FTmpCell& Cell, const FPalette256& Palette,
    const FTmpImageOptions& Options = {})
{
    FRgbaImage Result;
    if (Cell.bEmpty || Cell.BasePixels.size() != KTmpBasePixelCount)
    {
        return Result;
    }

    std::int32_t MinX = 0;
    std::int32_t MinY = 0;
    std::int32_t MaxX = static_cast<std::int32_t>(KTmpTileWidth);
    std::int32_t MaxY = static_cast<std::int32_t>(KTmpTileHeight);
    const bool bHasExtra = Options.bDrawExtraPixels && Cell.HasExtraPixels();
    if (bHasExtra)
    {
        // ExtraX/ExtraY are authored in the tile-set space; the stored offset is cell-relative.
        const std::int32_t ExtraLocalX = Cell.Header.ExtraX - Cell.Header.X;
        const std::int32_t ExtraLocalY = Cell.Header.ExtraY - Cell.Header.Y;
        MinX = std::min(MinX, ExtraLocalX);
        MinY = std::min(MinY, ExtraLocalY);
        MaxX = std::max(MaxX, ExtraLocalX + static_cast<std::int32_t>(Cell.Header.ExtraWidth));
        MaxY = std::max(MaxY, ExtraLocalY + static_cast<std::int32_t>(Cell.Header.ExtraHeight));
    }
    if (MaxX <= MinX || MaxY <= MinY)
    {
        return Result;
    }

    Result.Allocate(static_cast<std::uint32_t>(MaxX - MinX), static_cast<std::uint32_t>(MaxY - MinY), MinX, MinY);

    auto PutIndex = [&Result, &Palette, &Options](std::int32_t X, std::int32_t Y, std::uint8_t Index) noexcept
    {
        if (Index == KPaletteTransparentIndex && Options.bIndexZeroTransparent)
        {
            return;
        }
        Result.SetPixel(static_cast<std::uint32_t>(X - Result.OffsetX), static_cast<std::uint32_t>(Y - Result.OffsetY), Palette[Index]);
    };

    if (Options.bDrawBasePixels)
    {
        std::size_t Cursor = 0u;
        for (std::uint32_t Row = 0; Row < KTmpTileHeight - 1u; ++Row)
        {
            const std::uint32_t RowWidth = TmpDiamondRowWidth(Row);
            const std::int32_t X0 = static_cast<std::int32_t>((KTmpTileWidth - RowWidth) / 2u);
            for (std::uint32_t Column = 0; Column < RowWidth; ++Column)
            {
                PutIndex(X0 + static_cast<std::int32_t>(Column), static_cast<std::int32_t>(Row), Cell.BasePixels[Cursor + Column]);
            }
            Cursor += RowWidth;
        }
    }

    if (bHasExtra)
    {
        const std::int32_t ExtraLocalX = Cell.Header.ExtraX - Cell.Header.X;
        const std::int32_t ExtraLocalY = Cell.Header.ExtraY - Cell.Header.Y;
        for (std::uint32_t Row = 0; Row < Cell.Header.ExtraHeight; ++Row)
        {
            for (std::uint32_t Column = 0; Column < Cell.Header.ExtraWidth; ++Column)
            {
                PutIndex(ExtraLocalX + static_cast<std::int32_t>(Column),
                    ExtraLocalY + static_cast<std::int32_t>(Row),
                    Cell.ExtraPixels[static_cast<std::size_t>(Row) * Cell.Header.ExtraWidth + Column]);
            }
        }
    }
    return Result;
}

/// @brief Composites every cell of a tile set at its authored `(X, Y)` position.
[[nodiscard]] inline FRgbaImage RenderTmpTileSet(const FTmpFile& File, const FPalette256& Palette,
    const FTmpImageOptions& Options = {})
{
    FRgbaImage Result;
    if (!File.IsValid())
    {
        return Result;
    }

    struct FRendered
    {
        const FTmpCell* Cell = nullptr;
        FRgbaImage Image;
    };
    std::vector<FRendered> Rendered;
    Rendered.reserve(File.Cells.size());
    std::int32_t MinX = 0;
    std::int32_t MinY = 0;
    std::int32_t MaxX = 0;
    std::int32_t MaxY = 0;
    bool bAny = false;

    for (const FTmpCell& Cell : File.Cells)
    {
        if (Cell.bEmpty)
        {
            continue;
        }
        FRgbaImage Image = RenderTmpCell(Cell, Palette, Options);
        if (!Image.IsValid())
        {
            continue;
        }
        const std::int32_t X0 = Cell.Header.X + Image.OffsetX;
        const std::int32_t Y0 = Cell.Header.Y + Image.OffsetY;
        const std::int32_t X1 = X0 + static_cast<std::int32_t>(Image.Width);
        const std::int32_t Y1 = Y0 + static_cast<std::int32_t>(Image.Height);
        if (!bAny)
        {
            MinX = X0;
            MinY = Y0;
            MaxX = X1;
            MaxY = Y1;
            bAny = true;
        }
        else
        {
            MinX = std::min(MinX, X0);
            MinY = std::min(MinY, Y0);
            MaxX = std::max(MaxX, X1);
            MaxY = std::max(MaxY, Y1);
        }
        Rendered.push_back(FRendered{ &Cell, std::move(Image) });
    }
    if (!bAny || MaxX <= MinX || MaxY <= MinY)
    {
        return Result;
    }

    Result.Allocate(static_cast<std::uint32_t>(MaxX - MinX), static_cast<std::uint32_t>(MaxY - MinY), MinX, MinY);
    for (const FRendered& Entry : Rendered)
    {
        const std::int32_t DstX = Entry.Cell->Header.X + Entry.Image.OffsetX - MinX;
        const std::int32_t DstY = Entry.Cell->Header.Y + Entry.Image.OffsetY - MinY;
        for (std::uint32_t Row = 0; Row < Entry.Image.Height; ++Row)
        {
            for (std::uint32_t Column = 0; Column < Entry.Image.Width; ++Column)
            {
                const std::uint8_t* Source = Entry.Image.Pixel(Column, Row);
                if (Source == nullptr || Source[3] == 0u)
                {
                    continue;
                }
                Result.SetPixel(static_cast<std::uint32_t>(DstX + static_cast<std::int32_t>(Column)),
                    static_cast<std::uint32_t>(DstY + static_cast<std::int32_t>(Row)),
                    FRgb8{ Source[0], Source[1], Source[2] }, Source[3]);
            }
        }
    }
    return Result;
}

/// @brief Distinguishes real TMP tiles from the SHP overlays that share the terrain extensions.
///
/// Real unpacked data mixes both: of 3,169 `.tem`/`.sno`/`.urb` files in the decode tree, 2,323
/// are TMP and 846 are SHP files (low/high bridge pieces, craters, crates, ...; e.g.
/// `ra2/isosnow/lobrdg01.sno` is a valid SHP with header 0/180/120/6). Callers should check this
/// classifier before choosing the TMP or SHP path.
enum class ERA2TerrainAssetKind : std::uint8_t
{
    Unknown = 0,
    Tmp = 1,
    Shp = 2,
};

[[nodiscard]] inline ERA2TerrainAssetKind ClassifyTerrainAsset(std::span<const std::uint8_t> Bytes) noexcept
{
    using namespace RA2TmpDetail;
    if (Bytes.size() >= KTmpHeaderSize)
    {
        const std::uint32_t TileX = ReadU32(Bytes.data() + 0);
        const std::uint32_t TileY = ReadU32(Bytes.data() + 4);
        if (ReadU32(Bytes.data() + 8) == KTmpTileWidth && ReadU32(Bytes.data() + 12) == KTmpTileHeight
            && TileX != 0u && TileY != 0u && static_cast<std::uint64_t>(TileX) * TileY <= 4096u
            && KTmpHeaderSize + static_cast<std::uint64_t>(TileX) * TileY * 4ull <= Bytes.size())
        {
            return ERA2TerrainAssetKind::Tmp;
        }
    }
    if (Bytes.size() >= 8u)
    {
        const std::uint16_t Reserved = ReadU16(Bytes.data() + 0);
        const std::uint16_t Width = ReadU16(Bytes.data() + 2);
        const std::uint16_t Height = ReadU16(Bytes.data() + 4);
        const std::uint16_t Frames = ReadU16(Bytes.data() + 6);
        if (Reserved == 0u && Width != 0u && Height != 0u && Width <= 4096u && Height <= 4096u
            && Frames != 0u && Frames <= 4096u
            && 8ull + static_cast<std::uint64_t>(Frames) * 24ull <= Bytes.size())
        {
            return ERA2TerrainAssetKind::Shp;
        }
    }
    return ERA2TerrainAssetKind::Unknown;
}

} // namespace ClassicRTS::RA2::Assets
