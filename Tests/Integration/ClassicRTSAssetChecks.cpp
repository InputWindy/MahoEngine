// Copyright (c) 2026 Maho Engine contributors.
/// @file
/// @brief Standalone runtime smoke test for the pure C++20 RA2 decoders.
/// Takes the local extracted_mix directory as an explicit test input.
#include <EntryPoint.h>
#include <Runtime/EngineBase.h>

#include "RA2Assets/RA2AssetTypes.h"
#include "RA2Assets/RA2AudioDecoder.h"
#include "RA2Assets/RA2FontDecoder.h"
#include "RA2Assets/RA2PaletteDecoder.h"
#include "RA2Assets/RA2PcxDecoder.h"
#include "RA2Assets/RA2ShpDecoder.h"
#include "RA2Assets/RA2TmpDecoder.h"
#include "RA2Assets/RA2VxlDecoder.h"

#include <stdexcept>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <string_view>
#include <vector>

using namespace ClassicRTS::RA2::Assets;

namespace
{
struct FSweepStats
{
    int Files = 0;
    int Ok = 0;
    int Failed = 0;
    std::vector<std::string> FirstFailures;
};

void SweepReport(const char* Label, const FSweepStats& Stats)
{
    std::cout << "sweep " << Label << ": files=" << Stats.Files << " ok=" << Stats.Ok
              << " failed=" << Stats.Failed << '\n';
    for (const std::string& Failure : Stats.FirstFailures)
    {
        std::cout << "      fail: " << Failure << '\n';
    }
}

std::string LowerExtension(const std::filesystem::path& Path)
{
    std::string Ext = Path.extension().string();
    for (char& Character : Ext)
    {
        if (Character >= 'A' && Character <= 'Z')
        {
            Character = static_cast<char>(Character - 'A' + 'a');
        }
    }
    return Ext;
}

/// @brief Decodes every supported asset in the tree and counts failures.
void SweepAll(const std::filesystem::path& Root)
{
    FSweepStats ShpStats;
    FSweepStats TerrainStats;
    FSweepStats PcxStats;
    FSweepStats VxlStats;
    FSweepStats HvaStats;
    FSweepStats AudStats;
    FSweepStats WavStats;
    FSweepStats VplStats;
    FSweepStats FontStats;
    for (const auto& Entry : std::filesystem::recursive_directory_iterator(Root))
    {
        if (!Entry.is_regular_file())
        {
            continue;
        }
        const std::string Ext = LowerExtension(Entry.path());
        const bool bShp = Ext == ".shp";
        const bool bTerrain = Ext == ".tem" || Ext == ".sno" || Ext == ".urb";
        const bool bPcx = Ext == ".pcx";
        const bool bVxl = Ext == ".vxl";
        const bool bHva = Ext == ".hva";
        const bool bAud = Ext == ".aud";
        const bool bWav = Ext == ".wav";
        const bool bVpl = Ext == ".vpl";
        const bool bFont = Ext == ".fnt";
        if (!(bShp || bTerrain || bPcx || bVxl || bHva || bAud || bWav || bVpl || bFont))
        {
            continue;
        }
        std::ifstream Stream(Entry.path(), std::ios::binary);
        if (!Stream)
        {
            continue;
        }
        Stream.seekg(0, std::ios::end);
        const std::streamoff FileSize = Stream.tellg();
        Stream.seekg(0, std::ios::beg);
        std::vector<std::uint8_t> Bytes(static_cast<std::size_t>(FileSize));
        Stream.read(reinterpret_cast<char*>(Bytes.data()), FileSize);
        if (!Stream && Stream.gcount() != FileSize)
        {
            continue;
        }

        auto Record = [&Entry](FSweepStats& Stats, bool bOk)
        {
            ++Stats.Files;
            if (bOk)
            {
                ++Stats.Ok;
            }
            else
            {
                ++Stats.Failed;
                if (Stats.FirstFailures.size() < 8u)
                {
                    Stats.FirstFailures.push_back(Entry.path().string());
                }
            }
        };

        if (bShp)
        {
            FShpFile File;
            Record(ShpStats, TryDecodeShp(Bytes, File));
        }
        else if (bTerrain)
        {
            const ERA2TerrainAssetKind Kind = ClassifyTerrainAsset(Bytes);
            if (Kind == ERA2TerrainAssetKind::Tmp)
            {
                FTmpFile File;
                Record(TerrainStats, TryDecodeTmp(Bytes, File));
            }
            else if (Kind == ERA2TerrainAssetKind::Shp)
            {
                FShpFile File;
                Record(TerrainStats, TryDecodeShp(Bytes, File));
            }
            else
            {
                Record(TerrainStats, false);
            }
        }
        else if (bPcx)
        {
            FPcxImage Image;
            Record(PcxStats, TryDecodePcx(Bytes, Image));
        }
        else if (bVxl)
        {
            FVxlModel Model;
            Record(VxlStats, TryDecodeVxl(Bytes, Model));
        }
        else if (bHva)
        {
            FHvaClip Clip;
            Record(HvaStats, TryDecodeHva(Bytes, Clip));
        }
        else if (bAud)
        {
            FPcm16Clip Clip;
            Record(AudStats, TryDecodeAud(Bytes, Clip));
        }
        else if (bWav)
        {
            FPcm16Clip Clip;
            Record(WavStats, TryDecodeWav(Bytes, Clip));
        }
        else if (bVpl)
        {
            FVplTable Table;
            Record(VplStats, TryDecodeVpl(Bytes, Table));
        }
        else if (bFont)
        {
            FRA2FontFile Font;
            Record(FontStats, TryDecodeFont(Bytes, Font));
        }
    }

    SweepReport("shp", ShpStats);
    SweepReport("terrain(.tem/.sno/.urb)", TerrainStats);
    SweepReport("pcx", PcxStats);
    SweepReport("vxl", VxlStats);
    SweepReport("hva", HvaStats);
    SweepReport("aud", AudStats);
    SweepReport("wav (16 Theme placeholders expected to fail)", WavStats);
    SweepReport("vpl", VplStats);
    SweepReport("fnt", FontStats);
}

class FAssetChecks final : public Maho::FEngineBase
{
    std::filesystem::path Root;
    bool Sweep = false;
    int Failures = 0;
    int Checks = 0;

    bool OnParseCommandLine(int Argc, const char* const* Argv) override
    {
        if (Argc < 2 || Argc > 3 || (Argc == 3 && std::string_view(Argv[2]) != "--sweep"))
        {
            std::cerr << "Usage: MahoClassicRTSAssetChecks <extracted_mix_dir> [--sweep]\n";
            return false;
        }
        Root = Argv[1];
        Sweep = Argc == 3;
        return true;
    }

    void Check(bool Condition, const std::string& Label)
    {
        ++Checks;
        if (!Condition)
        {
            // Do not index into a fixture after a failed decode or size assertion.
            throw std::runtime_error(Label);
        }
        std::cout << "ok  : " << Label << '\n';
    }

    bool Load(const char* Relative, std::vector<std::uint8_t>& Out);
    void CheckFixtures();

    int OnRun() override
    {
        try
        {
            if (!std::filesystem::is_directory(Root))
            {
                std::cerr << "Missing fixture directory: " << Root << '\n';
                return 2;
            }
            CheckFixtures();
            if (Sweep) { SweepAll(Root); }
        }
        catch (const std::exception& Error)
        {
            ++Failures;
            std::cerr << "FAIL: " << Error.what() << '\n';
        }
        std::cout << "checks=" << Checks << " failures=" << Failures << '\n';
        return (Checks > 0 && Failures == 0) ? 0 : 1;
    }
};

bool FAssetChecks::Load(const char* Relative, std::vector<std::uint8_t>& Out)
{
    const std::filesystem::path File = Root / std::filesystem::path(Relative);
    std::ifstream Stream(File, std::ios::binary);
    if (!Stream)
    {
        std::cout << "missing: " << File.string() << '\n';
        ++Failures;
        return false;
    }
    Stream.seekg(0, std::ios::end);
    const std::streamoff Size = Stream.tellg();
    if (Size <= 0)
    {
        ++Failures;
        return false;
    }
    Stream.seekg(0, std::ios::beg);
    Out.resize(static_cast<std::size_t>(Size));
    Stream.read(reinterpret_cast<char*>(Out.data()), Size);
    if (Stream.gcount() != Size)
    {
        ++Failures;
        return false;
    }
    return true;
}

void FAssetChecks::CheckFixtures()
{
    // ── Palette ───────────────────────────────────────────────────────────────────────────────
    std::vector<std::uint8_t> Bytes;
    if (Load("ra2/cache/unittem.pal", Bytes))
    {
        FPalette256 Palette;
        Check(TryDecodePalette(Bytes.data(), Bytes.size(), Palette), "palette decode");
        Check(Palette[0] == FRgb8{ 0, 0, 255 }, "unittem index 0 expands to (0,0,255)");
        Check(Palette[16] == FRgb8{ 255, 0, 0 }, "unittem index 16 (6-bit 63) expands to (255,0,0)");
        Check(Palette[31] == FRgb8{ 32, 0, 0 }, "unittem index 31 (6-bit 8) expands to (32,0,0)");
    }

    // ── SHP ───────────────────────────────────────────────────────────────────────────────────
    if (Load("ra2/conquer/mouse.shp", Bytes))
    {
        FShpFile File;
        std::string Error;
        Check(TryDecodeShp(Bytes, File, &Error), "mouse.shp decode: " + Error);
        Check(File.Width == 55 && File.Height == 43, "mouse.shp canvas 55x43");
        Check(File.FrameCount == 450 && File.Frames.size() == 450, "mouse.shp 450 frames");
        Check(File.Frames[0].Header.Compression == 1u, "mouse.shp frame 0 compression 1");
        Check(File.Frames[0].Header.X == 0 && File.Frames[0].Header.Y == 0, "mouse.shp frame 0 anchor (0,0)");
        Check(File.Frames[0].HasPixels(), "mouse.shp frame 0 indexed pixels");
    }
    if (Load("ra2/local/acmtbg.shp", Bytes))
    {
        FShpFile File;
        Check(TryDecodeShp(Bytes, File), "acmtbg.shp decode");
        Check(File.Width == 162 && File.Height == 566 && File.FrameCount == 10, "acmtbg.shp 162x566 x10");
        Check(File.Frames[0].Header.Compression == 0u, "acmtbg.shp raw opaque frames");
        Check(File.Frames[0].HasPixels(), "acmtbg.shp frame 0 indexed pixels");
    }
    if (Load("Ecache01/flameall.shp", Bytes))
    {
        FShpFile File;
        Check(TryDecodeShp(Bytes, File), "flameall.shp decode (RLE-Zero)");
        Check(File.Frames.size() > 17, "flameall.shp frame count");
        Check(File.Frames[17].Header.Compression == 3u, "flameall.shp frame 17 compression 3");
        Check(File.Frames[17].HasPixels(), "flameall.shp frame 17 indexed pixels");
    }
    if (Load("ra2/isosnow/cafncb.shp", Bytes))
    {
        FShpFile File;
        Check(TryDecodeShp(Bytes, File), "cafncb.shp decode");
        Check(!File.Frames.empty(), "cafncb.shp frames present");
        Check(File.Frames[0].Header.Width == 2 && File.Frames[0].Header.Height == 11, "cafncb.shp frame 0 is a 2x11 crop");
        Check(File.Frames[0].Header.Compression == 2u, "cafncb.shp frame 0 compressed literal");
    }

    // ── TMP ───────────────────────────────────────────────────────────────────────────────────
    FPalette256 TerrainPalette;
    if (Load("ra2/cache/isotem.pal", Bytes))
    {
        Check(TryDecodePalette(Bytes.data(), Bytes.size(), TerrainPalette), "terrain palette");
    }
    if (Load("ra2/isotemp/clear01.tem", Bytes))
    {
        FTmpFile File;
        Check(TryDecodeTmp(Bytes, File), "clear01.tem decode");
        Check(File.TileCountX == 1 && File.TileCountY == 1 && File.Cells.size() == 1, "clear01.tem 1x1");
        Check(File.Cells[0].BasePixels.size() == 900, "clear01.tem 900 base pixels");
        Check(File.Cells[0].Header.TerrainType == 13, "clear01.tem terrain type 13");
        Check(File.Cells[0].ZData.size() == 900, "clear01.tem Z map 900 bytes");
        const FRgbaImage Image = RenderTmpCell(File.Cells[0], TerrainPalette);
        Check(Image.IsValid() && Image.Width == 60 && Image.Height == 30 && Image.OffsetX == 0, "clear01.tem 60x30 image");
    }
    if (Load("ra2/isotemp/water01.tem", Bytes))
    {
        FTmpFile File;
        Check(TryDecodeTmp(Bytes, File), "water01.tem decode");
        Check(File.TileCountX == 2 && File.TileCountY == 2 && File.Cells.size() == 4, "water01.tem 2x2");
        Check(File.Cells[1].Header.X == 30 && File.Cells[1].Header.Y == 15, "water01.tem cell 1 at (30,15)");
        const FRgbaImage Set = RenderTmpTileSet(File, TerrainPalette);
        Check(Set.IsValid() && Set.Width == 120 && Set.Height == 60, "water01.tem tile-set image 120x60");
    }
    if (Load("ra2/isosnow/cliff01.sno", Bytes))
    {
        FTmpFile File;
        Check(TryDecodeTmp(Bytes, File), "cliff01.sno decode");
        bool bFoundExtra = false;
        for (const FTmpCell& Cell : File.Cells)
        {
            if (Cell.HasExtraPixels())
            {
                bFoundExtra = true;
                std::cout << "      extra cell: base " << Cell.Header.X << ',' << Cell.Header.Y
                          << " extra " << Cell.Header.ExtraWidth << 'x' << Cell.Header.ExtraHeight
                          << " at " << Cell.Header.ExtraX << ',' << Cell.Header.ExtraY
                          << " flags 0x" << std::hex << static_cast<int>(Cell.Header.Flags) << std::dec << '\n';
                FPalette256 SnowPalette;
                std::vector<std::uint8_t> SnowBytes;
                if (Load("ra2/cache/isosno.pal", SnowBytes))
                {
                    Check(TryDecodePalette(SnowBytes.data(), SnowBytes.size(), SnowPalette), "snow palette");
                    const FRgbaImage Image = RenderTmpCell(Cell, SnowPalette);
                    Check(Image.IsValid() && Image.Width >= 60 && Image.Height >= 30, "cliff01.sno extra cell renders");
                }
                break;
            }
        }
        Check(bFoundExtra, "cliff01.sno carries extra pixels");
    }

    // ── PCX ───────────────────────────────────────────────────────────────────────────────────
    if (Load("ra2/local/arbi.pcx", Bytes))
    {
        FPcxImage Image;
        Check(TryDecodePcx(Bytes, Image), "arbi.pcx decode");
        Check(Image.Width == 47 && Image.Height == 23, "arbi.pcx 47x23");
        Check(Image.bHasEmbeddedPalette, "arbi.pcx embedded palette");
        Check(PcxToRgba(Image).IsValid(), "arbi.pcx to RGBA");
    }
    if (Load("ra2/local/dbak6440.pcx", Bytes))
    {
        FPcxImage Image;
        Check(TryDecodePcx(Bytes, Image), "dbak6440.pcx decode");
        Check(Image.Width == 640 && Image.Height == 400, "dbak6440.pcx 640x400");
        Check(Image.BytesPerLine == 640, "dbak6440.pcx bytesPerLine 640");
        const FRgbaImage Rgba = PcxToRgba(Image);
        Check(Rgba.IsValid() && Rgba.Width == 640 && Rgba.Height == 400, "dbak6440.pcx RGBA");
    }
    if (Load("ra2/local/load400a.pcx", Bytes))
    {
        FPcxImage Image;
        Check(TryDecodePcx(Bytes, Image), "load400a.pcx decode (3-plane 24-bit)");
        Check(Image.Width == 640 && Image.Height == 400, "load400a.pcx 640x400");
        Check(Image.bIsDirectColor && Image.DirectRgb.size() == 640u * 400u * 3u, "load400a.pcx direct RGB");
        Check(PcxToRgba(Image).IsValid(), "load400a.pcx to RGBA");
    }

    // ── VXL / HVA / VPL ───────────────────────────────────────────────────────────────────────
    FVxlModel Tank;
    FHvaClip TankHva;
    if (Load("ra2/local/1tnk.vxl", Bytes))
    {
        Check(TryDecodeVxl(Bytes, Tank), "1tnk.vxl decode");
        Check(Tank.Limbs.size() == 1 && Tank.Limbs[0].Name == "B-BODY", "1tnk.vxl limb B-BODY");
        Check(Tank.Limbs[0].SizeX == 31 && Tank.Limbs[0].SizeY == 15 && Tank.Limbs[0].SizeZ == 11, "1tnk.vxl 31x15x11");
        Check(Tank.Limbs[0].NormalType == 2, "1tnk.vxl normal type 2");
        Check(!Tank.Limbs[0].Voxels.empty(), "1tnk.vxl has voxels");
        Check(Tank.Palette[0] == FRgb8{ 255, 0, 255 }, "1tnk.vxl palette entry 0");
        std::cout << "      1tnk voxels=" << Tank.Limbs[0].Voxels.size() << '\n';
    }
    if (Load("ra2/local/1tnk.hva", Bytes))
    {
        Check(TryDecodeHva(Bytes, TankHva), "1tnk.hva decode");
        Check(TankHva.FrameCount == 1 && TankHva.LimbNames.size() == 1, "1tnk.hva 1 frame 1 limb");
        std::array<float, 12> Matrix{};
        Check(TankHva.TryGetMatrix(0, "B-BODY", Matrix), "1tnk.hva limb lookup");
        Check(!TankHva.TryGetMatrix(TankHva.FrameCount, "B-BODY", Matrix), "no implicit animation loop");
    }
    FVxlModel Turret;
    if (Load("ra2/local/1tnktur.vxl", Bytes))
    {
        Check(TryDecodeVxl(Bytes, Turret), "1tnktur.vxl decode");
        Check(Turret.Limbs.size() == 1 && Turret.Limbs[0].Name == "TURRET BODY01", "1tnktur.vxl limb name");
    }
    if (Load("ra2/local/voxels.vpl", Bytes))
    {
        FVplTable Table;
        Check(TryDecodeVpl(Bytes, Table), "voxels.vpl decode");
        Check(Table.FirstRemap == 16 && Table.LastRemap == 31 && Table.SectionCount == 32, "voxels.vpl remap 16..31, 32 pages");
        Check(Table.Palette[16] == FRgb8{ 255, 0, 0 }, "voxels.vpl palette index 16");
        Check(Table.Sections[8][13] == 13, "voxels.vpl page 8 is identity for grey 87");
        Check(Table.Sections[8][0] == 205, "voxels.vpl index 0 maps to transparent magenta");
    }

    // ── Fonts ──────────────────────────────────────────────────────────────────────────────────
    if (Load("ra2/local/game.fnt", Bytes))
    {
        FRA2FontFile Font;
        std::string Error;
        Check(TryDecodeFont(Bytes, Font, &Error), "game.fnt decode: " + Error);
        Check(Font.Format == ERA2FontFormat::FonT && Font.Height == 16u, "game.fnt fonT height 16");
        Check(Font.GlyphDataOffset < Bytes.size(), "game.fnt glyph data offset in file");
    }
    if (Load("ra2/cache/6point.fnt", Bytes))
    {
        FRA2FontFile Font;
        std::string Error;
        Check(TryDecodeFont(Bytes, Font, &Error), "6point.fnt decode: " + Error);
        Check(Font.Format == ERA2FontFormat::LegacyPacked && Font.Height == 14u, "6point.fnt legacy height 14");
    }

    // ── Audio ─────────────────────────────────────────────────────────────────────────────────
    if (Load("language/audio/csof052.wav", Bytes))
    {
        FPcm16Clip Clip;
        std::string Error;
        Check(TryDecodeWav(Bytes, Clip, &Error), "csof052.wav decode: " + Error);
        Check(Clip.SampleRate == 22050 && Clip.Channels == 1, "csof052.wav 22050 Hz mono");
        Check(Clip.Samples.size() == 14238, "csof052.wav 14 IMA blocks -> 14238 samples");
    }
    if (Load("ra2/sidenc01/mouseon.aud", Bytes))
    {
        FPcm16Clip Clip;
        std::string Error;
        Check(TryDecodeAud(Bytes, Clip, &Error), "mouseon.aud decode: " + Error);
        Check(Clip.SampleRate == 22050 && Clip.Channels == 1, "mouseon.aud 22050 Hz mono");
        std::cout << "      mouseon.aud samples=" << Clip.Samples.size() << " error=[" << Error << "]\n";
        Check(Clip.Samples.size() == 17167, "mouseon.aud 17 chunks -> 17167 samples");
    }
    std::vector<std::uint8_t> IndexBytes;
    std::vector<std::uint8_t> BagBytes;
    if (Load("language/audio/audio.idx", IndexBytes) && Load("language/audio/audio.bag", BagBytes))
    {
        FRA2AudioBag Bag;
        std::string Error;
        Check(Bag.TryParse(IndexBytes, BagBytes, &Error), "audio.idx/audio.bag parse: " + Error);
        Check(Bag.GetEntryCount() == 1153, "audio.idx 1153 entries");
        Check(IndexBytes.size() == 12u + 36u * 1153u, "audio.idx 41520 bytes");
        const FRA2AudioBagEntry* Entry = Bag.Find("ichratta");
        Check(Entry != nullptr, "audio.bag has ichratta");
        if (Entry != nullptr)
        {
            Check(Entry->Flags == 12u && Entry->SampleRate == 22050u && Entry->BlockSize == 512u, "ichratta IMA 22050/512");
            std::cout << "      ichratta offset=" << Entry->Offset << " size=" << Entry->Size << '\n';
            FPcm16Clip Clip;
            const bool bDecoded = Bag.TryDecode("ichratta", Clip, &Error);
            std::cout << "      ichratta decoded=" << bDecoded << " samples=" << Clip.Samples.size()
                      << " error=[" << Error << "]\n";
            Check(bDecoded, "ichratta decode: " + Error);
            Check(Clip.Samples.size() == 141323, "ichratta 141323 samples");
        }
    }
}
} // namespace

MAHO_IMPLEMENT_ENGINE(FAssetChecks)
