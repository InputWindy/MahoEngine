// Copyright (c) 2026 Maho Engine contributors.
/// @file
/// @brief Public interface contract for the `Asset` runtime streaming plugin (`IAssetService`).
///
/// Architectural Guarantees (R0-3 / R1-1 / R1-4 / R1-9 / R1-10):
///   - Dedicated engine-managed `FThreadedServer("AssetIO")` performs all VFS reads, checksum
///     validation, LZ4 chunk decompression, and off-thread decoding (`IAssetFactory::DecodeOnIOThread`).
///   - Completed loads are delivered to the caller/main thread via `TMailbox` and finalized
///     deterministically inside `PumpCompleted()` (where `IAssetFactory::FinalizeOnMainThread`
///     and user callbacks run).
///   - Supports both full-asset streaming (`LoadAsync` / `LoadSync`) and progressive chunk-level
///     streaming (`RequestChunkAsync` for texture mips, mesh LODs/meshlets, audio PCM pages).
///   - Build-time replaceable (`Maho::Asset` interface target; logical module `"Asset"`).
#pragma once

#include <Asset/AssetFormat.h>
#include <Asset/AssetTypes.h>
#include <Core/Module/ServiceRegistry.h>
#include <Runtime/Async/UniqueFunction.h>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace Maho
{

// ── Decoded Chunk & Resident Asset Object ────────────────────────────────────────────────────

struct FAssetChunkData
{
    EAssetChunkKind        Kind       = EAssetChunkKind::Metadata;
    std::uint16_t          LevelIndex = 0;
    std::vector<std::byte> Bytes;
};

/// @brief Base class for decoded runtime assets held inside `IAssetService`.
///        Built-in `FGenericAssetObject` stores parsed header + resident chunks so any consumer
///        can inspect cooked assets immediately, while renderer/audio/gameplay subsystems may
///        register typed `IAssetFactory` decoders that produce GPU/audio-ready subclasses.
class IAssetObject
{
public:
    virtual ~IAssetObject() = default;

    [[nodiscard]] virtual FAssetGuid    GetGuid() const noexcept = 0;
    [[nodiscard]] virtual EAssetType    GetAssetType() const noexcept = 0;
    [[nodiscard]] virtual std::uint64_t GetMemoryFootprintBytes() const noexcept = 0;
    [[nodiscard]] virtual const FAssetHeader& GetHeader() const noexcept = 0;

    /// @brief Returns a resident chunk by `(Kind, LevelIndex)`, or `nullptr` if not yet streamed in.
    [[nodiscard]] virtual const FAssetChunkData* FindChunk(EAssetChunkKind Kind,
        std::uint16_t LevelIndex = 0) const noexcept = 0;

    /// @brief Returns all currently resident chunks on this asset.
    [[nodiscard]] virtual std::span<const FAssetChunkData> GetResidentChunks() const noexcept = 0;
};

/// @brief Extension point for project/subsystem-specific decoding (R1-2 / R1-4).
///        Registered per `EAssetType`. Default generic decoding works with zero registration (R1-3).
class IAssetFactory
{
public:
    virtual ~IAssetFactory() = default;

    /// @brief Invoked on the `AssetIO` thread after header & initial chunks have been read,
    ///        verified, and decompressed. Must NOT touch non-thread-safe main-thread state.
    [[nodiscard]] virtual std::shared_ptr<IAssetObject> DecodeOnIOThread(
        const FAssetHeader& Header,
        std::vector<FAssetChunkData>&& InitialChunks,
        std::string& OutError) = 0;

    /// @brief Optional main-thread finalization invoked inside `PumpCompleted()` before exposing
    ///        the asset as `Ready` (e.g., enqueueing GPU upload or registering animation data).
    virtual bool FinalizeOnMainThread(IAssetObject& Asset, std::string& OutError)
    {
        (void)Asset;
        (void)OutError;
        return true;
    }

    /// @brief Optional hook invoked inside `PumpCompleted()` when a progressive chunk (e.g. a
    ///        higher-res texture mip, mesh LOD, or next audio PCM page) finishes streaming.
    virtual void OnChunkStreamedOnMainThread(IAssetObject& Asset, const FAssetChunkData& Chunk)
    {
        (void)Asset;
        (void)Chunk;
    }
};

// ── Streaming Request Options & Callbacks ────────────────────────────────────────────────────

struct FAssetLoadOptions
{
    EAssetLoadPriority Priority            = EAssetLoadPriority::Normal;
    /// When true, streams every chunk in the `.masset` immediately.
    /// When false, loads only `Metadata` + lowest-detail tail chunk (for progressive streaming).
    bool               bLoadAllChunks      = true;
    /// Prefetch registered direct dependencies, including on a cache hit or
    /// when upgrading a prefetched asset to a caller-owned load. Each owner
    /// pins a given dependency once until its last caller releases, or the
    /// load fails or is cancelled. Pins do not propagate to another hop.
    /// Ready describes the requested asset. Check dependencies separately.
    bool               bLoadDependencies   = true;
};

struct FAssetLoadCompletion
{
    FAssetHandle                  Handle{};
    FAssetGuid                    Guid{};
    EAssetLoadState               State = EAssetLoadState::Failed;
    std::shared_ptr<IAssetObject> Asset;
    std::string                   Error;
};

struct FAssetChunkCompletion
{
    FAssetChunkRequestId RequestId{};
    FAssetHandle         Handle{};
    FAssetGuid           Guid{};
    EAssetChunkKind      Kind       = EAssetChunkKind::Metadata;
    std::uint16_t        LevelIndex = 0;
    bool                 bSucceeded = false;
    FAssetChunkData      Chunk;
    std::string          Error;
};

using FAssetLoadCallback  = TUniqueFunction<void(const FAssetLoadCompletion&)>;
using FAssetChunkCallback = TUniqueFunction<void(const FAssetChunkCompletion&)>;

// ── Public Service Interface (`Asset` logical module) ────────────────────────────────────────

/// Threading & Lifecycle Contract:
///   - `ScanContentRoot`, `RegisterAssetRecord`, `RegisterFactory`, `LoadAsync`, `LoadSync`,
///     `RequestChunkAsync`, `Release`, `CancelLoad`, `FindRecord*`, `GetLoadState`, `GetAsset`,
///     and `GetStats` are thread-safe.
///   - `PumpCompleted` should be invoked on the main/frame thread (single consumer); it drains
///     the `AssetIO` completion mailbox in deterministic order and fires user callbacks.
///   - Cache hits and streamed chunks are checked for eviction before dispatch. Release
///     alone does not cancel callbacks or wait for in-flight ones. Never capture a raw world
///     pointer whose lifetime ends before dispatch. CancelLoad reports cancellation to
///     pending callbacks synchronously on the caller's thread.
///   - During module shutdown (`RequestStop`), new async loads are rejected; `PollStop` stays
///     `Pending` until `AssetIO` finishes in-flight reads and all queued callbacks/captures are
///     destroyed.
class IAssetService
{
public:
    virtual ~IAssetService() = default;

    // ── 1. Registry & Header-Only Scanning ───────────────────────────────────────────────────

    /// @brief Scans a VFS directory (loose files or mounted `.mpak`) for `.masset` files,
    ///        reading ONLY the `.masset` header via `VFS::ReadFileRange` (zero bulk IO).
    /// @return Number of valid `.masset` records discovered/updated.
    virtual std::size_t ScanContentRoot(std::string_view VirtualRoot = "/Content") = 0;

    /// @brief Register or move one GUID. Virtual paths use VFS normalization.
    ///        A path owned by another GUID is rejected
    ///        without changing either entry. Live reads retain their original manifest.
    virtual bool RegisterAssetRecord(const FAssetRecord& Record) = 0;

    virtual void ClearRegistry() = 0;

    [[nodiscard]] virtual bool FindRecordByGuid(const FAssetGuid& Guid, FAssetRecord& OutRecord) const = 0;
    [[nodiscard]] virtual bool FindRecordByPath(std::string_view VirtualPath, FAssetRecord& OutRecord) const = 0;
    [[nodiscard]] virtual std::size_t GetRegisteredAssetCount() const noexcept = 0;
    virtual void EnumerateRegisteredAssets(std::vector<FAssetRecord>& OutRecords) const = 0;

    // ── 2. Typed Factory Registration (R1-2 / R1-4) ──────────────────────────────────────────

    /// @brief Registers a custom decoder factory for `Type`. Caller must call `UnregisterFactory`
    ///        before unloading any plugin that owns the factory's code (R0-3).
    virtual bool RegisterFactory(EAssetType Type, std::shared_ptr<IAssetFactory> Factory) = 0;
    virtual void UnregisterFactory(EAssetType Type) = 0;

    // ── 3. Asynchronous & Synchronous Asset Loading ──────────────────────────────────────────

    /// @brief Acquires a ref-counted handle and schedules background loading on `AssetIO`.
    ///        If already `Ready`, queues an immediate completion (delivered on next `PumpCompleted`).
    [[nodiscard]] virtual FAssetHandle LoadAsync(const FAssetGuid& Guid,
        const FAssetLoadOptions& Options = {},
        FAssetLoadCallback OnComplete = {}) = 0;

    [[nodiscard]] virtual FAssetHandle LoadAsyncByPath(std::string_view VirtualPath,
        const FAssetLoadOptions& Options = {},
        FAssetLoadCallback OnComplete = {}) = 0;

    /// @brief Convenience blocking load (waits for `AssetIO` and pumps completion). Do NOT call
    ///        from inside `AssetIO` or an asset completion callback.
    [[nodiscard]] virtual FAssetHandle LoadSync(const FAssetGuid& Guid,
        const FAssetLoadOptions& Options = {}) = 0;

    /// @brief Requests a specific chunk (e.g. texture mip, mesh LOD, audio PCM page) to be
    ///        streamed asynchronously on `AssetIO` using `VFS::ReadFileRange`.
    [[nodiscard]] virtual FAssetChunkRequestId RequestChunkAsync(FAssetHandle Handle,
        EAssetChunkKind Kind,
        std::uint16_t LevelIndex,
        EAssetLoadPriority Priority = EAssetLoadPriority::Normal,
        FAssetChunkCallback OnComplete = {}) = 0;

    /// @brief Cancels a pending/in-flight load if no other live ref holds it (stale completions
    ///        are silently dropped via load generation checks).
    virtual bool CancelLoad(FAssetHandle Handle) = 0;

    /// @brief Decrements the refcount of `Handle`. When refcount hits 0, the asset becomes
    ///        eligible for LRU budget eviction (or immediate eviction on `CollectGarbage`).
    virtual bool Release(FAssetHandle Handle) = 0;

    /// @brief Acquires an additional refcount on an existing live handle.
    virtual bool AddRef(FAssetHandle Handle) = 0;

    // ── 4. Query Resident State ──────────────────────────────────────────────────────────────

    [[nodiscard]] virtual EAssetLoadState GetLoadState(FAssetHandle Handle) const noexcept = 0;
    [[nodiscard]] virtual std::shared_ptr<IAssetObject> GetAsset(FAssetHandle Handle) const = 0;
    [[nodiscard]] virtual std::shared_ptr<IAssetObject> FindLoadedAsset(const FAssetGuid& Guid) const = 0;

    // ── 5. Frame Completion Pump & Budget Eviction ───────────────────────────────────────────

    /// @brief Drains completed asset & chunk loads from `AssetIO` (`TMailbox`), runs main-thread
    ///        finalization, fires user callbacks, and enforces LRU memory budget.
    /// @param MaxCompletions 0 = drain all pending completions; >0 = frame time-slicing cap.
    ///        The default provider alternates ready asset and chunk queues under contention,
    ///        preserving FIFO within each queue even when the frame budget is one.
    /// @return Number of completions processed.
    virtual std::size_t PumpCompleted(std::size_t MaxCompletions = 0) = 0;

    /// @brief Flushes the `AssetIO` server thread and pumps all resulting completions.
    virtual void FlushAsyncLoads() = 0;

    /// @brief Configures the soft LRU memory budget for unreferenced (refcount == 0) resident assets.
    ///        0 disables automatic eviction (manual `CollectGarbage` still works).
    virtual void SetMemoryBudgetBytes(std::uint64_t BudgetBytes) = 0;

    /// @brief Immediately evicts unreferenced resident assets (oldest-used first).
    /// @param TargetBytes Keep resident memory <= TargetBytes (0 = evict all unreferenced assets).
    /// @return Number of assets evicted.
    virtual std::size_t CollectGarbage(std::uint64_t TargetBytes = 0) = 0;

    /// @brief Try to drop just the current cache entry for Guid at this synchronization
    ///        point. Does not change the manifest or cancel a live load. Returns false
    ///        when absent, referenced, pinned, loading or unsupported by this provider.
    ///        Like global eviction, this discards undelivered callbacks for that slot.
    virtual bool TryEvictUnreferenced(const FAssetGuid&) { return false; }

    [[nodiscard]] virtual FAssetStreamingStats GetStats() const = 0;
    [[nodiscard]] virtual bool IsAsyncIOActive() const noexcept = 0;

    /// @brief Enumerates live/loading/failed asset slots for runtime diagnostics & Agent inspection.
    virtual void EnumerateLoadedSlots(std::vector<FAssetSlotInspectInfo>& OutSlots) const
    {
        OutSlots.clear();
    }
};

[[nodiscard]] inline TServiceLease<IAssetService> GetAssetService(
    const FServiceRegistry& Services = GetServiceRegistry())
{
    return Services.Acquire<IAssetService>();
}

} // namespace Maho
