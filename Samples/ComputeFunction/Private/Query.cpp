// Copyright (c) 2026 Maho Engine contributors.
#include "Arguments.h"
#include <ComputeAsset/Snapshot.h>
#include <EntryPoint.h>
#include <Runtime/EngineBase.h>
#include <VFS/IVFS.h>
#include <bit>
#include <cstdio>

namespace
{
using namespace Maho;
using namespace Maho::Charge;

FCheckpoint Load(const std::filesystem::path& File, const FKey& Key)
{
    auto Files = GetVFS();
    if (!Files) return {};
    const auto Parent = File.parent_path().u8string();
    const auto Mount = Files->MountPhysical("/Content", std::string(Parent.begin(), Parent.end()), 10, true);
    if (!Mount.IsValid()) return {};
    const auto Name = File.filename().u8string();
    const auto Virtual = "/Content/" + std::string(Name.begin(), Name.end());
    const auto Guid = FAssetGuid::FromPath(Virtual);
    ComputeAsset::TSnapshot<FState> Source;
    const ComputeAsset::FDemand Wanted{Guid, Key.Version(), {Key.Recipe.Step, 0}};
    const auto Ticket = Source.Begin(Wanted, [Guid, Key](const IAssetObject& Object)
        { return Key.Decode(Object, Guid); }, Virtual);
    const auto Status = Source.PumpUntil(Ticket, std::chrono::seconds(5));
    if (!Files->Unmount(Mount) || Status != ComputeAsset::EStatus::Published) return {};
    return Source.Find(Wanted);
}

void Print(const FCheckpoint& Checkpoint)
{
    std::printf("step=%llu cells=", static_cast<unsigned long long>(Checkpoint.Step));
    for (const auto& Cell : *Checkpoint.Value)
        std::printf("%08x", std::bit_cast<std::uint32_t>(Cell.Data[0]));
    std::printf("\n");
}

class FQuery final : public FEngineBase
{
    FRecipe Input;
    std::filesystem::path File;
    std::vector<std::int32_t> Future;

    bool OnParseCommandLine(int Count, const char* const* Args) override
    {
        if (Count < 6 || !ParseRecipe(Args, Input))
        {
            std::fprintf(stderr, "Usage: ComputeFunctionQuery <file.masset|live> <first> <count> <step> <feed> [next feed ...]\n");
            return false;
        }
        if (std::string_view(Args[1]) != "live") File = Path(Args[1]);
        for (int I = 6; I < Count; ++I)
        {
            std::int32_t Value{};
            if (!Parse(Args[I], Value) || Value < -256 || Value > 256) return false;
            Future.push_back(Value);
        }
        return true;
    }

    int OnRun() override
    {
        FModel Model;
        auto State = File.empty() ? Model.Replay(Input) : Load(File, {Input, Model.Revision});
        if (!State.Value)
        {
            std::fprintf(stderr, "Missing or incompatible charge checkpoint\n");
            return 1;
        }
        Print(State);
        if (!Future.empty())
        {
            if (!Model.Advance(State, Future)) return 1;
            Print(State);
        }
        return 0;
    }
};
}
MAHO_IMPLEMENT_ENGINE(FQuery)
