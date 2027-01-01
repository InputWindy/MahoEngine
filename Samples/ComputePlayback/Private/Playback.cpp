// Copyright (c) 2026 Maho Engine contributors.
#include <ComputeAsset/Snapshot.h>
#include <ComputeCPU/Batch.h>
#include <ComputeField/HeightBinding.h>
#include <EntryPoint.h>
#include <Runtime/EngineBase.h>
#include <VFS/IVFS.h>
#include <algorithm>
#include <charconv>
#include <cstdio>
#include <filesystem>
#include <string_view>

namespace
{
using namespace Maho;
using namespace Maho::ComputeField;

template<class T>
bool Number(std::string_view Text, T& Value, int Base = 10)
{
    auto End = Text.data()+Text.size();
    auto R = std::from_chars(Text.data(), End, Value, Base);
    return R.ec == std::errc{} && R.ptr == End;
}

struct FRange { float Low, High; };

// This target can be built with the whole offline compiler disabled.
class FPlayback final : public FEngineBase
{
    std::filesystem::path Path;
    FHeightKey Expected;
    bool OnParseCommandLine(int Count, const char* const* Args) override
    {
        if (Count != 6 || !Number(Args[2], Expected.Width) || !Number(Args[3], Expected.Height)
            || !Number(Args[4], Expected.Step) || !Number(Args[5], Expected.Digest, 16))
        {
            std::fprintf(stderr, "Usage: MahoComputePlayback <file.masset> <width> <height> <step> <digest-hex>\n");
            return false;
        }
        const std::string_view Text(Args[1]);
        Path = std::filesystem::absolute(std::u8string(Text.begin(), Text.end()));
        return Path.extension() == ".masset" && Expected.Digest;
    }

    int OnRun() override
    {
        auto Files = GetVFS();
        if (!Files) return 1;
        const auto Parent = Path.parent_path().u8string();
        auto Mount = Files->MountPhysical("/Content", std::string(Parent.begin(),Parent.end()), 10, true);
        if (!Mount.IsValid()) return 1;
        const auto File = Path.filename().u8string();
        const auto Virtual = "/Content/" + std::string(File.begin(), File.end());
        const auto Guid = FAssetGuid::FromPath(Virtual);
        const ComputeAsset::FDemand Wanted{Guid, Expected.Digest, {Expected.Step, 0}};
        ComputeAsset::TSnapshot<FHeight> Source;
        const auto Ticket = Source.Begin(Wanted, [Guid, Key = Expected](const IAssetObject& Object)
            -> Compute::TSample<FHeight>
        {
            FSnapshot Height;
            if (!Decode(Object, Guid, Key, EDemand::Sample, Height)) return {};
            return {Height, Height->Key.Digest, Height->Key.Step};
        }, Virtual);
        const auto Status = Source.PumpUntil(Ticket, std::chrono::seconds(8));
        if (!Files->Unmount(Mount) || Status != ComputeAsset::EStatus::Published)
        {
            std::fprintf(stderr,"Height snapshot unavailable or version mismatch\n");
            return 1;
        }
        Compute::FGraph Graph;
        const auto Input = Graph.Input<FHeight>("Height");
        const auto Output = Graph.Map("VerticalExtent", [](const FHeight& H)
        {
            auto Bounds = std::minmax_element(H.Samples.begin(),H.Samples.end());
            return FRange{*Bounds.first,*Bounds.second};
        },Input);
        std::string Error;
        if (!Graph.Compile(Error)) return 1;
        Compute::FInstance World;
        const auto Binding = HeightBinding(Source.Find(Wanted).Value);
        TaskSystem().Advance(1);
        for (int I=0; I<2; ++I)
        {
            Compute::FRun Run(Graph,World);
            if (!Run.BindSample(Input, Binding, Wanted.Time)
                || !Run.Request({Output,0,Wanted.Time}) || !Compute::ScheduleCPU(Run,TaskSystem())
                || Run.ActualStep(Output)!=Expected.Step || !Run.Commit()) return 1;
            auto Range = Run.Get<FRange>(Output);
            if (!Range || Run.Stats().Executed != std::size_t(1-I)) return 1;
            std::printf("step=%u cells=%zu min=%.8g max=%.8g executed=%zu reused=%zu\n", Expected.Step,
                Source.Find(Wanted).Value->Samples.size(), Range->Low, Range->High, Run.Stats().Executed, Run.Stats().Reused);
        }
        return 0;
    }
};
}
MAHO_IMPLEMENT_ENGINE(FPlayback)
