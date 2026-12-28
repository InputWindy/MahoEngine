// Adapted from Maho2 GPUDrivenStreamingBatch (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
#pragma once

#include <Core/Module/ServiceRegistry.h>
#include <GPUDriven/VirtualGeometry.h>
#include <Runtime/Async/TaskHandle.h>
#include <VFS/IVFS.h>

namespace Maho { class FTaskSystem; }

namespace Maho::GPUDriven
{
// Byte range of a v3 NanoMesh payload inside a host-selected VFS file.
// The source must stay immutable during streaming. Reopen after reimport.
// Repeated sections using the same range share metadata and decoded pages.
struct FVirtualFile
{
    std::uint32_t Candidate = 0;
    std::string Path;
    std::uint64_t Offset = 0, Bytes = 0;
    float NormalizedError = 0.001f;
    bool OneSided = false;
    // Optional immutable streams indexed in *decoded* global vertex order.
    // One dense range. No overlap with NMC3 UV1, Color or Custom0.
    std::shared_ptr<const FVertexChannelStore> ExtraChannels{};
};

struct FVirtualStreamBudget
{
    // Root pages are pinned, independent of the optional resident page limit.
    // MaxReadBytes applies to each batch, including the initial metadata/roots.
    std::uint32_t ResidentPages = 256, InstallPages = 32;
    std::uint64_t MaxReadBytes = 64ull << 20;
    // Per-publication core geometry pool capacity, including free windows.
    // Count 16 bytes per vertex plus this file's real channel stride,
    // and 4 per index, excluding the shared decode table, directories,
    // headers and optional 16-byte tangent stream.
    // Roots stay pinned when over budget. Does not count the base scene,
    // metadata, staging, duplicate flight slots or other cuts.
    std::uint64_t GeometryBytes = 64ull << 20;
};

struct FVirtualStreamStats
{
    std::uint64_t ReadBytes = 0;
    std::uint64_t PinnedBytes = 0, GeometryBytes = 0; // includes pinned bytes
    std::uint32_t Reads = 0, Installs = 0, Uninstalls = 0, ResidentPages = 0;
    // Page payloads only. GeometryBytes, ConvertedBytes and PoolBytes use
    // the same core layout as the budget. ConvertedBytes counts newly
    // encoded pages. PoolBytes includes free windows, excluding the base.
    std::uint64_t ConvertedBytes = 0, PoolBytes = 0;
    std::uint32_t RelocatedPages = 0;
};

enum class EVirtualStreamStatus : std::uint8_t { Idle, Pending, Published, Failed, Cancelled };

// Host-owned, serial driver calls only. Submit after Tasks.Advance and before
// graph shutdown. Each batch owns a fresh VFS lease, immutable inputs and a
// private staging set. The task never accesses this object or calls the host.
// Poll never waits. A cancelled, stale or failed batch preserves the old cut.
// A published Scene carries batches and candidates. Its geometry vectors are
// empty. The paired Packet owns the immutable base geometry and page windows.
// Supply both via FView::Scene and FView::VirtualGeometry. Draw offsets refer
// to this combined pool and cannot be used to index the scene's CPU arrays.
// The owning TaskSystem must retire its work before releasing module code.
// Driver allocation/submission exceptions may propagate. Worker failures are
// reported by Poll. Use unique increasing revisions, including after reopen.
class FVirtualStreaming final
{
public:
    FVirtualStreaming();
    ~FVirtualStreaming();
    FVirtualStreaming(const FVirtualStreaming&) = delete;
    FVirtualStreaming& operator=(const FVirtualStreaming&) = delete;

    [[nodiscard]] FTaskHandle Open(FTaskSystem& Tasks, TServiceLease<IVirtualFileSystem> Files,
        std::shared_ptr<const FScene> Source, std::span<const FVirtualFile> Sections,
        std::uint64_t Revision, FVirtualStreamBudget Budget = {});
    [[nodiscard]] FTaskHandle Update(FTaskSystem& Tasks, TServiceLease<IVirtualFileSystem> Files,
        std::span<const std::uint32_t> CompletedFeedback, std::uint64_t Revision,
        FVirtualStreamBudget Budget = {});
    [[nodiscard]] EVirtualStreamStatus Poll(FVirtualGeometry& Result, FVirtualStreamStats& Stats,
                                             std::string& Error);
    void Cancel() noexcept;

private:
    struct FImpl;
    std::unique_ptr<FImpl> Impl;
};
} // namespace Maho::GPUDriven
