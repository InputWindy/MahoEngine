// Copyright (c) 2026 Maho Engine contributors.
#include <EntryPoint.h>
#include <GraphicsValidation/SceneReplay.h>
#include <Runtime/EngineBase.h>

#include <charconv>
#include <cstdio>
#include <exception>
#include <string_view>

namespace
{
class FSceneReplayTests final : public Maho::FEngineBase
{
    Maho::GraphicsValidation::FOptions Options;

    bool OnParseCommandLine(int Count, const char* const* Args) override
    {
        for (int I=1; I<Count; ++I)
        {
            const std::string_view Flag = Args[I];
            if (Flag=="--require-timings") { Options.RequireTimings = true; continue; }
            if (Flag=="--defer-rejections") { Options.DeferRejections = true; continue; }
            if (Flag=="--capture-history") { Options.CaptureHistory = true; continue; }
            if (Flag=="--soft-sun") { Options.SoftSun = true; continue; }
            if (Flag=="--program-materials")
            {
                Options.ProgramMaterials = Options.LayeredMaterials = Options.IsleMaterials = true;
                continue;
            }
            if (Flag=="--layered-materials") { Options.LayeredMaterials = Options.IsleMaterials = true; continue; }
            if (Flag=="--isle-materials") { Options.IsleMaterials = true; continue; }
            if (Flag=="--animate-materials") { Options.AnimateMaterials = true; continue; }
            if (Flag=="--isle-sky") { Options.IsleSky = true; continue; }
            if (Flag=="--linear-casters") { Options.LinearCasters = true; continue; }
            if (Flag=="--temporal") { Options.Temporal = true; continue; }
            if (Flag=="--sorted-alpha") { Options.SortedAlpha = true; continue; }
            if (Flag=="--single-queue") { Options.SingleQueue = true; continue; }
            if (++I >= Count || !*Args[I]) return false;
            const std::string_view Value = Args[I];
            if (Flag == "--scene") Options.Scene = Value;
            else if (Flag == "--output") Options.Output = Value;
            else if (Flag == "--reference") Options.Reference = Value;
            else if (Flag == "--reference-linear") Options.LinearReference = Value;
            else
            {
                auto* Field = Flag == "--width" ? &Options.Width : Flag == "--height" ? &Options.Height
                    : Flag == "--frames" ? &Options.Frames : Flag == "--shadow-pool" ? &Options.ShadowPool
                    : Flag == "--shadow-page-target" ? &Options.ShadowPageTarget : nullptr;
                if (!Field) return false;
                const auto* End = Value.data()+Value.size();
                const auto R = std::from_chars(Value.data(), End, *Field);
                if (R.ec != std::errc{} || R.ptr != End) return false;
            }
        }
        return true;
    }

    int OnRun() override try
    {
        return Maho::GraphicsValidation::Replay(Options, WorkerPool(), TaskSystem()) ? 0 : 1;
    }
    catch (const std::filesystem::filesystem_error& E)
    {
        std::fprintf(stderr, "SceneReplay file operation failed (%d)\n", E.code().value());
        return 1;
    }
    catch (const std::exception& E)
    {
        std::fprintf(stderr, "SceneReplay failed %s\n", E.what());
        return 1;
    }
};
} // namespace

MAHO_IMPLEMENT_ENGINE(FSceneReplayTests)
