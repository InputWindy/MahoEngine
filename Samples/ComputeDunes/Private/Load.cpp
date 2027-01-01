// Copyright (c) 2026 Maho Engine contributors.
#include <ComputeDunes/Load.h>
#include "Initial.h"
#include <ComputeAsset/Snapshot.h>
#include <VFS/IVFS.h>

#include <chrono>
#include <string>
#include <system_error>

namespace Maho::ComputeDunes
{
Compute::TSample<FField> LoadInitial(const std::filesystem::path& Path, FRecipe Recipe)
{
    std::error_code Error;
    if (!Valid(Recipe) || Path.filename() != "Dunes.masset" || !std::filesystem::is_regular_file(Path, Error))
        return {};
    const auto Resolved = std::filesystem::absolute(Path, Error);
    if (Error) return {};
    auto Files = GetVFS();
    if (!Files) return {};
    const auto Directory = Resolved.parent_path().u8string();
    const auto Mount = Files->MountPhysical("/Content", std::string(Directory.begin(), Directory.end()), 10, true);
    if (!Mount.IsValid()) return {};

    constexpr std::string_view Virtual = "/Content/Dunes.masset";
    const auto Guid = FAssetGuid::FromPath(Virtual);
    const ComputeAsset::FDemand Wanted{Guid, Identify(Recipe), {0, 0}};
    ComputeAsset::TSnapshot<FField> Source;
    const auto Ticket = Source.Begin(Wanted, [Guid, Recipe](const IAssetObject& Object)
    {
        return Decode(Recipe, Guid, Object);
    }, Virtual);
    const auto Status = Source.PumpUntil(Ticket, std::chrono::seconds(8));
    if (!Files->Unmount(Mount) || Status != ComputeAsset::EStatus::Published) return {};
    return Source.Find(Wanted);
}
}
