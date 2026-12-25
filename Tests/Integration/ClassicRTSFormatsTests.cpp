// Copyright (c) 2026 Maho Engine contributors.
#include <EntryPoint.h>
#include <Runtime/EngineBase.h>

#include <RA2Data/RA2MapParser.h>
#include <RA2Data/RA2CsfParser.h>
#include <RA2Assets/RA2AudioDecoder.h>
#include <RA2Assets/RA2FontDecoder.h>
#include <RA2Assets/RA2PaletteDecoder.h>
#include <RA2Assets/RA2PcxDecoder.h>
#include <RA2Assets/RA2ShpDecoder.h>
#include <RA2Assets/RA2TmpDecoder.h>
#include <RA2Assets/RA2VxlDecoder.h>

#include <array>
#include <cstdio>
#include <string>

namespace
{
using namespace ClassicRTS::RA2::Data;
using namespace ClassicRTS::RA2::Assets;

bool CheckMapRecords()
{
    FRA2MapData Map;
    if (!Map.Parse("[Map]\nSize=0,0,73,51\n[Units]\n0=Owner,Type,170,11,12,64,Order\n")
        || Map.Units.size() != 1 || !Map.Structures.empty() || !Map.Infantry.empty() || !Map.Aircraft.empty())
        return false;
    const auto& Record = Map.Units.front();
    if (Record.Owner != "Owner" || Record.Type != "Type" || Record.X != 11 || Record.Y != 12
        || Record.Health != 170 || Record.Facing != 64 || Record.Mission != "Order")
        return false;

    // A second map must not inherit objects or turn start coordinates into units.
    if (!Map.Parse("[Map]\nSize=0,0,27,32\n[Header]\nWaypoint1=1,2\n[Waypoints]\n5=21004\n")
        || !Map.bHasSize || Map.Size.Width != 27 || Map.Size.Height != 32 || Map.bHasLocalSize
        || !Map.Ini.HasKey("Header", "Waypoint1") || Map.Waypoints.size() != 1
        || Map.Waypoints[0].Number != 5 || Map.Waypoints[0].X != 4 || Map.Waypoints[0].Y != 21
        || !Map.Structures.empty() || !Map.Units.empty() || !Map.Infantry.empty() || !Map.Aircraft.empty()
        || !Map.Houses.empty() || !Map.IsoTerrain.Tiles.empty() || Map.AI.Count() != 0)
        return false;

    std::string Error;
    return !Map.Parse("[Units]\n0=Owner,Type,170,11,12\n", &Error) && !Error.empty()
        && !Map.bParsed && Map.Units.empty() && Map.Waypoints.empty()
        && !Map.Parse("[Map]\nSize=0,0,0,20\n") && !Map.Parse("");
}

bool CheckIniFields()
{
    const FRA2IniDocument::FLayer Layers[] = {
        {"first", "[Example]\nKey=source\nText=literal[Other]\n123-suffix\n"},
        {"second", "[example]\nKEY=override\n"}
    };
    FRA2IniDocument Ini;
    return FRA2IniDocument::ParseLayers(Layers, Ini) && Ini.SectionCount() == 1
        && Ini.GetString("Example", "Key") == "override"
        && Ini.GetString("Example", "Text") == "literal[Other]"
        && !Ini.HasKey("Example", "123") && !Ini.HasKey("Example", "Absent");
}

bool CheckDecoders()
{
    std::array<std::uint8_t, 768> Bytes{};
    Bytes[16 * 3] = 63;
    FPalette256 Palette;
    if (TryDecodePalette(Bytes.data(), Bytes.size() - 1, Palette)
        || !TryDecodePalette(Bytes.data(), Bytes.size(), Palette)
        || Palette[16] != FRgb8{255, 0, 0} || Palette[17] != FRgb8{})
        return false;

    FRA2CsfDocument Strings;
    FShpFile Shp;
    FTmpFile Tmp;
    FPcxImage Pcx;
    FVxlModel Vxl;
    FHvaClip Hva;
    FVplTable Vpl;
    FPcm16Clip Audio;
    FRA2FontFile Font;
    return !Strings.Parse("") && !TryDecodeShp({}, Shp) && !TryDecodeTmp({}, Tmp)
        && !TryDecodePcx({}, Pcx) && !TryDecodeVxl({}, Vxl) && !TryDecodeHva({}, Hva)
        && !TryDecodeVpl({}, Vpl) && !TryDecodeWav({}, Audio) && !TryDecodeAud({}, Audio)
        && !TryDecodeFont({}, Font);
}

class FClassicRTSFormatsTests final : public Maho::FEngineBase
{
    int OnRun() override
    {
        if (!CheckMapRecords()) { std::fputs("Unexpected map records\n", stderr); return 1; }
        if (!CheckIniFields()) { std::fputs("Unexpected INI fields\n", stderr); return 2; }
        if (!CheckDecoders()) { std::fputs("Unexpected decoder results\n", stderr); return 3; }
        return 0;
    }
};
} // namespace

MAHO_IMPLEMENT_ENGINE(FClassicRTSFormatsTests)
