// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <Asset/IAsset.h>
#include <utility>

namespace Maho
{
// Shared storage for the default decoder and typed factories. A typed
// result may add immutable fields and account for them in its footprint.
/// @brief Built-in generic decoded asset storing the parsed header and all resident chunks.
class FResidentAsset : public IAssetObject
{
public:
    FResidentAsset(FAssetHeader InHeader, std::vector<FAssetChunkData>&& InChunks)
        : Header(std::move(InHeader))
        , Chunks(std::move(InChunks))
    {
        RecalculateFootprint();
    }

    [[nodiscard]] FAssetGuid GetGuid() const noexcept override { return Header.Guid; }
    [[nodiscard]] EAssetType GetAssetType() const noexcept override { return Header.AssetType; }
    [[nodiscard]] std::uint64_t    GetMemoryFootprintBytes() const noexcept override { return MemoryBytes; }
    [[nodiscard]] const FAssetHeader& GetHeader() const noexcept override { return Header; }

    [[nodiscard]] const FAssetChunkData* FindChunk(EAssetChunkKind Kind,
        std::uint16_t LevelIndex = 0) const noexcept override
    {
        for (const FAssetChunkData& C : Chunks)
        {
            if (C.Kind == Kind && C.LevelIndex == LevelIndex)
            {
                return &C;
            }
        }
        return nullptr;
    }

    [[nodiscard]] std::span<const FAssetChunkData> GetResidentChunks() const noexcept override
    {
        return Chunks;
    }

protected:
    void UpsertChunk(FAssetChunkData&& NewChunk)
    {
        for (FAssetChunkData& C : Chunks)
        {
            if (C.Kind == NewChunk.Kind && C.LevelIndex == NewChunk.LevelIndex)
            {
                C = std::move(NewChunk);
                RecalculateFootprint();
                return;
            }
        }
        Chunks.push_back(std::move(NewChunk));
        RecalculateFootprint();
    }

private:
    void RecalculateFootprint() noexcept
    {
        std::uint64_t Bytes = sizeof(FResidentAsset)
            + Header.VirtualPath.size() + Header.TypeTag.size()
            + Header.Dependencies.size() * sizeof(FAssetGuid)
            + Header.Chunks.size() * sizeof(FAssetChunkDesc);
        for (const FAssetChunkData& C : Chunks)
        {
            Bytes += sizeof(FAssetChunkData) + C.Bytes.size();
        }
        MemoryBytes = Bytes;
    }

    FAssetHeader                 Header;
    std::vector<FAssetChunkData> Chunks;
    std::uint64_t                      MemoryBytes = 0;
};
} // namespace Maho
