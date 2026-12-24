// Copyright (c) 2026 Maho Engine contributors.
/// @file
/// @brief Optional `Asset` <-> `WorldPartition` streaming integration header.
///        Coordinates cell-scoped `FAssetHandle` acquisition on `AssetIO` when a WorldPartition cell
///        loads and releases handles cleanly on cell unload (zero hard-coded ECS components).
#pragma once

#include <Asset/IAsset.h>
#include <WorldPartition/WorldPartitionTypes.h>
#include <WorldTypes/WorldTypes.h>

#include <cstddef>
#include <map>
#include <span>
#include <vector>

namespace Maho
{

/// @brief Coordinates cell-scoped asset streaming handles with `IAssetService`.
///        Acquires `FAssetHandle`s asynchronously on `AssetIO` when a cell materializes,
///        and releases all handles belonging to that cell upon unload so LRU eviction can reclaim memory.
class FCellAssetStreamer
{
public:
    FCellAssetStreamer() = default;
    ~FCellAssetStreamer() { Shutdown(); }

    FCellAssetStreamer(const FCellAssetStreamer&) = delete;
    FCellAssetStreamer& operator=(const FCellAssetStreamer&) = delete;

    void Initialize(const FServiceRegistry& InServices)
    {
        Services = &InServices;
    }

    /// @brief Queues async loads for all assets referenced by `CellKey` and tracks their handles.
    std::size_t AcquireCellAssets(const FCellKey& CellKey,
        std::span<const FAssetGuid> AssetGuids,
        const FAssetLoadOptions& Options = {})
    {
        if (Services == nullptr) { return 0; }
        auto AssetLease = Services->Acquire<IAssetService>();
        if (!AssetLease) { return 0; }

        auto& Handles = CellHandles[CellKey];
        std::size_t Requested = 0;
        for (const FAssetGuid& Guid : AssetGuids)
        {
            if (!Guid.IsValid()) { continue; }
            const FAssetHandle H = AssetLease->LoadAsync(Guid, Options, {});
            if (H.IsValid())
            {
                Handles.push_back(H);
                ++Requested;
            }
        }
        return Requested;
    }

    /// @brief Returns true when every tracked asset handle for `CellKey` has reached `Ready`.
    [[nodiscard]] bool AreCellAssetsReady(const FCellKey& CellKey) const
    {
        if (Services == nullptr) { return true; }
        const auto It = CellHandles.find(CellKey);
        if (It == CellHandles.end()) { return true; }
        auto AssetLease = Services->Acquire<IAssetService>();
        if (!AssetLease) { return false; }

        for (const FAssetHandle H : It->second)
        {
            if (AssetLease->GetLoadState(H) != EAssetLoadState::Ready)
            {
                return false;
            }
        }
        return true;
    }

    /// @brief Releases all asset handles owned by `CellKey`.
    void ReleaseCellAssets(const FCellKey& CellKey)
    {
        const auto It = CellHandles.find(CellKey);
        if (It == CellHandles.end()) { return; }
        if (Services != nullptr)
        {
            if (auto AssetLease = Services->Acquire<IAssetService>())
            {
                for (const FAssetHandle H : It->second)
                {
                    (void)AssetLease->Release(H);
                }
            }
        }
        CellHandles.erase(It);
    }

    void Shutdown() noexcept
    {
        try
        {
            if (Services != nullptr)
            {
                if (auto AssetLease = Services->Acquire<IAssetService>())
                {
                    for (auto& [Key, Handles] : CellHandles)
                    {
                        for (const FAssetHandle H : Handles)
                        {
                            (void)AssetLease->Release(H);
                        }
                    }
                }
            }
            CellHandles.clear();
        }
        catch (...) {}
        Services = nullptr;
    }

    [[nodiscard]] std::size_t GetTrackedCellCount() const noexcept { return CellHandles.size(); }

private:
    const FServiceRegistry*                   Services = nullptr;
    std::map<FCellKey, std::vector<FAssetHandle>> CellHandles;
};

} // namespace Maho
