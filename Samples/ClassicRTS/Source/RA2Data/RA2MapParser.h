// Copyright (c) 2026 Maho Engine contributors.
/// @file
/// @brief Native RA2/YR `.map` / `.mpr` / `.mmx` parser with complete Base64 + LCW (Format80)
///        decompression (plus the LZO1X codec actually used by shipped `[IsoMapPack5]` blocks).
///
/// Decoded data:
///   - `[IsoMapPack5]`: 11-byte records `rx:s16, ry:s16, tile:u24, zero:u8, subTile:u8, level:u8,
///     iceGrowth:u8` -> real isometric tile indices, elevation and ice growth;
///   - `[OverlayPack]` / `[OverlayDataPack]`: 512x512 overlay-type and ore/veins data planes;
///   - `[Map]`, `[Basic]`, `[Header]`, `[Waypoints]`, `[Houses]`, `[Countries]`, `[Units]`,
///     `[Infantry]`, `[Structures]`, `[Aircraft]`, `[Terrain]`, `[Smudge]`, `[Triggers]`, `[Tags]`,
///     `[Events]`, `[Actions]`, `[TaskForces]`, `[ScriptTypes]`, `[TeamTypes]`, `[AITriggerTypes]`
///     and `[VariableNames]`.
///
/// R0 note: pure C++20. No platform APIs, no third-party libraries, no mutable static state.
#pragma once

#include "RA2AIDefs.h"
#include "RA2DataUtil.h"
#include "RA2IniParser.h"

#include <VFS/IVFS.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace ClassicRTS::RA2::Data
{

enum class EPackCodec : std::uint8_t
{
    Auto = 0, ///< Per block: try LCW/Format80, then LZO1X (shipped IsoMapPack5 is LZO, overlays are LCW).
    Lcw,
    Lzo1x,
};

/// @brief Low-level map-pack codecs. Public so offline tools/tests can verify the algorithms
///        directly without instantiating a full map.
namespace RA2Pack
{

[[nodiscard]] bool LcwDecompress(std::span<const std::uint8_t> Source, std::size_t ExpectedSize,
    std::vector<std::uint8_t>& Out, std::string* OutError = nullptr);

[[nodiscard]] bool Lzo1xDecompress(std::span<const std::uint8_t> Source, std::size_t ExpectedSize,
    std::vector<std::uint8_t>& Out, std::string* OutError = nullptr);

[[nodiscard]] bool DecodeBase64Pack(std::string_view Base64Text, EPackCodec Codec,
    std::vector<std::uint8_t>& Out, std::string* OutError = nullptr);

/// @brief Concatenates the numbered Base64 values of a section in integer-key order, Base64-decodes
///        the stream and decompresses every `<u16 packedSize, u16 rawSize>` block.
[[nodiscard]] bool DecodeSection(const FRA2IniDocument& Ini, std::string_view SectionName, EPackCodec Codec,
    std::vector<std::uint8_t>& Out, std::string* OutError = nullptr);

} // namespace RA2Pack

struct FRA2MapRect
{
    std::int32_t X = 0;
    std::int32_t Y = 0;
    std::int32_t Width = 0;
    std::int32_t Height = 0;
};

struct FRA2MapBasic
{
    std::string Name;
    std::string UIName;
    std::string Player;
    std::string Theme;
    std::string Briefing;
    std::string NextScenario;
    std::string AltNextScenario;
    std::string Action;
    std::string Win;
    std::string Lose;
    std::string Intro;
    std::string PostScore;
    std::string PreMapSelect;

    std::int32_t MultiplayerOnly = 0;
    std::int32_t Percent = 0;
    std::int32_t InitTime = 0;
    std::int32_t NewINIFormat = 0;
    std::int32_t CarryOverCap = 0;
    double CarryOverMoney = 0.0;

    bool bEndOfGame = false;
    bool bOfficial = false;
    bool bSkipMapSelect = false;
    bool bSkipScore = false;
    bool bOneTimeOnly = false;
    bool bFreeRadar = false;
    bool bIgnoreGlobalAITriggers = false;
    bool bIceGrowthEnabled = false;
    bool bTiberiumGrowthEnabled = false;
    bool bVeinGrowthEnabled = false;
    bool bTrainCrate = false;
    bool bTruckCrate = false;

    std::vector<std::string> AllowableUnits;
    std::vector<std::string> AllowableUnitMaximums;
};

struct FRA2MapHeader
{
    std::int32_t Width = 0;
    std::int32_t Height = 0;
    std::int32_t StartX = 0;
    std::int32_t StartY = 0;
    std::int32_t NumberStartingPoints = 0;
};

struct FRA2MapWaypoint
{
    std::int32_t Number = 0;
    std::int32_t X = 0;
    std::int32_t Y = 0;
    std::uint32_t RawValue = 0;
};

struct FRA2MapHouse
{
    std::int32_t Index = 0;
    std::string Name;
};

enum class EMapObjectFamily : std::uint8_t
{
    Unit = 0,
    Infantry,
    Structure,
    Aircraft,
};

struct FRA2MapObject
{
    EMapObjectFamily Family = EMapObjectFamily::Unit;
    std::string Owner;
    std::string Type;
    std::int32_t Health = 0;
    std::int32_t X = 0;
    std::int32_t Y = 0;
    std::int32_t SubCell = 0;
    std::int32_t Facing = 0;
    std::string Mission;
    std::string Tag;
    std::int32_t Veterancy = 0;
    std::int32_t Group = -1;
    std::int32_t High = 0;
    std::int32_t FollowsIndex = -1;
    bool bHasSubCell = false;
    bool bAutoCreateNoRecruitable = false;
    bool bAutoCreateYesRecruitable = false;

    // `[Structures]` fields 8..17.
    bool bHasStructureFields = false;
    std::int32_t AiSellable = 0;
    std::int32_t AiRebuildable = 0;
    std::int32_t PoweredOn = 1;
    std::int32_t Upgrades = 0;
    std::int32_t Spotlight = 0;
    std::string Upgrade1;
    std::string Upgrade2;
    std::string Upgrade3;
    std::int32_t AiRepairable = 0;
    std::int32_t Nominal = 0;

    std::vector<std::string> RawFields;
};

struct FRA2MapTerrainObject
{
    std::int32_t CellNumber = 0;
    std::int32_t X = 0;
    std::int32_t Y = 0;
    std::string Type;
};

struct FRA2MapSmudge
{
    std::string Type;
    std::int32_t X = 0;
    std::int32_t Y = 0;
    std::int32_t Ignore = 0;
};

struct FRA2MapTrigger
{
    std::string Id;
    std::string House;
    std::string LinkedTrigger;
    std::string Name;
    std::int32_t Disabled = 0;
    std::int32_t Easy = 1;
    std::int32_t Normal = 1;
    std::int32_t Hard = 1;
    std::int32_t Transferable = 0;
};

struct FRA2MapTag
{
    std::string Id;
    std::int32_t Persistence = 0;
    std::string Name;
    std::string TriggerId;
};

struct FRA2MapEventClause
{
    std::int32_t EventId = 0;
    std::array<std::string, 2> Parameters;
};

struct FRA2MapActionClause
{
    std::int32_t ActionId = 0;
    std::array<std::string, 7> Parameters;
};

struct FRA2MapEventBlock
{
    std::string TriggerId;
    std::vector<FRA2MapEventClause> Events;
};

struct FRA2MapActionBlock
{
    std::string TriggerId;
    std::vector<FRA2MapActionClause> Actions;
};

struct FRA2MapVariable
{
    std::string Name;
    std::int32_t InitialValue = 0;
};

struct FRA2MapCellTag
{
    std::int32_t CellNumber = 0;
    std::int32_t X = 0;
    std::int32_t Y = 0;
    std::string TagId;
};

/// @brief One decoded 11-byte IsoMapPack5 record. `TileIndex` is the 24-bit tile number; the 4th
///        byte of the on-disk dword is exposed as `ZeroByte` (always 0 in shipped maps).
struct FRA2IsoTile
{
    std::int32_t X = 0;
    std::int32_t Y = 0;
    std::uint32_t TileIndex = 0;
    std::uint8_t ZeroByte = 0;
    std::uint8_t SubTile = 0;
    std::uint8_t Level = 0;
    std::uint8_t IceGrowth = 0;
    bool bNoTile = false; ///< `TileIndex == 0xFFFF` (engine "clear tile" marker)
};

struct FRA2IsoTerrainLayer
{
    std::vector<FRA2IsoTile> Tiles;
    std::unordered_map<std::uint32_t, std::size_t> Lookup; ///< key = (x<<16)|y (bit pattern)
    std::int32_t OriginX = 0;
    std::int32_t OriginY = 0;
    std::uint32_t Columns = 0;
    std::uint32_t Rows = 0;
    std::size_t DuplicateCount = 0;

    /// @brief key = (uint16(x) << 16) | uint16(y).
    [[nodiscard]] static constexpr std::uint32_t CellKey(std::int32_t X, std::int32_t Y) noexcept
    {
        return (static_cast<std::uint32_t>(static_cast<std::uint16_t>(X)) << 16u) |
            static_cast<std::uint32_t>(static_cast<std::uint16_t>(Y));
    }

    [[nodiscard]] const FRA2IsoTile* Find(std::int32_t X, std::int32_t Y) const
    {
        const auto It = Lookup.find(CellKey(X, Y));
        return (It == Lookup.end()) ? nullptr : &Tiles[It->second];
    }

    void Clear()
    {
        Tiles.clear();
        Lookup.clear();
        OriginX = 0;
        OriginY = 0;
        Columns = 0;
        Rows = 0;
        DuplicateCount = 0;
    }
};

/// @brief The shipped 512x512 overlay planes. Types are `[OverlayTypes]` dense ids; `0xFF` is empty.
///        Data bytes carry the ore/veins richness used by the harvester loop.
struct FRA2OverlayLayer
{
    static constexpr std::uint32_t KGrid = 512u;
    static constexpr std::size_t   KCellCount = static_cast<std::size_t>(KGrid) * static_cast<std::size_t>(KGrid);
    static constexpr std::uint8_t  KEmpty = 0xFFu;

    std::vector<std::uint8_t> Types;
    std::vector<std::uint8_t> Data;
    bool bHasTypes = false;
    bool bHasData = false;

    [[nodiscard]] std::uint8_t TypeAt(std::int32_t X, std::int32_t Y) const noexcept
    {
        if (!bHasTypes || X < 0 || Y < 0 || X >= static_cast<std::int32_t>(KGrid) || Y >= static_cast<std::int32_t>(KGrid))
        {
            return KEmpty;
        }
        return Types[static_cast<std::size_t>(Y) * KGrid + static_cast<std::size_t>(X)];
    }

    [[nodiscard]] std::uint8_t DataAt(std::int32_t X, std::int32_t Y) const noexcept
    {
        if (!bHasData || X < 0 || Y < 0 || X >= static_cast<std::int32_t>(KGrid) || Y >= static_cast<std::int32_t>(KGrid))
        {
            return 0u;
        }
        return Data[static_cast<std::size_t>(Y) * KGrid + static_cast<std::size_t>(X)];
    }

    void Clear()
    {
        Types.clear();
        Data.clear();
        bHasTypes = false;
        bHasData = false;
    }
};

struct FRA2MapData
{
    FRA2IniDocument Ini;

    bool bParsed = false;
    std::vector<std::string> Diagnostics;

    std::string Name;
    std::string UIName;
    std::string Theater;
    FRA2MapRect Size;
    FRA2MapRect LocalSize;
    bool bHasSize = false;
    bool bHasLocalSize = false;

    FRA2MapBasic Basic;
    FRA2MapHeader Header;
    std::vector<FRA2MapWaypoint> Waypoints;
    std::vector<FRA2MapHouse> Houses;
    std::vector<std::string> Countries; ///< indexed by [Countries] keys
    std::vector<FRA2MapObject> Units;
    std::vector<FRA2MapObject> Infantry;
    std::vector<FRA2MapObject> Structures;
    std::vector<FRA2MapObject> Aircraft;
    std::vector<FRA2MapTerrainObject> Terrain;
    std::vector<FRA2MapSmudge> Smudge;
    std::vector<FRA2MapTrigger> Triggers;
    std::vector<FRA2MapTag> Tags;
    std::vector<FRA2MapEventBlock> EventBlocks;
    std::vector<FRA2MapActionBlock> ActionBlocks;
    std::vector<FRA2MapVariable> Variables;
    std::vector<FRA2MapCellTag> CellTags;
    std::unordered_map<std::string, bool> AITriggerEnable; ///< lower-case id -> yes/no

    FRA2AIDefinitionSet AI;

    FRA2IsoTerrainLayer IsoTerrain;
    bool bHasIsoMap = false;
    bool bIsoDecoded = false;

    FRA2OverlayLayer Overlay;
    bool bHasOverlayPack = false;
    bool bHasOverlayDataPack = false;

    std::vector<std::uint8_t> PreviewPack;
    bool bHasPreviewPack = false;

    void Clear()
    {
        Ini.Clear();
        bParsed = false;
        Diagnostics.clear();
        Name.clear();
        UIName.clear();
        Theater.clear();
        Size = FRA2MapRect{};
        LocalSize = FRA2MapRect{};
        bHasSize = false;
        bHasLocalSize = false;
        Basic = FRA2MapBasic{};
        Header = FRA2MapHeader{};
        Waypoints.clear();
        Houses.clear();
        Countries.clear();
        Units.clear();
        Infantry.clear();
        Structures.clear();
        Aircraft.clear();
        Terrain.clear();
        Smudge.clear();
        Triggers.clear();
        Tags.clear();
        EventBlocks.clear();
        ActionBlocks.clear();
        Variables.clear();
        CellTags.clear();
        AITriggerEnable.clear();
        AI.Clear();
        IsoTerrain.Clear();
        bHasIsoMap = false;
        bIsoDecoded = false;
        Overlay.Clear();
        bHasOverlayPack = false;
        bHasOverlayDataPack = false;
        PreviewPack.clear();
        bHasPreviewPack = false;
    }

    [[nodiscard]] const FRA2IsoTile* FindIsoTile(std::int32_t X, std::int32_t Y) const
    {
        return IsoTerrain.Find(X, Y);
    }

    [[nodiscard]] std::uint8_t OverlayTypeAt(std::int32_t X, std::int32_t Y) const noexcept
    {
        return Overlay.TypeAt(X, Y);
    }

    [[nodiscard]] std::uint8_t OverlayDataAt(std::int32_t X, std::int32_t Y) const noexcept
    {
        return Overlay.DataAt(X, Y);
    }

    bool Parse(std::string_view RawBytes, std::string* OutError = nullptr);
    bool ParseBytes(std::span<const std::byte> RawBytes, std::string* OutError = nullptr)
    {
        return Parse(std::string_view(reinterpret_cast<const char*>(RawBytes.data()), RawBytes.size()), OutError);
    }

    [[nodiscard]] static bool LoadFromVfs(Maho::IVirtualFileSystem& Vfs, std::string_view VirtualPath,
        FRA2MapData& Out, std::string* OutError = nullptr);

    /// @brief Decodes one `[IsoMapPack5]` section into raw 11-byte records.
    [[nodiscard]] static bool DecodeIsoMapSection(const FRA2IniDocument& Ini, FRA2IsoTerrainLayer& Out,
        std::string* OutError = nullptr);
};

// ── Implementation: pack codecs ────────────────────────────────────────────────────────────────

namespace PackDetail
{

[[nodiscard]] inline bool FailPack(std::string* OutError, const char* Message)
{
    if (OutError != nullptr)
    {
        *OutError = Message;
    }
    return false;
}

[[nodiscard]] inline std::uint16_t ReadU16(const std::uint8_t* Ptr) noexcept
{
    return static_cast<std::uint16_t>(Ptr[0] | (static_cast<std::uint16_t>(Ptr[1]) << 8u));
}

[[nodiscard]] inline std::uint32_t ReadU32(const std::uint8_t* Ptr) noexcept
{
    return static_cast<std::uint32_t>(Ptr[0]) | (static_cast<std::uint32_t>(Ptr[1]) << 8u) |
        (static_cast<std::uint32_t>(Ptr[2]) << 16u) | (static_cast<std::uint32_t>(Ptr[3]) << 24u);
}

} // namespace PackDetail

namespace RA2Pack
{

inline bool LcwDecompress(std::span<const std::uint8_t> Source, std::size_t ExpectedSize,
    std::vector<std::uint8_t>& Out, std::string* OutError)
{
    Out.clear();
    if (ExpectedSize > 64u * 1024u * 1024u)
    {
        return PackDetail::FailPack(OutError, "LCW expected size too large");
    }
    Out.reserve(ExpectedSize);

    const std::uint8_t* S = Source.data();
    const std::size_t N = Source.size();
    std::size_t I = 0;
    bool bRelative = (N > 0u && S[0] == 0u);
    if (bRelative)
    {
        I = 1u;
    }
    auto Fail = [&](const char* Message) -> bool { return PackDetail::FailPack(OutError, Message); };
    auto TakeByte = [&](std::uint8_t& Value) -> bool
    {
        if (I >= N)
        {
            return false;
        }
        Value = S[I++];
        return true;
    };
    auto TakeWord = [&](std::uint16_t& Value) -> bool
    {
        if (N - I < 2u)
        {
            return false;
        }
        Value = static_cast<std::uint16_t>(S[I] | (static_cast<std::uint16_t>(S[I + 1u]) << 8u));
        I += 2u;
        return true;
    };

    while (I < N)
    {
        const std::uint8_t C = S[I++];
        if (C == 0x80u)
        {
            if (Out.size() != ExpectedSize)
            {
                return Fail("LCW output size mismatch");
            }
            return true;
        }
        if (C < 0x80u)
        {
            std::uint8_t Low = 0;
            if (!TakeByte(Low))
            {
                return Fail("Truncated LCW back-reference");
            }
            const std::size_t Count = static_cast<std::size_t>(C >> 4) + 3u;
            const std::size_t Distance = (static_cast<std::size_t>(C & 0x0Fu) << 8u) | Low;
            if (Distance == 0u || Distance > Out.size())
            {
                return Fail("Invalid LCW back-reference");
            }
            if (Out.size() + Count > ExpectedSize)
            {
                return Fail("LCW output overflow");
            }
            std::size_t Pos = Out.size() - Distance;
            for (std::size_t K = 0; K < Count; ++K)
            {
                Out.push_back(Out[Pos + K]);
            }
        }
        else if (C < 0xC0u)
        {
            const std::size_t Count = static_cast<std::size_t>(C & 0x3Fu);
            if (Count > N - I || Out.size() + Count > ExpectedSize)
            {
                return Fail("LCW literal overflow");
            }
            Out.insert(Out.end(), S + I, S + I + Count);
            I += Count;
        }
        else if (C == 0xFEu)
        {
            std::uint16_t Count = 0;
            if (!TakeWord(Count) || I >= N)
            {
                return Fail("Truncated LCW repeat");
            }
            const std::uint8_t Value = S[I++];
            if (Out.size() + static_cast<std::size_t>(Count) > ExpectedSize)
            {
                return Fail("LCW repeat overflow");
            }
            Out.insert(Out.end(), static_cast<std::size_t>(Count), Value);
        }
        else
        {
            std::size_t Count = 0;
            if (C == 0xFFu)
            {
                std::uint16_t LongCount = 0;
                if (!TakeWord(LongCount))
                {
                    return Fail("Truncated LCW long copy count");
                }
                Count = LongCount;
            }
            else
            {
                Count = static_cast<std::size_t>(C & 0x3Fu) + 3u;
            }
            std::uint16_t Position = 0;
            if (!TakeWord(Position))
            {
                return Fail("Truncated LCW copy offset");
            }
            if (Count > ExpectedSize - Out.size())
            {
                return Fail("LCW copy overflow");
            }
            std::size_t Pos = 0;
            if (bRelative)
            {
                if (Position == 0 || Position > Out.size())
                {
                    return Fail("Invalid LCW relative copy");
                }
                Pos = Out.size() - Position;
            }
            else
            {
                Pos = Position;
            }
            for (std::size_t K = 0; K < Count; ++K)
            {
                if (Pos + K >= Out.size())
                {
                    return Fail("Invalid LCW copy range");
                }
                Out.push_back(Out[Pos + K]);
            }
        }
    }
    return Fail("Missing LCW terminator");
}

inline bool Lzo1xDecompress(std::span<const std::uint8_t> Source, std::size_t ExpectedSize,
    std::vector<std::uint8_t>& Out, std::string* OutError)
{
    Out.clear();
    if (ExpectedSize > 64u * 1024u * 1024u || Source.empty())
    {
        return PackDetail::FailPack(OutError, "Invalid LZO block");
    }
    Out.reserve(ExpectedSize);
    const std::uint8_t* S = Source.data();
    const std::size_t N = Source.size();
    std::size_t Pos = 0;

    auto Fail = [&](const char* Message) -> bool { return PackDetail::FailPack(OutError, Message); };
    auto Take = [&](std::uint8_t& Value) -> bool
    {
        if (Pos >= N)
        {
            return false;
        }
        Value = S[Pos++];
        return true;
    };
    auto Word = [&](std::uint16_t& Value) -> bool
    {
        if (N - Pos < 2u)
        {
            return false;
        }
        Value = static_cast<std::uint16_t>(S[Pos] | (static_cast<std::uint16_t>(S[Pos + 1u]) << 8u));
        Pos += 2u;
        return true;
    };
    auto Extended = [&](std::size_t& Value) -> bool
    {
        std::size_t Total = 0;
        for (;;)
        {
            std::uint8_t Byte = 0;
            if (!Take(Byte))
            {
                return false;
            }
            if (Byte != 0u)
            {
                Value = Total + static_cast<std::size_t>(Byte);
                return true;
            }
            Total += 255u;
            if (Total > ExpectedSize)
            {
                return false;
            }
        }
    };
    auto Literal = [&](std::size_t Count) -> bool
    {
        if (Count > N - Pos || Count > ExpectedSize - Out.size())
        {
            return false;
        }
        Out.insert(Out.end(), S + Pos, S + Pos + Count);
        Pos += Count;
        return true;
    };
    auto Repeat = [&](std::size_t Distance, std::size_t Count) -> bool
    {
        if (Distance == 0u || Distance > Out.size() || Count > ExpectedSize - Out.size())
        {
            return false;
        }
        for (std::size_t K = 0; K < Count; ++K)
        {
            Out.push_back(Out[Out.size() - Distance]);
        }
        return true;
    };

    std::uint8_t Command = 0;
    if (!Take(Command))
    {
        return Fail("Empty LZO block");
    }
    int State = 0; ///< 0, 1..3 or >=4 (number of trailing literal bytes)
    if (Command > 17u)
    {
        const std::size_t Count = static_cast<std::size_t>(Command) - 17u;
        if (!Literal(Count))
        {
            return Fail("LZO literal overflow");
        }
        State = (Count >= 4u) ? 4 : static_cast<int>(Count);
        if (!Take(Command))
        {
            return Fail("Truncated LZO command");
        }
    }

    for (;;)
    {
        const std::size_t C = Command;
        if (C < 16u)
        {
            if (State == 0)
            {
                std::size_t Count = 0;
                if (C == 0u)
                {
                    std::size_t Extra = 0;
                    if (!Extended(Extra))
                    {
                        return Fail("Truncated LZO long literal");
                    }
                    Count = 18u + Extra;
                }
                else
                {
                    Count = C + 3u;
                }
                if (!Literal(Count))
                {
                    return Fail("LZO literal overflow");
                }
                State = 4;
                if (!Take(Command))
                {
                    return Fail("Truncated LZO command");
                }
                continue;
            }
            std::uint8_t Byte = 0;
            if (!Take(Byte))
            {
                return Fail("Truncated LZO match");
            }
            std::size_t Distance = 1u + (C >> 2u) + (static_cast<std::size_t>(Byte) << 2u);
            if (State == 4)
            {
                Distance += 2048u;
            }
            if (!Repeat(Distance, (State == 4) ? 3u : 2u))
            {
                return Fail("Invalid LZO match");
            }
            const std::size_t Trail = C & 3u;
            if (!Literal(Trail))
            {
                return Fail("LZO trail literal overflow");
            }
            State = static_cast<int>(Trail);
            if (!Take(Command))
            {
                return Fail("Truncated LZO command");
            }
        }
        else if (C >= 64u)
        {
            std::uint8_t Byte = 0;
            if (!Take(Byte))
            {
                return Fail("Truncated LZO match");
            }
            const std::size_t Distance = 1u + ((C >> 2u) & 7u) + (static_cast<std::size_t>(Byte) << 3u);
            if (!Repeat(Distance, (C >> 5u) + 1u))
            {
                return Fail("Invalid LZO match");
            }
            const std::size_t Trail = C & 3u;
            if (!Literal(Trail))
            {
                return Fail("LZO trail literal overflow");
            }
            State = static_cast<int>(Trail);
            if (!Take(Command))
            {
                return Fail("Truncated LZO command");
            }
        }
        else if (C >= 32u)
        {
            std::size_t Count = C & 31u;
            if (Count == 0u)
            {
                std::size_t Extra = 0;
                if (!Extended(Extra))
                {
                    return Fail("Truncated LZO length");
                }
                Count = 31u + Extra;
            }
            std::uint16_t W = 0;
            if (!Word(W))
            {
                return Fail("Truncated LZO match offset");
            }
            if (!Repeat(1u + (static_cast<std::size_t>(W) >> 2u), Count + 2u))
            {
                return Fail("Invalid LZO match");
            }
            const std::size_t Trail = W & 3u;
            if (!Literal(Trail))
            {
                return Fail("LZO trail literal overflow");
            }
            State = static_cast<int>(Trail);
            if (!Take(Command))
            {
                return Fail("Truncated LZO command");
            }
        }
        else
        {
            std::size_t Count = C & 7u;
            if (Count == 0u)
            {
                std::size_t Extra = 0;
                if (!Extended(Extra))
                {
                    return Fail("Truncated LZO length");
                }
                Count = 7u + Extra;
            }
            std::uint16_t W = 0;
            if (!Word(W))
            {
                return Fail("Truncated LZO match offset");
            }
            const std::size_t Distance = ((C & 8u) << 11u) + (static_cast<std::size_t>(W) >> 2u);
            if (Distance == 0u)
            {
                if (C != 17u || W != 0u || Pos != N || Out.size() != ExpectedSize)
                {
                    return Fail("Invalid LZO terminator or output size");
                }
                return true;
            }
            if (!Repeat(16384u + Distance, Count + 2u))
            {
                return Fail("Invalid LZO match");
            }
            const std::size_t Trail = W & 3u;
            if (!Literal(Trail))
            {
                return Fail("LZO trail literal overflow");
            }
            State = static_cast<int>(Trail);
            if (!Take(Command))
            {
                return Fail("Truncated LZO command");
            }
        }
    }
}

inline bool DecodeBase64Pack(std::string_view Base64Text, EPackCodec Codec, std::vector<std::uint8_t>& Out,
    std::string* OutError)
{
    Out.clear();
    std::vector<std::uint8_t> Data;
    if (!Detail::DecodeBase64(Base64Text, Data))
    {
        return PackDetail::FailPack(OutError, "Invalid Base64 pack");
    }
    if (Data.empty())
    {
        return PackDetail::FailPack(OutError, "Empty Base64 pack");
    }

    std::size_t Offset = 0;
    while (Offset < Data.size())
    {
        if (Data.size() - Offset < 4u)
        {
            return PackDetail::FailPack(OutError, "Truncated pack block header");
        }
        const std::uint16_t Packed = PackDetail::ReadU16(Data.data() + Offset);
        const std::uint16_t Raw = PackDetail::ReadU16(Data.data() + Offset + 2u);
        Offset += 4u;
        if (Packed == 0u && Raw == 0u)
        {
            if (Offset == Data.size())
            {
                break;
            }
            return PackDetail::FailPack(OutError, "Unexpected zero-size pack block");
        }
        if (Packed == 0u || Raw == 0u || Packed > Data.size() - Offset)
        {
            return PackDetail::FailPack(OutError, "Invalid pack block size");
        }
        if (Out.size() + Raw > 64u * 1024u * 1024u)
        {
            return PackDetail::FailPack(OutError, "Pack output overflow");
        }

        std::vector<std::uint8_t> Block;
        bool bOk = false;
        if (Codec == EPackCodec::Lcw)
        {
            bOk = LcwDecompress(std::span<const std::uint8_t>(Data.data() + Offset, Packed), Raw, Block, OutError);
        }
        else if (Codec == EPackCodec::Lzo1x)
        {
            bOk = Lzo1xDecompress(std::span<const std::uint8_t>(Data.data() + Offset, Packed), Raw, Block, OutError);
        }
        else
        {
            std::string LcwError;
            bOk = LcwDecompress(std::span<const std::uint8_t>(Data.data() + Offset, Packed), Raw, Block, &LcwError);
            if (!bOk)
            {
                Block.clear();
                std::string LzoError;
                bOk = Lzo1xDecompress(std::span<const std::uint8_t>(Data.data() + Offset, Packed), Raw, Block, &LzoError);
                if (!bOk && OutError != nullptr)
                {
                    *OutError = "LCW: " + LcwError + "; LZO1X: " + LzoError;
                }
            }
        }
        if (!bOk)
        {
            return false;
        }
        if (Block.size() != Raw)
        {
            return PackDetail::FailPack(OutError, "Pack block output size mismatch");
        }
        Out.insert(Out.end(), Block.begin(), Block.end());
        Offset += Packed;
    }
    if (OutError != nullptr)
    {
        OutError->clear();
    }
    return true;
}

inline bool DecodeSection(const FRA2IniDocument& Ini, std::string_view SectionName, EPackCodec Codec,
    std::vector<std::uint8_t>& Out, std::string* OutError)
{
    Out.clear();
    const FRA2IniSection* Section = Ini.FindSection(SectionName);
    if (Section == nullptr)
    {
        if (OutError != nullptr)
        {
            *OutError = "Missing map pack section: " + std::string(SectionName);
        }
        return false;
    }
    std::vector<std::pair<std::int64_t, std::string_view>> Parts;
    std::size_t Total = 0;
    for (const FRA2IniEntry& Entry : Section->Entries)
    {
        std::int64_t Key = 0;
        if (Detail::TryParseInt64(Entry.Key, Key))
        {
            Parts.emplace_back(Key, std::string_view(Entry.Value));
            Total += Entry.Value.size();
        }
    }
    if (Parts.empty())
    {
        if (OutError != nullptr)
        {
            *OutError = "Empty map pack section: " + std::string(SectionName);
        }
        return false;
    }
    std::sort(Parts.begin(), Parts.end(), [](const auto& A, const auto& B) { return A.first < B.first; });
    std::string Joined;
    Joined.reserve(Total);
    for (const auto& Part : Parts)
    {
        Joined.append(Part.second);
    }
    return DecodeBase64Pack(Joined, Codec, Out, OutError);
}

} // namespace RA2Pack

// ── Implementation: map section parsing ────────────────────────────────────────────────────────

namespace MapDetail
{

inline std::int32_t ToI32(const std::vector<std::string>& Fields, std::size_t Index, std::int32_t Default = 0)
{
    if (Index >= Fields.size())
    {
        return Default;
    }
    std::int64_t Value = 0;
    return Detail::TryParseInt64(Fields[Index], Value) ? static_cast<std::int32_t>(Value) : Default;
}

inline double ToDouble(const std::vector<std::string>& Fields, std::size_t Index, double Default = 0.0)
{
    if (Index >= Fields.size())
    {
        return Default;
    }
    double Value = 0.0;
    return Detail::TryParseDouble(Fields[Index], Value) ? Value : Default;
}

inline bool ReadRect(const FRA2IniDocument& Ini, std::string_view Key, FRA2MapRect& Out)
{
    const std::vector<std::string> Fields = Ini.GetList("Map", Key, false);
    if (Fields.size() < 4u)
    {
        return false;
    }
    std::int64_t X = 0, Y = 0, W = 0, H = 0;
    if (!Detail::TryParseInt64(Fields[0], X) || !Detail::TryParseInt64(Fields[1], Y) ||
        !Detail::TryParseInt64(Fields[2], W) || !Detail::TryParseInt64(Fields[3], H))
    {
        return false;
    }
    Out.X = static_cast<std::int32_t>(X);
    Out.Y = static_cast<std::int32_t>(Y);
    Out.Width = static_cast<std::int32_t>(W);
    Out.Height = static_cast<std::int32_t>(H);
    return true;
}

inline FRA2MapObject ParseObjectRow(EMapObjectFamily Family, std::string_view Csv)
{
    FRA2MapObject Object;
    Object.Family = Family;
    Object.RawFields = Detail::SplitCsvKeepEmpty(Csv, true);
    const std::vector<std::string>& F = Object.RawFields;
    if (F.size() < 2u)
    {
        return Object;
    }
    Object.Owner = F[0];
    Object.Type = F[1];
    Object.Health = ToI32(F, 2);
    Object.X = ToI32(F, 3);
    Object.Y = ToI32(F, 4);

    switch (Family)
    {
    case EMapObjectFamily::Infantry:
        Object.bHasSubCell = true;
        Object.SubCell = ToI32(F, 5);
        Object.Mission = (F.size() > 6u) ? F[6] : std::string{};
        Object.Facing = ToI32(F, 7);
        Object.Tag = (F.size() > 8u) ? F[8] : std::string{};
        Object.Veterancy = ToI32(F, 9);
        Object.Group = ToI32(F, 10, -1);
        Object.High = ToI32(F, 11);
        Object.bAutoCreateNoRecruitable = ToI32(F, 12) != 0;
        Object.bAutoCreateYesRecruitable = ToI32(F, 13) != 0;
        break;
    case EMapObjectFamily::Structure:
        Object.bHasStructureFields = true;
        Object.Facing = ToI32(F, 5);
        Object.Tag = (F.size() > 6u) ? F[6] : std::string{};
        Object.AiSellable = ToI32(F, 7);
        Object.AiRebuildable = ToI32(F, 8);
        Object.PoweredOn = ToI32(F, 9, 1);
        Object.Upgrades = ToI32(F, 10);
        Object.Spotlight = ToI32(F, 11);
        Object.Upgrade1 = (F.size() > 12u) ? F[12] : std::string{};
        Object.Upgrade2 = (F.size() > 13u) ? F[13] : std::string{};
        Object.Upgrade3 = (F.size() > 14u) ? F[14] : std::string{};
        Object.AiRepairable = ToI32(F, 15);
        Object.Nominal = ToI32(F, 16);
        break;
    case EMapObjectFamily::Unit:
    case EMapObjectFamily::Aircraft:
    default:
        Object.Facing = ToI32(F, 5);
        Object.Mission = (F.size() > 6u) ? F[6] : std::string{};
        Object.Tag = (F.size() > 7u) ? F[7] : std::string{};
        Object.Veterancy = ToI32(F, 8);
        Object.Group = ToI32(F, 9, -1);
        Object.High = ToI32(F, 10);
        Object.FollowsIndex = ToI32(F, 11, -1);
        Object.bAutoCreateNoRecruitable = ToI32(F, 12) != 0;
        Object.bAutoCreateYesRecruitable = ToI32(F, 13) != 0;
        break;
    }
    return Object;
}

inline void ParseObjectFamily(const FRA2IniDocument& Ini, std::string_view SectionName, EMapObjectFamily Family,
    std::vector<FRA2MapObject>& Out)
{
    const FRA2IniSection* Section = Ini.FindSection(SectionName);
    if (Section == nullptr)
    {
        return;
    }
    for (const FRA2IniEntry& Entry : Section->Entries)
    {
        Out.push_back(ParseObjectRow(Family, Entry.Value));
    }
}

inline void ParseBasic(const FRA2IniDocument& Ini, FRA2MapBasic& Out)
{
    Out = FRA2MapBasic{};
    Out.Name = Ini.GetString("Basic", "Name");
    Out.UIName = Ini.GetString("Basic", "UIName");
    Out.Player = Ini.GetString("Basic", "Player");
    Out.Theme = Ini.GetString("Basic", "Theme");
    Out.Briefing = Ini.GetString("Basic", "Briefing");
    Out.NextScenario = Ini.GetString("Basic", "NextScenario");
    Out.AltNextScenario = Ini.GetString("Basic", "AltNextScenario");
    Out.Action = Ini.GetString("Basic", "Action");
    Out.Win = Ini.GetString("Basic", "Win");
    Out.Lose = Ini.GetString("Basic", "Lose");
    Out.Intro = Ini.GetString("Basic", "Intro");
    Out.PostScore = Ini.GetString("Basic", "PostScore");
    Out.PreMapSelect = Ini.GetString("Basic", "PreMapSelect");
    Out.MultiplayerOnly = static_cast<std::int32_t>(Ini.GetInt("Basic", "MultiplayerOnly", 0));
    Out.Percent = static_cast<std::int32_t>(Ini.GetInt("Basic", "Percent", 0));
    Out.InitTime = static_cast<std::int32_t>(Ini.GetInt("Basic", "InitTime", 0));
    Out.NewINIFormat = static_cast<std::int32_t>(Ini.GetInt("Basic", "NewINIFormat", 0));
    Out.CarryOverCap = static_cast<std::int32_t>(Ini.GetInt("Basic", "CarryOverCap", 0));
    Out.CarryOverMoney = Ini.GetDouble("Basic", "CarryOverMoney", 0.0);
    Out.bEndOfGame = Ini.GetBool("Basic", "EndOfGame", false);
    Out.bOfficial = Ini.GetBool("Basic", "Official", false);
    Out.bSkipMapSelect = Ini.GetBool("Basic", "SkipMapSelect", false);
    Out.bSkipScore = Ini.GetBool("Basic", "SkipScore", false);
    Out.bOneTimeOnly = Ini.GetBool("Basic", "OneTimeOnly", false);
    Out.bFreeRadar = Ini.GetBool("Basic", "FreeRadar", false);
    Out.bIgnoreGlobalAITriggers = Ini.GetBool("Basic", "IgnoreGlobalAITriggers", false);
    Out.bIceGrowthEnabled = Ini.GetBool("Basic", "IceGrowthEnabled", false);
    Out.bTiberiumGrowthEnabled = Ini.GetBool("Basic", "TiberiumGrowthEnabled", false);
    Out.bVeinGrowthEnabled = Ini.GetBool("Basic", "VeinGrowthEnabled", false);
    Out.bTrainCrate = Ini.GetBool("Basic", "TrainCrate", false);
    Out.bTruckCrate = Ini.GetBool("Basic", "TruckCrate", false);
    Out.AllowableUnits = Ini.GetList("Basic", "AllowableUnits");
    Out.AllowableUnitMaximums = Ini.GetList("Basic", "AllowableUnitMaximums");
}

} // namespace MapDetail

inline bool FRA2MapData::DecodeIsoMapSection(const FRA2IniDocument& Ini, FRA2IsoTerrainLayer& Out,
    std::string* OutError)
{
    Out.Clear();
    if (!Ini.HasSection("IsoMapPack5"))
    {
        if (OutError != nullptr)
        {
            *OutError = "Map has no IsoMapPack5 section";
        }
        return false;
    }
    std::vector<std::uint8_t> Raw;
    if (!RA2Pack::DecodeSection(Ini, "IsoMapPack5", EPackCodec::Auto, Raw, OutError))
    {
        return false;
    }
    // Shipped maps terminate the IsoMapPack5 stream with a 4-byte zero trailer; strip it.
    if ((Raw.size() % 11u) == 4u && Raw.size() >= 4u && Raw[Raw.size() - 4u] == 0u && Raw[Raw.size() - 3u] == 0u &&
        Raw[Raw.size() - 2u] == 0u && Raw[Raw.size() - 1u] == 0u)
    {
        Raw.resize(Raw.size() - 4u);
    }
    if ((Raw.size() % 11u) != 0u)
    {
        if (OutError != nullptr)
        {
            *OutError = "IsoMapPack5 record stream is not a multiple of 11 bytes";
        }
        return false;
    }
    const std::size_t RecordCount = Raw.size() / 11u;
    Out.Tiles.reserve(RecordCount);
    Out.Lookup.reserve(RecordCount);

    std::int32_t MinX = 0, MinY = 0, MaxX = 0, MaxY = 0;
    bool bFirst = true;
    for (std::size_t Record = 0; Record < RecordCount; ++Record)
    {
        const std::uint8_t* P = Raw.data() + Record * 11u;
        FRA2IsoTile Tile;
        Tile.X = static_cast<std::int16_t>(P[0] | (static_cast<std::uint16_t>(P[1]) << 8u));
        Tile.Y = static_cast<std::int16_t>(P[2] | (static_cast<std::uint16_t>(P[3]) << 8u));
        Tile.TileIndex = static_cast<std::uint32_t>(P[4]) | (static_cast<std::uint32_t>(P[5]) << 8u) |
            (static_cast<std::uint32_t>(P[6]) << 16u);
        Tile.ZeroByte = P[7];
        Tile.SubTile = P[8];
        Tile.Level = P[9];
        Tile.IceGrowth = P[10];
        Tile.bNoTile = (Tile.TileIndex == 0xFFFFu);

        if (bFirst)
        {
            MinX = MaxX = Tile.X;
            MinY = MaxY = Tile.Y;
            bFirst = false;
        }
        else
        {
            MinX = (std::min)(MinX, Tile.X);
            MaxX = (std::max)(MaxX, Tile.X);
            MinY = (std::min)(MinY, Tile.Y);
            MaxY = (std::max)(MaxY, Tile.Y);
        }

        const std::uint32_t Key = FRA2IsoTerrainLayer::CellKey(Tile.X, Tile.Y);
        const auto Existing = Out.Lookup.find(Key);
        if (Existing != Out.Lookup.end())
        {
            ++Out.DuplicateCount;
            Existing->second = Out.Tiles.size();
        }
        else
        {
            Out.Lookup.emplace(Key, Out.Tiles.size());
        }
        Out.Tiles.push_back(Tile);
    }
    if (!Out.Tiles.empty())
    {
        Out.OriginX = MinX;
        Out.OriginY = MinY;
        Out.Columns = static_cast<std::uint32_t>(MaxX - MinX + 1);
        Out.Rows = static_cast<std::uint32_t>(MaxY - MinY + 1);
    }
    if (OutError != nullptr)
    {
        OutError->clear();
    }
    return true;
}

inline bool FRA2MapData::Parse(std::string_view RawBytes, std::string* OutError)
{
    Clear();
    std::string IniError;

    // `.mmx` map packs carry a 116-byte binary header followed by the INI payload. The shipped
    // files all begin the payload with `[MultiMaps]`; strip the header and keep the INI intact.
    std::string_view IniText = RawBytes;
    if (IniText.size() > 116u && IniText.substr(116u, 11u) == "[MultiMaps]")
    {
        bool bBinaryPrefix = false;
        for (std::size_t Index = 0; Index < 116u; ++Index)
        {
            const unsigned char Ch = static_cast<unsigned char>(IniText[Index]);
            if ((Ch < 0x20u && Ch != '\t' && Ch != '\r' && Ch != '\n') || Ch >= 0x7Fu)
            {
                bBinaryPrefix = true;
                break;
            }
        }
        if (bBinaryPrefix)
        {
            IniText.remove_prefix(116u);
        }
    }

    if (!FRA2IniDocument::Parse(IniText, Ini, {}, &IniError))
    {
        Diagnostics.push_back("INI: " + IniError);
        if (OutError != nullptr)
        {
            *OutError = IniError;
        }
        return false;
    }

    // [Map]
    Theater = Ini.GetString("Map", "Theater");
    bHasSize = MapDetail::ReadRect(Ini, "Size", Size) && Size.Width > 0 && Size.Height > 0;
    if (!bHasSize)
    {
        Diagnostics.emplace_back("Missing/invalid [Map] Size");
        if (OutError != nullptr) { *OutError = Diagnostics.back(); }
        return false;
    }
    bHasLocalSize = MapDetail::ReadRect(Ini, "LocalSize", LocalSize);

    // [Basic] / [Header]
    MapDetail::ParseBasic(Ini, Basic);
    Name = Basic.Name;
    UIName = Basic.UIName;
    Header.Width = static_cast<std::int32_t>(Ini.GetInt("Header", "Width", 0));
    Header.Height = static_cast<std::int32_t>(Ini.GetInt("Header", "Height", 0));
    Header.StartX = static_cast<std::int32_t>(Ini.GetInt("Header", "StartX", 0));
    Header.StartY = static_cast<std::int32_t>(Ini.GetInt("Header", "StartY", 0));
    Header.NumberStartingPoints = static_cast<std::int32_t>(Ini.GetInt("Header", "NumberStartingPoints", 0));

    // [Waypoints]
    {
        const FRA2IniSection* Section = Ini.FindSection("Waypoints");
        if (Section != nullptr)
        {
            for (const FRA2IniEntry& Entry : Section->Entries)
            {
                std::int64_t Number = 0;
                std::int64_t RawValue = 0;
                if (!Detail::TryParseInt64(Entry.Key, Number) || !Detail::TryParseInt64(Entry.Value, RawValue))
                {
                    continue;
                }
                FRA2MapWaypoint Waypoint;
                Waypoint.Number = static_cast<std::int32_t>(Number);
                Waypoint.RawValue = static_cast<std::uint32_t>(RawValue);
                Waypoint.X = static_cast<std::int32_t>(RawValue % 1000);
                Waypoint.Y = static_cast<std::int32_t>(RawValue / 1000);
                Waypoints.push_back(Waypoint);
            }
            std::sort(Waypoints.begin(), Waypoints.end(),
                [](const FRA2MapWaypoint& A, const FRA2MapWaypoint& B) { return A.Number < B.Number; });
        }
    }
    // [Header] coordinates stay in Ini. Only [Waypoints] supplies numbered records.

    // [Houses]
    {
        const FRA2IniSection* Section = Ini.FindSection("Houses");
        if (Section != nullptr)
        {
            for (const FRA2IniEntry& Entry : Section->Entries)
            {
                std::int64_t Index = 0;
                if (Detail::TryParseInt64(Entry.Key, Index))
                {
                    Houses.push_back(FRA2MapHouse{ static_cast<std::int32_t>(Index), Entry.Value });
                }
            }
            std::sort(Houses.begin(), Houses.end(),
                [](const FRA2MapHouse& A, const FRA2MapHouse& B) { return A.Index < B.Index; });
        }
    }

    // [Countries] type list
    {
        const FRA2IniSection* Section = Ini.FindSection("Countries");
        if (Section != nullptr)
        {
            std::vector<std::pair<std::int64_t, std::string>> Entries;
            for (const FRA2IniEntry& Entry : Section->Entries)
            {
                std::int64_t Index = 0;
                if (Detail::TryParseInt64(Entry.Key, Index))
                {
                    Entries.emplace_back(Index, Entry.Value);
                }
            }
            std::sort(Entries.begin(), Entries.end(),
                [](const auto& A, const auto& B) { return A.first < B.first; });
            for (const auto& [Index, Country] : Entries)
            {
                (void)Index;
                Countries.push_back(Country);
            }
        }
    }

    // Placed objects.
    MapDetail::ParseObjectFamily(Ini, "Units", EMapObjectFamily::Unit, Units);
    MapDetail::ParseObjectFamily(Ini, "Infantry", EMapObjectFamily::Infantry, Infantry);
    MapDetail::ParseObjectFamily(Ini, "Structures", EMapObjectFamily::Structure, Structures);
    MapDetail::ParseObjectFamily(Ini, "Aircraft", EMapObjectFamily::Aircraft, Aircraft);

    // [Terrain]
    {
        const FRA2IniSection* Section = Ini.FindSection("Terrain");
        if (Section != nullptr)
        {
            for (const FRA2IniEntry& Entry : Section->Entries)
            {
                std::int64_t Cell = 0;
                if (!Detail::TryParseInt64(Entry.Key, Cell))
                {
                    continue;
                }
                FRA2MapTerrainObject Object;
                Object.CellNumber = static_cast<std::int32_t>(Cell);
                Object.X = static_cast<std::int32_t>(Cell % 1000);
                Object.Y = static_cast<std::int32_t>(Cell / 1000);
                Object.Type = Entry.Value;
                Terrain.push_back(std::move(Object));
            }
        }
    }

    // [Smudge]
    {
        const FRA2IniSection* Section = Ini.FindSection("Smudge");
        if (Section != nullptr)
        {
            for (const FRA2IniEntry& Entry : Section->Entries)
            {
                const std::vector<std::string> Fields = Detail::SplitCsv(Entry.Value, true, false);
                if (Fields.size() < 3u)
                {
                    continue;
                }
                FRA2MapSmudge Item;
                Item.Type = Fields[0];
                Item.X = MapDetail::ToI32(Fields, 1);
                Item.Y = MapDetail::ToI32(Fields, 2);
                Item.Ignore = MapDetail::ToI32(Fields, 3);
                Smudge.push_back(std::move(Item));
            }
        }
    }

    // [Triggers]
    {
        const FRA2IniSection* Section = Ini.FindSection("Triggers");
        if (Section != nullptr)
        {
            for (const FRA2IniEntry& Entry : Section->Entries)
            {
                const std::vector<std::string> Fields = Detail::SplitCsvKeepEmpty(Entry.Value, true);
                FRA2MapTrigger Trigger;
                Trigger.Id = Entry.Key;
                if (Fields.size() > 0u) { Trigger.House = Fields[0]; }
                if (Fields.size() > 1u) { Trigger.LinkedTrigger = Fields[1]; }
                if (Fields.size() > 2u) { Trigger.Name = Fields[2]; }
                Trigger.Disabled = MapDetail::ToI32(Fields, 3);
                Trigger.Easy = MapDetail::ToI32(Fields, 4, 1);
                Trigger.Normal = MapDetail::ToI32(Fields, 5, 1);
                Trigger.Hard = MapDetail::ToI32(Fields, 6, 1);
                Trigger.Transferable = MapDetail::ToI32(Fields, 7);
                Triggers.push_back(std::move(Trigger));
            }
        }
    }

    // [Tags]
    {
        const FRA2IniSection* Section = Ini.FindSection("Tags");
        if (Section != nullptr)
        {
            for (const FRA2IniEntry& Entry : Section->Entries)
            {
                const std::vector<std::string> Fields = Detail::SplitCsvKeepEmpty(Entry.Value, true);
                FRA2MapTag Tag;
                Tag.Id = Entry.Key;
                Tag.Persistence = MapDetail::ToI32(Fields, 0);
                if (Fields.size() > 1u) { Tag.Name = Fields[1]; }
                if (Fields.size() > 2u) { Tag.TriggerId = Fields[2]; }
                Tags.push_back(std::move(Tag));
            }
        }
    }

    // [Events] / [Actions]
    {
        const FRA2IniSection* Section = Ini.FindSection("Events");
        if (Section != nullptr)
        {
            for (const FRA2IniEntry& Entry : Section->Entries)
            {
                const std::vector<std::string> Fields = Detail::SplitCsv(Entry.Value, true, false);
                if (Fields.empty())
                {
                    continue;
                }
                FRA2MapEventBlock Block;
                Block.TriggerId = Entry.Key;
                std::int64_t Count = 0;
                if (!Detail::TryParseInt64(Fields[0], Count))
                {
                    continue;
                }
                std::size_t Pos = 1u;
                for (std::int64_t I = 0; I < Count && Pos + 2u < Fields.size() + 0u; ++I)
                {
                    if (Pos + 2u >= Fields.size())
                    {
                        break;
                    }
                    FRA2MapEventClause Clause;
                    std::int64_t EventId = 0;
                    (void)Detail::TryParseInt64(Fields[Pos], EventId);
                    Clause.EventId = static_cast<std::int32_t>(EventId);
                    Clause.Parameters[0] = Fields[Pos + 1u];
                    Clause.Parameters[1] = Fields[Pos + 2u];
                    Block.Events.push_back(std::move(Clause));
                    Pos += 3u;
                }
                EventBlocks.push_back(std::move(Block));
            }
        }
    }
    {
        const FRA2IniSection* Section = Ini.FindSection("Actions");
        if (Section != nullptr)
        {
            for (const FRA2IniEntry& Entry : Section->Entries)
            {
                const std::vector<std::string> Fields = Detail::SplitCsv(Entry.Value, true, false);
                if (Fields.empty())
                {
                    continue;
                }
                FRA2MapActionBlock Block;
                Block.TriggerId = Entry.Key;
                std::int64_t Count = 0;
                if (!Detail::TryParseInt64(Fields[0], Count))
                {
                    continue;
                }
                std::size_t Pos = 1u;
                for (std::int64_t I = 0; I < Count && Pos + 7u <= Fields.size(); ++I)
                {
                    FRA2MapActionClause Clause;
                    std::int64_t ActionId = 0;
                    (void)Detail::TryParseInt64(Fields[Pos], ActionId);
                    Clause.ActionId = static_cast<std::int32_t>(ActionId);
                    for (std::size_t K = 0; K < 7u; ++K)
                    {
                        Clause.Parameters[K] = Fields[Pos + 1u + K];
                    }
                    Block.Actions.push_back(std::move(Clause));
                    Pos += 8u;
                }
                ActionBlocks.push_back(std::move(Block));
            }
        }
    }

    // [VariableNames]
    {
        const FRA2IniSection* Section = Ini.FindSection("VariableNames");
        if (Section != nullptr)
        {
            for (const FRA2IniEntry& Entry : Section->Entries)
            {
                const std::vector<std::string> Fields = Detail::SplitCsv(Entry.Value, true, false);
                if (Fields.empty())
                {
                    continue;
                }
                FRA2MapVariable Variable;
                Variable.Name = Fields[0];
                Variable.InitialValue = MapDetail::ToI32(Fields, 1);
                Variables.push_back(std::move(Variable));
            }
        }
    }

    // [CellTags]
    {
        const FRA2IniSection* Section = Ini.FindSection("CellTags");
        if (Section != nullptr)
        {
            for (const FRA2IniEntry& Entry : Section->Entries)
            {
                std::int64_t Cell = 0;
                if (!Detail::TryParseInt64(Entry.Key, Cell))
                {
                    continue;
                }
                FRA2MapCellTag Tag;
                Tag.CellNumber = static_cast<std::int32_t>(Cell);
                Tag.X = static_cast<std::int32_t>(Cell % 1000);
                Tag.Y = static_cast<std::int32_t>(Cell / 1000);
                Tag.TagId = Entry.Value;
                CellTags.push_back(std::move(Tag));
            }
        }
    }

    // Local AI definitions (map-local TaskForces / ScriptTypes / TeamTypes / AITriggerTypes).
    AIDetail::ParseGlobalAIDefinitions(Ini, AI);

    // [AITriggerTypesEnable]
    {
        const FRA2IniSection* Section = Ini.FindSection("AITriggerTypesEnable");
        if (Section != nullptr)
        {
            for (const FRA2IniEntry& Entry : Section->Entries)
            {
                bool bEnabled = false;
                if (!Detail::TryParseBool(Entry.Value, bEnabled))
                {
                    bEnabled = true; // ModEnc: in non-campaign maps "listed" means enabled.
                }
                AITriggerEnable.try_emplace(Detail::ToLowerAscii(Entry.Key), bEnabled);
            }
        }
    }

    // [IsoMapPack5]
    bHasIsoMap = Ini.HasSection("IsoMapPack5");
    if (bHasIsoMap)
    {
        std::string IsoError;
        bIsoDecoded = DecodeIsoMapSection(Ini, IsoTerrain, &IsoError);
        if (!bIsoDecoded)
        {
            Diagnostics.push_back("IsoMapPack5: " + IsoError);
        }
    }

    // [OverlayPack] / [OverlayDataPack] (512x512 planes, Format80)
    bHasOverlayPack = Ini.HasSection("OverlayPack");
    if (bHasOverlayPack)
    {
        std::string PackError;
        std::vector<std::uint8_t> Raw;
        if (RA2Pack::DecodeSection(Ini, "OverlayPack", EPackCodec::Lcw, Raw, &PackError) &&
            Raw.size() == FRA2OverlayLayer::KCellCount)
        {
            Overlay.Types = std::move(Raw);
            Overlay.bHasTypes = true;
        }
        else
        {
            Diagnostics.push_back("OverlayPack: " + (PackError.empty() ? std::string("size mismatch") : PackError));
        }
    }
    bHasOverlayDataPack = Ini.HasSection("OverlayDataPack");
    if (bHasOverlayDataPack)
    {
        std::string PackError;
        std::vector<std::uint8_t> Raw;
        if (RA2Pack::DecodeSection(Ini, "OverlayDataPack", EPackCodec::Lcw, Raw, &PackError) &&
            Raw.size() == FRA2OverlayLayer::KCellCount)
        {
            Overlay.Data = std::move(Raw);
            Overlay.bHasData = true;
        }
        else
        {
            Diagnostics.push_back("OverlayDataPack: " + (PackError.empty() ? std::string("size mismatch") : PackError));
        }
    }

    // [PreviewPack] is the map preview PCX, Format80 encoded.
    if (Ini.HasSection("PreviewPack"))
    {
        std::string PackError;
        std::vector<std::uint8_t> Raw;
        if (RA2Pack::DecodeSection(Ini, "PreviewPack", EPackCodec::Auto, Raw, &PackError))
        {
            PreviewPack = std::move(Raw);
            bHasPreviewPack = true;
        }
        else
        {
            Diagnostics.push_back("PreviewPack: " + PackError);
        }
    }

    bParsed = true;
    if (OutError != nullptr)
    {
        OutError->clear();
    }
    return true;
}

inline bool FRA2MapData::LoadFromVfs(Maho::IVirtualFileSystem& Vfs, std::string_view VirtualPath,
    FRA2MapData& Out, std::string* OutError)
{
    std::vector<std::byte> Bytes;
    if (!Vfs.ReadFile(VirtualPath, Bytes))
    {
        Out.Clear();
        if (OutError != nullptr)
        {
            *OutError = "Failed to read map: " + std::string(VirtualPath);
        }
        return false;
    }
    return Out.Parse(std::string_view(reinterpret_cast<const char*>(Bytes.data()), Bytes.size()), OutError);
}

} // namespace ClassicRTS::RA2::Data
