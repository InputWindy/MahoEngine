// Copyright (c) 2026 Maho Engine contributors.
/// @file
/// @brief Standalone CLI driver `MahoAssetCompiler` for single-pass offline DCC -> `.masset` / `.mpak`.
///
/// Usage:
///   MahoAssetCompiler --input <dir|file> --output <dir>
///                     [--target windows|linux|macos|android|ios|neutral]
///                     [--ddc <cache_dir>] [--pak <output.mpak>]
///                     [--virtual-root /Content] [--no-meta] [--no-compress]
#include "CompilerInternal.h"

#include <cstdio>
#include <filesystem>
#include <string>
#include <string_view>

namespace
{

void PrintUsage()
{
    std::fprintf(stderr,
        "Usage: MahoAssetCompiler --input <path> --output <dir> [options]\n"
        "  --target <windows|linux|macos|android|ios|neutral>  Target platform (default: windows)\n"
        "  --ddc <dir>                                         Two-level DDC cache directory\n"
        "  --pak <file.mpak>                                   Package this run's outputs into .mpak\n"
        "  --virtual-root </Content>                           Virtual root prefix (default: /Content)\n"
        "  --no-meta                                           Do not write sidecar .meta files\n"
        "  --no-compress                                       Store chunks uncompressed\n");
}

Maho::EAssetTargetPlatform ParsePlatform(std::string_view S) noexcept
{
    if (S == "windows" || S == "Windows") { return Maho::EAssetTargetPlatform::Windows; }
    if (S == "linux"   || S == "Linux")   { return Maho::EAssetTargetPlatform::Linux; }
    if (S == "macos"   || S == "MacOS")   { return Maho::EAssetTargetPlatform::MacOS; }
    if (S == "android" || S == "Android") { return Maho::EAssetTargetPlatform::Android; }
    if (S == "ios"     || S == "IOS")     { return Maho::EAssetTargetPlatform::IOS; }
    return Maho::EAssetTargetPlatform::Neutral;
}

} // namespace

int main(int Argc, char** Argv)
{
    std::filesystem::path InputPath;
    std::filesystem::path OutputRoot;
    std::filesystem::path PakPath;
    Maho::AssetCompiler::FCompileOptions Options{};

    for (int I = 1; I < Argc; ++I)
    {
        const std::string_view Arg = Argv[I];
        if (Arg == "--input" && I + 1 < Argc)        { InputPath = Argv[++I]; }
        else if (Arg == "--output" && I + 1 < Argc)  { OutputRoot = Argv[++I]; }
        else if (Arg == "--target" && I + 1 < Argc)  { Options.TargetPlatform = ParsePlatform(Argv[++I]); }
        else if (Arg == "--ddc" && I + 1 < Argc)     { Options.DdcDirectory = Argv[++I]; }
        else if (Arg == "--pak" && I + 1 < Argc)     { PakPath = Argv[++I]; }
        else if (Arg == "--virtual-root" && I + 1 < Argc) { Options.VirtualRoot = Argv[++I]; }
        else if (Arg == "--no-meta")                 { Options.bWriteSidecarMeta = false; }
        else if (Arg == "--no-compress")             { Options.bEnableCompression = false; }
        else if (Arg == "--help" || Arg == "-h")     { PrintUsage(); return 0; }
        else
        {
            std::fprintf(stderr, "Unknown argument: %.*s\n",
                static_cast<int>(Arg.size()), Arg.data());
            PrintUsage();
            return 2;
        }
    }

    if (InputPath.empty() || OutputRoot.empty())
    {
        PrintUsage();
        return 2;
    }

    std::error_code Ec;
    if (std::filesystem::is_regular_file(InputPath, Ec) && !Ec)
    {
        const auto Res = Maho::AssetCompiler::CompileSingleFile(
            InputPath, InputPath.parent_path(), OutputRoot, Options);
        if (!Res.bSucceeded)
        {
            std::fprintf(stderr, "[AssetCompiler] FAIL: %s\n", Res.Error.c_str());
            return 1;
        }
        std::printf("[AssetCompiler] OK: produced %zu asset(s)\n", Res.Outputs.size());
        if (!PakPath.empty())
        {
            std::string PakErr;
            if (!Maho::AssetCompiler::Detail::PackageOutputs(OutputRoot, Res.Outputs, PakPath, PakErr))
            {
                std::fprintf(stderr, "[AssetCompiler] PAK FAIL: %s\n", PakErr.c_str());
                return 1;
            }
        }
        return 0;
    }

    const auto Summary = Maho::AssetCompiler::CompileDirectory(InputPath, OutputRoot, Options, PakPath);
    for (const std::string& Err : Summary.Errors)
    {
        std::fprintf(stderr, "[AssetCompiler] ERROR: %s\n", Err.c_str());
    }
    std::printf("[AssetCompiler] Done: sources=%zu assets=%zu ddcA=%zu ddcB=%zu failures=%zu\n",
        Summary.SourceFilesProcessed, Summary.AssetsProduced,
        Summary.DdcStepAHits, Summary.DdcStepBHits, Summary.Failures);
    return Summary.bSucceeded ? 0 : 1;
}
