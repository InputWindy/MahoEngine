// Copyright (c) 2026 Maho Engine contributors.
/// @file
/// @brief `MahoAsset` default runtime asset streaming plugin (`IAssetService`).
///
/// Key guarantees (R0-3 / R1-9 / R1-10):
///   - Owns a dedicated `FThreadedServer("AssetIO")` managed by `Runtime/Async`.
///   - Never retains a permanent `TServiceLease<IVirtualFileSystem>` across calls; acquires
///     short-lived leases per VFS read so shutdown ordering is strictly honored.
///   - Header-only scanning uses `VFS::ReadFileRange` (reads 64-byte fixed prefix, then exact
///     `TotalHeaderSize`), avoiding reading megabytes of bulk mip/mesh/PCM data at boot.
///   - Progressive chunk streaming (`RequestChunkAsync`) reads only the single chunk byte range
///     via `VFS::ReadFileRange`, validates its FNV-1a 64-bit hash, LZ4-decompresses on `AssetIO`,
///     and delivers the chunk to `PumpCompleted()` via `TMailbox`.
///   - `RequestStop` closes submission immediately and triggers async stop; `PollStop` returns
///     `Ready` only once `InFlightIO == 0`, `AssetIO` has no pending tasks, and all mailboxes /
///     callbacks / factories have been cleared.
#include <Asset/IAsset.h>
#include <Asset/ResidentAsset.h>
#include <Core/Module/Module.h>
#include <Log/ILog.h>
#include <Runtime/Async/Async.h>
#include <Runtime/Async/EventChannel.h>
#include <Runtime/Async/ThreadedServer.h>
#include <VFS/IVFS.h>
#include <VFS/VirtualPath.h>

#include "AssetCodec.h"

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace
{

void LogAsset(Maho::FServiceRegistry* Services, Maho::ELogLevel Level, std::string_view Message) noexcept
{
#if MAHO_WITH_LOGGING
    if (Services == nullptr) { return; }
    try
    {
        if (auto Log = Services->Acquire<Maho::ILog>())
        {
            Log->LogRaw(Level, "Asset", Message);
        }
    }
    catch (...) {}
#else
    (void)Services;
    (void)Level;
    (void)Message;
#endif
}

[[nodiscard]] bool EndsWithCaseInsensitive(std::string_view Str, std::string_view Suffix) noexcept
{
    if (Str.size() < Suffix.size()) { return false; }
    const std::size_t Offset = Str.size() - Suffix.size();
    for (std::size_t I = 0; I < Suffix.size(); ++I)
    {
        unsigned char A = static_cast<unsigned char>(Str[Offset + I]);
        unsigned char B = static_cast<unsigned char>(Suffix[I]);
        if (A >= 'A' && A <= 'Z') { A = static_cast<unsigned char>(A - 'A' + 'a'); }
        if (B >= 'A' && B <= 'Z') { B = static_cast<unsigned char>(B - 'A' + 'a'); }
        if (A != B) { return false; }
    }
    return true;
}

class FGenericAssetObject final : public Maho::FResidentAsset
{
public:
    using FResidentAsset::FResidentAsset;
    using FResidentAsset::UpsertChunk;
};

/// @brief Reads `.masset` header from VFS using strictly bounded `ReadFileRange` calls.
[[nodiscard]] bool ReadAssetHeaderFromVFS(Maho::IVirtualFileSystem& VFS,
    std::string_view VirtualPath,
    Maho::FAssetHeader& OutHeader,
    std::uint64_t& OutFileSize,
    std::uint64_t& OutBytesRead,
    std::string& OutError)
{
    OutHeader    = Maho::FAssetHeader{};
    OutFileSize  = 0;
    OutBytesRead = 0;

    Maho::FVFSFileInfo Info{};
    if (!VFS.GetFileInfo(VirtualPath, Info) || Info.SizeBytes < Maho::KAssetFixedHeaderBytes)
    {
        OutError = "asset file missing or smaller than fixed header";
        return false;
    }
    OutFileSize = Info.SizeBytes;

    std::vector<std::byte> Prefix;
    if (!VFS.ReadFileRange(VirtualPath, 0u, Maho::KAssetFixedHeaderBytes, Prefix))
    {
        OutError = "failed to read fixed asset header";
        return false;
    }
    OutBytesRead += Prefix.size();

    Maho::FAssetFixedHeaderInfo Fixed{};
    if (!Maho::PeekAssetFixedHeader(Prefix, Fixed))
    {
        OutError = "invalid .masset magic or format version";
        return false;
    }
    if (Fixed.TotalHeaderSize > OutFileSize)
    {
        OutError = "corrupt .masset TotalHeaderSize exceeds file size";
        return false;
    }

    std::vector<std::byte> HeaderBuf;
    if (Fixed.TotalHeaderSize == Maho::KAssetFixedHeaderBytes)
    {
        HeaderBuf = std::move(Prefix);
    }
    else
    {
        if (!VFS.ReadFileRange(VirtualPath, 0u, Fixed.TotalHeaderSize, HeaderBuf))
        {
            OutError = "failed to read variable asset header";
            return false;
        }
        OutBytesRead += HeaderBuf.size();
    }

    if (!Maho::ParseAssetHeader(HeaderBuf, OutHeader, OutFileSize))
    {
        OutError = "failed to parse .masset header table";
        return false;
    }
    if (OutHeader.VirtualPath.empty())
    {
        OutHeader.VirtualPath = std::string(VirtualPath);
    }
    return true;
}

[[nodiscard]] bool ReadAndDecodeSingleChunk(Maho::IVirtualFileSystem& VFS,
    std::string_view VirtualPath,
    const Maho::FAssetChunkDesc& Desc,
    Maho::FAssetChunkData& OutChunk,
    std::uint64_t& OutBytesRead,
    std::uint64_t& OutBytesDecompressed,
    std::string& OutError)
{
    std::vector<std::byte> Stored;
    if (Desc.CompressedSize > 0u)
    {
        if (!VFS.ReadFileRange(VirtualPath, Desc.FileOffset,
                static_cast<std::size_t>(Desc.CompressedSize), Stored))
        {
            OutError = "VFS ReadFileRange failed for chunk";
            return false;
        }
        OutBytesRead += Stored.size();
    }

    OutChunk.Kind       = Desc.Kind;
    OutChunk.LevelIndex = Desc.LevelIndex;
    if (!Maho::AssetDetail::DecompressChunkBytes(Stored, Desc.Compression,
            Desc.UncompressedSize, Desc.ContentHash64, OutChunk.Bytes, OutError))
    {
        return false;
    }
    OutBytesDecompressed += OutChunk.Bytes.size();
    return true;
}

/// @brief Selects which chunks should be loaded during initial asset load when `bLoadAllChunks == false`.
[[nodiscard]] bool ShouldIncludeInInitialLoad(const Maho::FAssetHeader& Header,
    const Maho::FAssetChunkDesc& Chunk,
    bool bLoadAllChunks) noexcept
{
    if (bLoadAllChunks) { return true; }
    if (Chunk.Kind == Maho::EAssetChunkKind::Metadata
        || Chunk.Kind == Maho::EAssetChunkKind::Skeleton
        || Chunk.Kind == Maho::EAssetChunkKind::DataBlob)
    {
        return true;
    }
    if (Chunk.Kind == Maho::EAssetChunkKind::TextureMip)
    {
        // Load only the highest (smallest) mip level as the resident tail mip.
        std::uint16_t MaxMip = 0;
        for (const Maho::FAssetChunkDesc& C : Header.Chunks)
        {
            if (C.Kind == Maho::EAssetChunkKind::TextureMip && C.LevelIndex > MaxMip)
            {
                MaxMip = C.LevelIndex;
            }
        }
        return Chunk.LevelIndex == MaxMip;
    }
    if (Chunk.Kind == Maho::EAssetChunkKind::MeshLod)
    {
        // Load only the coarsest LOD as the initial streaming fallback.
        std::uint16_t MaxLod = 0;
        for (const Maho::FAssetChunkDesc& C : Header.Chunks)
        {
            if (C.Kind == Maho::EAssetChunkKind::MeshLod && C.LevelIndex > MaxLod)
            {
                MaxLod = C.LevelIndex;
            }
        }
        return Chunk.LevelIndex == MaxLod;
    }
    if (Chunk.Kind == Maho::EAssetChunkKind::AudioPcm)
    {
        // Load only page 0 as the initial playback head buffer.
        return Chunk.LevelIndex == 0u;
    }
    return false;
}

class FAssetService final : public Maho::IAssetService
{
    struct FActiveCall
    {
        explicit FActiveCall(std::atomic<std::size_t>& Calls) noexcept : Count(Calls) { ++Count; }
        ~FActiveCall() { --Count; }
        std::atomic<std::size_t>& Count;
    };
public:
    explicit FAssetService(Maho::FServiceRegistry* InServices)
        : Services(InServices)
        , IOServer("AssetIO", MAHO_LOGICAL_MODULE_NAME)
        , CompletedAssetMailbox(MAHO_LOGICAL_MODULE_NAME)
        , CompletedChunkMailbox(MAHO_LOGICAL_MODULE_NAME)
    {
    }

    ~FAssetService() override
    {
        Shutdown();
    }

    bool Initialize()
    {
        bStopping.store(false, std::memory_order_release);
        bHasAsyncIO = IOServer.Initialize();
        if (bHasAsyncIO)
        {
            LogAsset(Services, Maho::ELogLevel::Info,
                "AssetIO dedicated streaming thread initialized via Runtime/Async");
        }
        else
        {
            LogAsset(Services, Maho::ELogLevel::Info,
                "Asset running without Runtime/Async host (synchronous IO fallback)");
        }
        return true;
    }

    void BeginStop() noexcept
    {
        bStopping.store(true);
    }

    [[nodiscard]] bool PollStopReady() noexcept
    {
        // Include callers between slot reservation and Post, inline IO and
        // the completion consumer itself. No new work can enter after stop.
        if (ActiveCalls.load() != 0u) { return false; }
        if (InFlightAssetIO.load(std::memory_order_acquire) != 0u) { return false; }
        if (InFlightChunkIO.load(std::memory_order_acquire) != 0u) { return false; }
        if (bHasAsyncIO && !IOServer.IsIdle()) { return false; }

        try
        {
            CompletedAssetMailbox.Clear();
            CompletedChunkMailbox.Clear();
            // Factories, custom objects and captures can release other assets
            // in their destructors. Detach under Mutex and destroy outside it.
            decltype(PendingAssetCompletions) Assets;
            decltype(PendingChunkCompletions) Chunks;
            decltype(PendingChunkCallbacks) ChunkCallbacks;
            decltype(Factories) Decoders;
            std::vector<std::vector<Maho::FAssetLoadCallback>> Callbacks;
            std::lock_guard Lock(Mutex);
            for (auto& Slot : Slots)
            {
                if (!Slot.PendingCallbacks.empty()) { Callbacks.emplace_back().swap(Slot.PendingCallbacks); }
            }
            Assets.swap(PendingAssetCompletions);
            Chunks.swap(PendingChunkCompletions);
            ChunkCallbacks.swap(PendingChunkCallbacks);
            Decoders.swap(Factories);
        }
        catch (...) { return false; }
        return true;
    }

    void Shutdown() noexcept
    {
        BeginStop();
        try
        {
            if (bHasAsyncIO)
            {
                IOServer.Shutdown();
                bHasAsyncIO = false;
            }
            (void)PollStopReady();
            decltype(Slots) Retired;
            std::lock_guard Lock(Mutex);
            Retired.swap(Slots);
            GuidToSlot.clear();
            FreeSlots.clear();
            RegistryByGuid.clear();
            PathToGuid.clear();
        }
        catch (...) {}
    }

    // ── 1. Registry & Header-Only Scanning ───────────────────────────────────────────────────

    std::size_t ScanContentRoot(std::string_view VirtualRoot) override
    {
        if (bStopping.load(std::memory_order_acquire) || Services == nullptr) { return 0; }
        auto VfsLease = Services->Acquire<Maho::IVirtualFileSystem>();
        if (!VfsLease) { return 0; }

        std::vector<Maho::FVFSFileInfo> Files;
        VfsLease->EnumerateFiles(VirtualRoot, true, Files);

        std::size_t Registered = 0;
        std::uint64_t TotalHeaderBytes = 0;
        for (const Maho::FVFSFileInfo& Info : Files)
        {
            if (!EndsWithCaseInsensitive(Info.VirtualPath, ".masset"))
            {
                continue;
            }
            Maho::FAssetHeader Header{};
            std::uint64_t FileSize  = 0;
            std::uint64_t BytesRead = 0;
            std::string Error;
            if (!ReadAssetHeaderFromVFS(*VfsLease, Info.VirtualPath, Header, FileSize, BytesRead, Error))
            {
                LogAsset(Services, Maho::ELogLevel::Warn,
                    "ScanContentRoot skipped invalid asset: " + Info.VirtualPath + " (" + Error + ")");
                continue;
            }
            TotalHeaderBytes += BytesRead;

            Maho::FAssetRecord Rec{};
            Rec.Guid           = Header.Guid;
            Rec.AssetType      = Header.AssetType;
            Rec.TargetPlatform = Header.TargetPlatform;
            Rec.SchemaVersion  = Header.SchemaVersion;
            Rec.SourceHash64   = Header.SourceHash64;
            Rec.FileSizeBytes  = FileSize;
            Rec.VirtualPath    = Info.VirtualPath;
            Rec.TypeTag        = Header.TypeTag;
            Rec.Dependencies   = Header.Dependencies;
            Rec.ChunkCount     = static_cast<std::uint32_t>(Header.Chunks.size());

            if (RegisterAssetRecord(Rec))
            {
                ++Registered;
            }
        }
        TotalBytesReadFromVFS.fetch_add(TotalHeaderBytes, std::memory_order_relaxed);
        return Registered;
    }

    bool RegisterAssetRecord(const Maho::FAssetRecord& Record) override
    {
        std::string Canonical;
        if (bStopping.load(std::memory_order_acquire) || !Record.Guid.IsValid()
            || !Maho::TryNormalizeVirtualPath(Record.VirtualPath, Canonical))
        {
            return false;
        }
        std::lock_guard Lock(Mutex);
        const auto Path = PathToGuid.find(Canonical);
        if (Path != PathToGuid.end() && Path->second != Record.Guid) { return false; }
        const auto OldIt = RegistryByGuid.find(Record.Guid);
        if (OldIt != RegistryByGuid.end() && OldIt->second.VirtualPath != Canonical)
        {
            PathToGuid.erase(OldIt->second.VirtualPath);
        }
        auto& Stored = RegistryByGuid[Record.Guid];
        Stored = Record;
        Stored.VirtualPath = std::move(Canonical);
        PathToGuid[Stored.VirtualPath] = Record.Guid;
        return true;
    }

    void ClearRegistry() override
    {
        std::lock_guard Lock(Mutex);
        RegistryByGuid.clear();
        PathToGuid.clear();
    }

    bool FindRecordByGuid(const Maho::FAssetGuid& Guid, Maho::FAssetRecord& OutRecord) const override
    {
        std::lock_guard Lock(Mutex);
        const auto It = RegistryByGuid.find(Guid);
        if (It == RegistryByGuid.end()) { return false; }
        OutRecord = It->second;
        return true;
    }

    bool FindRecordByPath(std::string_view VirtualPath, Maho::FAssetRecord& OutRecord) const override
    {
        std::string Canonical;
        if (!Maho::TryNormalizeVirtualPath(VirtualPath, Canonical)) { return false; }
        std::lock_guard Lock(Mutex);
        const auto Pit = PathToGuid.find(Canonical);
        if (Pit == PathToGuid.end()) { return false; }
        const auto Rit = RegistryByGuid.find(Pit->second);
        if (Rit == RegistryByGuid.end()) { return false; }
        OutRecord = Rit->second;
        return true;
    }

    std::size_t GetRegisteredAssetCount() const noexcept override
    {
        std::lock_guard Lock(Mutex);
        return RegistryByGuid.size();
    }

    void EnumerateRegisteredAssets(std::vector<Maho::FAssetRecord>& OutRecords) const override
    {
        std::lock_guard Lock(Mutex);
        OutRecords.clear();
        OutRecords.reserve(RegistryByGuid.size());
        for (const auto& [Guid, Rec] : RegistryByGuid)
        {
            OutRecords.push_back(Rec);
        }
        std::sort(OutRecords.begin(), OutRecords.end(),
            [](const Maho::FAssetRecord& A, const Maho::FAssetRecord& B)
            {
                return A.VirtualPath < B.VirtualPath;
            });
    }

    // ── 2. Typed Factory Registration ────────────────────────────────────────────────────────

    bool RegisterFactory(Maho::EAssetType Type, std::shared_ptr<Maho::IAssetFactory> Factory) override
    {
        if (bStopping.load(std::memory_order_acquire) || !Factory) { return false; }
        std::lock_guard Lock(Mutex);
        if (bStopping.load(std::memory_order_acquire)) { return false; }
        Factories[Type].swap(Factory);
        return true;
    }

    void UnregisterFactory(Maho::EAssetType Type) override
    {
        std::shared_ptr<Maho::IAssetFactory> Retired;
        std::lock_guard Lock(Mutex);
        if (const auto It = Factories.find(Type); It != Factories.end())
        {
            Retired = std::move(It->second);
            Factories.erase(It);
        }
    }

    // ── 3. Async / Sync Loading ──────────────────────────────────────────────────────────────

    Maho::FAssetHandle LoadAsync(const Maho::FAssetGuid& Guid,
        const Maho::FAssetLoadOptions& Options,
        Maho::FAssetLoadCallback OnComplete) override
    {
        FActiveCall Active(ActiveCalls);
        if (bStopping.load() || !Guid.IsValid())
        {
            return {};
        }

        Maho::FAssetHandle Handle{};
        FPendingRead Primary;
        std::vector<FPendingRead> Dependencies;
        FAssetIOCompletion Immediate;
        {
            std::lock_guard Lock(Mutex);
            const auto RecIt = RegistryByGuid.find(Guid);
            if (bStopping.load(std::memory_order_acquire) || RecIt == RegistryByGuid.end()) { return {}; }
            Handle = PrepareReadLocked(RecIt->second, Primary);
            {
                FSlot& Slot = Slots[Handle.Index];
                ++Slot.RefCount;
                if (Slot.State == Maho::EAssetLoadState::Ready && OnComplete)
                {
                    Immediate.Handle = Handle;
                    Immediate.Guid = Guid;
                    Immediate.LoadGen = Slot.LoadGen;
                    Immediate.bAlreadyReady = true;
                    Immediate.bSucceeded = true;
                    Immediate.Asset = Slot.Asset;
                    Immediate.DirectCallback = std::move(OnComplete);
                }
                else if (OnComplete)
                {
                    Slot.PendingCallbacks.push_back(std::move(OnComplete));
                }
            }
            // Acquire each direct pin in the same critical section as the
            // caller's reference. This also covers a cached or prefetched slot.
            if (Options.bLoadDependencies)
            {
                PinDependenciesLocked(Handle, Dependencies);
            }
        }

        // Never dispatch under the lock. In a standalone host IO may run inline.
        auto DepOptions = Options;
        DepOptions.bLoadDependencies = false;
        for (auto& Dep : Dependencies)
        {
            DispatchAssetIO(Dep.Handle, std::move(Dep.Record), Dep.LoadGen, DepOptions, std::move(Dep.Factory));
        }
        if (Primary.Handle.IsValid())
        {
            DispatchAssetIO(Handle, std::move(Primary.Record), Primary.LoadGen, Options, std::move(Primary.Factory));
        }
        if (Immediate.DirectCallback) { CompletedAssetMailbox.Push(std::move(Immediate)); }
        return Handle;
    }

    Maho::FAssetHandle LoadAsyncByPath(std::string_view VirtualPath,
        const Maho::FAssetLoadOptions& Options,
        Maho::FAssetLoadCallback OnComplete) override
    {
        Maho::FAssetRecord Rec{};
        if (!FindRecordByPath(VirtualPath, Rec))
        {
            // Attempt an on-demand header peek for unregistered paths.
            if (Services != nullptr)
            {
                if (auto VfsLease = Services->Acquire<Maho::IVirtualFileSystem>())
                {
                    Maho::FAssetHeader Header{};
                    std::uint64_t FileSize = 0, BytesRead = 0;
                    std::string Err;
                    if (ReadAssetHeaderFromVFS(*VfsLease, VirtualPath, Header, FileSize, BytesRead, Err))
                    {
                        TotalBytesReadFromVFS.fetch_add(BytesRead, std::memory_order_relaxed);
                        Rec.Guid           = Header.Guid;
                        Rec.AssetType      = Header.AssetType;
                        Rec.TargetPlatform = Header.TargetPlatform;
                        Rec.SchemaVersion  = Header.SchemaVersion;
                        Rec.SourceHash64   = Header.SourceHash64;
                        Rec.FileSizeBytes  = FileSize;
                        Rec.VirtualPath    = std::string(VirtualPath);
                        Rec.TypeTag        = Header.TypeTag;
                        Rec.Dependencies   = Header.Dependencies;
                        Rec.ChunkCount     = static_cast<std::uint32_t>(Header.Chunks.size());
                        if (!RegisterAssetRecord(Rec)) { return {}; }
                    }
                    else
                    {
                        return {};
                    }
                }
                else
                {
                    return {};
                }
            }
            else
            {
                return {};
            }
        }
        return LoadAsync(Rec.Guid, Options, std::move(OnComplete));
    }

    Maho::FAssetHandle LoadSync(const Maho::FAssetGuid& Guid,
        const Maho::FAssetLoadOptions& Options) override
    {
        if (bHasAsyncIO && IOServer.IsServerThread())
        {
            return {}; // Prevent self-deadlock on AssetIO thread.
        }
        const Maho::FAssetHandle Handle = LoadAsync(Guid, Options, {});
        if (!Handle.IsValid()) { return {}; }
        FlushAsyncLoads();
        return Handle;
    }

    Maho::FAssetChunkRequestId RequestChunkAsync(Maho::FAssetHandle Handle,
        Maho::EAssetChunkKind Kind,
        std::uint16_t LevelIndex,
        Maho::EAssetLoadPriority Priority,
        Maho::FAssetChunkCallback OnComplete) override
    {
        (void)Priority;
        FActiveCall Active(ActiveCalls);
        if (bStopping.load() || !Handle.IsValid())
        {
            return {};
        }

        Maho::FAssetGuid          Guid{};
        std::string               VirtualPath;
        Maho::FAssetChunkDesc     TargetDesc{};
        bool                      bFoundChunk = false;
        std::optional<Maho::FAssetChunkData> AlreadyResident;
        Maho::FAssetChunkRequestId ReqId{};

        {
            std::lock_guard Lock(Mutex);
            if (Handle.Index >= Slots.size()) { return {}; }
            FSlot& Slot = Slots[Handle.Index];
            if (!Slot.bInUse || Slot.Generation != Handle.Generation
                || Slot.State != Maho::EAssetLoadState::Ready || !Slot.Asset)
            {
                return {};
            }
            Slot.LastUseSeq = ++AccessSeq;
            Guid        = Slot.Guid;
            VirtualPath = Slot.VirtualPath;

            if (const Maho::FAssetChunkData* Existing = Slot.Asset->FindChunk(Kind, LevelIndex))
            {
                AlreadyResident = *Existing;
            }
            else
            {
                for (const Maho::FAssetChunkDesc& C : Slot.Asset->GetHeader().Chunks)
                {
                    if (C.Kind == Kind && C.LevelIndex == LevelIndex)
                    {
                        TargetDesc  = C;
                        bFoundChunk = true;
                        break;
                    }
                }
                if (!bFoundChunk) { return {}; }
            }

            ReqId = { ++NextChunkReqId };
            if (OnComplete)
            {
                PendingChunkCallbacks[ReqId.Value] = std::move(OnComplete);
            }
        }

        if (AlreadyResident.has_value())
        {
            FChunkIOCompletion Done{};
            Done.RequestId  = ReqId;
            Done.Handle     = Handle;
            Done.Guid       = Guid;
            Done.Kind       = Kind;
            Done.LevelIndex = LevelIndex;
            Done.bSucceeded = true;
            Done.bAlreadyResident = true;
            Done.Chunk      = std::move(*AlreadyResident);
            CompletedChunkMailbox.Push(std::move(Done));
            return ReqId;
        }

        auto Work = [this, ReqId, Handle, Guid, VirtualPath, TargetDesc]()
        {
            FChunkIOCompletion Done{};
            Done.RequestId  = ReqId;
            Done.Handle     = Handle;
            Done.Guid       = Guid;
            Done.Kind       = TargetDesc.Kind;
            Done.LevelIndex = TargetDesc.LevelIndex;

            if (bStopping.load(std::memory_order_acquire) || Services == nullptr)
            {
                Done.bSucceeded = false;
                Done.Error      = "asset service stopping";
            }
            else if (auto VfsLease = Services->Acquire<Maho::IVirtualFileSystem>())
            {
                std::uint64_t BytesRead = 0;
                std::uint64_t BytesDec  = 0;
                Done.bSucceeded = ReadAndDecodeSingleChunk(*VfsLease, VirtualPath, TargetDesc,
                    Done.Chunk, BytesRead, BytesDec, Done.Error);
                TotalBytesReadFromVFS.fetch_add(BytesRead, std::memory_order_relaxed);
                TotalBytesDecompressed.fetch_add(BytesDec, std::memory_order_relaxed);
                if (Done.bSucceeded)
                {
                    TotalChunksStreamed.fetch_add(1u, std::memory_order_relaxed);
                }
            }
            else
            {
                Done.bSucceeded = false;
                Done.Error      = "VFS service unavailable";
            }

            CompletedChunkMailbox.Push(std::move(Done));
        };

        if (bHasAsyncIO)
        {
            InFlightChunkIO.fetch_add(1u, std::memory_order_acq_rel);
            const bool bPosted = IOServer.TryPost([this, Fn = std::move(Work)]() mutable
            {
                struct FGuard
                {
                    std::atomic<std::size_t>& C;
                    ~FGuard() { C.fetch_sub(1u, std::memory_order_acq_rel); }
                } G{ InFlightChunkIO };
                Fn();
            });
            if (!bPosted)
            {
                InFlightChunkIO.fetch_sub(1u, std::memory_order_acq_rel);
                std::lock_guard Lock(Mutex);
                PendingChunkCallbacks.erase(ReqId.Value);
                return {};
            }
        }
        else
        {
            Work();
        }
        return ReqId;
    }

    bool CancelLoad(Maho::FAssetHandle Handle) override
    {
        if (!Handle.IsValid()) { return false; }
        std::vector<Maho::FAssetLoadCallback> CancelledCbs;
        Maho::FAssetGuid Guid{};
        {
            std::lock_guard Lock(Mutex);
            if (Handle.Index >= Slots.size()) { return false; }
            FSlot& Slot = Slots[Handle.Index];
            if (!Slot.bInUse || Slot.Generation != Handle.Generation) { return false; }
            if (Slot.RefCount != 1u || Slot.DependencyRefs != 0u) { return false; }
            if (Slot.State != Maho::EAssetLoadState::Queued && Slot.State != Maho::EAssetLoadState::Loading)
            {
                return false;
            }
            // Bump LoadGen so any in-flight IO completion is dropped cleanly as stale.
            Slot.LoadGen = ++NextLoadGen;
            Slot.State   = Maho::EAssetLoadState::Cancelled;
            UnpinDependenciesLocked(Slot);
            Guid         = Slot.Guid;
            CancelledCbs.swap(Slot.PendingCallbacks);
        }

        Maho::FAssetLoadCompletion Comp{};
        Comp.Handle = Handle;
        Comp.Guid   = Guid;
        Comp.State  = Maho::EAssetLoadState::Cancelled;
        Comp.Error  = "cancelled";
        for (auto& Cb : CancelledCbs)
        {
            if (Cb) { Cb(Comp); }
        }
        return true;
    }

    bool AddRef(Maho::FAssetHandle Handle) override
    {
        if (!Handle.IsValid()) { return false; }
        std::lock_guard Lock(Mutex);
        if (Handle.Index >= Slots.size()) { return false; }
        FSlot& Slot = Slots[Handle.Index];
        if (!Slot.bInUse || Slot.Generation != Handle.Generation) { return false; }
        Slot.RefCount += 1u;
        Slot.LastUseSeq = ++AccessSeq;
        return true;
    }

    bool Release(Maho::FAssetHandle Handle) override
    {
        if (!Handle.IsValid()) { return false; }
        std::lock_guard Lock(Mutex);
        if (Handle.Index >= Slots.size()) { return false; }
        FSlot& Slot = Slots[Handle.Index];
        if (!Slot.bInUse || Slot.Generation != Handle.Generation || Slot.RefCount == 0u)
        {
            return false;
        }
        Slot.LastUseSeq = ++AccessSeq;
        if (--Slot.RefCount == 0u) { UnpinDependenciesLocked(Slot); }
        return true;
    }

    // ── 4. Query Resident State ──────────────────────────────────────────────────────────────

    Maho::EAssetLoadState GetLoadState(Maho::FAssetHandle Handle) const noexcept override
    {
        if (!Handle.IsValid()) { return Maho::EAssetLoadState::Unloaded; }
        std::lock_guard Lock(Mutex);
        if (Handle.Index >= Slots.size()) { return Maho::EAssetLoadState::Unloaded; }
        const FSlot& Slot = Slots[Handle.Index];
        if (!Slot.bInUse || Slot.Generation != Handle.Generation)
        {
            return Maho::EAssetLoadState::Unloaded;
        }
        return Slot.State;
    }

    std::shared_ptr<Maho::IAssetObject> GetAsset(Maho::FAssetHandle Handle) const override
    {
        if (!Handle.IsValid()) { return nullptr; }
        std::lock_guard Lock(Mutex);
        if (Handle.Index >= Slots.size()) { return nullptr; }
        const FSlot& Slot = Slots[Handle.Index];
        if (!Slot.bInUse || Slot.Generation != Handle.Generation
            || Slot.State != Maho::EAssetLoadState::Ready)
        {
            return nullptr;
        }
        return Slot.Asset;
    }

    std::shared_ptr<Maho::IAssetObject> FindLoadedAsset(const Maho::FAssetGuid& Guid) const override
    {
        if (!Guid.IsValid()) { return nullptr; }
        std::lock_guard Lock(Mutex);
        const auto It = GuidToSlot.find(Guid);
        if (It == GuidToSlot.end()) { return nullptr; }
        const FSlot& Slot = Slots[It->second];
        if (!Slot.bInUse || Slot.State != Maho::EAssetLoadState::Ready)
        {
            return nullptr;
        }
        return Slot.Asset;
    }

    // ── 5. Frame Completion Pump & Budget Eviction ───────────────────────────────────────────

    std::size_t PumpCompleted(std::size_t MaxCompletions) override
    {
        FActiveCall Active(ActiveCalls);
        if (bStopping.load()) { return 0; }

        // Drain mailboxes into local deterministic FIFO queues.
        {
            std::vector<FAssetIOCompletion> FreshAssets;
            CompletedAssetMailbox.Drain(FreshAssets);
            std::vector<FChunkIOCompletion> FreshChunks;
            CompletedChunkMailbox.Drain(FreshChunks);

            std::lock_guard Lock(Mutex);
            for (auto& Item : FreshAssets) { PendingAssetCompletions.push_back(std::move(Item)); }
            for (auto& Item : FreshChunks) { PendingChunkCompletions.push_back(std::move(Item)); }
        }

        std::size_t Processed = 0;
        const bool  bBounded  = (MaxCompletions > 0u);

        while (!bBounded || Processed < MaxCompletions)
        {
            std::optional<FAssetIOCompletion> AssetDone;
            std::optional<FChunkIOCompletion> ChunkDone;
            {
                std::lock_guard Lock(Mutex);
                // Carry the turn across frames. Both queues progress even when
                // every frame has a single completion slot and new cache hits.
                if (!PendingAssetCompletions.empty() && (!bChunkTurn || PendingChunkCompletions.empty()))
                {
                    AssetDone = std::move(PendingAssetCompletions.front());
                    PendingAssetCompletions.pop_front();
                    bChunkTurn = true;
                }
                else if (!PendingChunkCompletions.empty())
                {
                    ChunkDone = std::move(PendingChunkCompletions.front());
                    PendingChunkCompletions.pop_front();
                    bChunkTurn = false;
                }
                else { break; }
            }
            if (AssetDone) { FinalizeAssetCompletion(std::move(*AssetDone)); }
            else { FinalizeChunkCompletion(std::move(*ChunkDone)); }
            ++Processed;
        }

        // Enforce soft LRU budget if configured.
        const std::uint64_t Budget = MemoryBudgetBytes.load(std::memory_order_acquire);
        if (Budget > 0u)
        {
            (void)CollectGarbage(Budget);
        }
        return Processed;
    }

    void FlushAsyncLoads() override
    {
        if (bHasAsyncIO)
        {
            IOServer.Flush();
        }
        (void)PumpCompleted(0);
    }

    void SetMemoryBudgetBytes(std::uint64_t BudgetBytes) override
    {
        MemoryBudgetBytes.store(BudgetBytes, std::memory_order_release);
    }

    bool TryEvictUnreferenced(const Maho::FAssetGuid& Guid) override
    {
        std::shared_ptr<Maho::IAssetObject> Retired;
        std::lock_guard Lock(Mutex);
        const auto It = GuidToSlot.find(Guid);
        if (It == GuidToSlot.end() || !CanEvict(Slots[It->second])) { return false; }
        Retired = EvictLocked(It->second);
        TotalAssetsEvicted.fetch_add(1, std::memory_order_relaxed);
        return true;
    }

    std::size_t CollectGarbage(std::uint64_t TargetBytes) override
    {
        // Custom object destructors may call back into Asset. Release after the lock.
        std::vector<std::shared_ptr<Maho::IAssetObject>> Retired;
        std::lock_guard Lock(Mutex);

        std::uint64_t CurrentBytes = 0;
        struct FEvictCandidate
        {
            std::uint32_t SlotIdx    = 0;
            std::uint64_t LastUseSeq = 0;
            std::uint64_t Bytes      = 0;
        };
        std::vector<FEvictCandidate> Candidates;

        for (std::uint32_t I = 0; I < Slots.size(); ++I)
        {
            const FSlot& S = Slots[I];
            if (!S.bInUse) { continue; }
            const std::uint64_t Footprint = S.Asset ? S.Asset->GetMemoryFootprintBytes() : 0u;
            CurrentBytes += Footprint;
            if (CanEvict(S))
            {
                Candidates.push_back({ I, S.LastUseSeq, Footprint });
            }
        }

        if (TargetBytes > 0u && CurrentBytes <= TargetBytes)
        {
            return 0;
        }

        std::sort(Candidates.begin(), Candidates.end(),
            [](const FEvictCandidate& A, const FEvictCandidate& B) noexcept
            {
                return A.LastUseSeq < B.LastUseSeq;
            });

        Retired.reserve(Candidates.size());
        FreeSlots.reserve(FreeSlots.size() + Candidates.size());
        std::size_t Evicted = 0;
        for (const FEvictCandidate& Cand : Candidates)
        {
            if (TargetBytes > 0u && CurrentBytes <= TargetBytes)
            {
                break;
            }
            Retired.push_back(EvictLocked(Cand.SlotIdx));

            CurrentBytes = (CurrentBytes >= Cand.Bytes) ? (CurrentBytes - Cand.Bytes) : 0u;
            ++Evicted;
        }

        if (Evicted > 0u)
        {
            TotalAssetsEvicted.fetch_add(Evicted, std::memory_order_relaxed);
        }
        return Evicted;
    }

    Maho::FAssetStreamingStats GetStats() const override
    {
        Maho::FAssetStreamingStats S{};
        {
            std::lock_guard Lock(Mutex);
            S.RegisteredAssets = RegistryByGuid.size();
            for (const FSlot& Slot : Slots)
            {
                if (Slot.bInUse && Slot.State == Maho::EAssetLoadState::Ready && Slot.Asset)
                {
                    ++S.ResidentAssets;
                    S.ResidentMemoryBytes += Slot.Asset->GetMemoryFootprintBytes();
                }
            }
            S.PendingCompletions = PendingAssetCompletions.size() + PendingChunkCompletions.size()
                + CompletedAssetMailbox.Size() + CompletedChunkMailbox.Size();
        }
        S.InFlightAssetLoads     = InFlightAssetIO.load(std::memory_order_acquire);
        S.InFlightChunkLoads     = InFlightChunkIO.load(std::memory_order_acquire);
        S.MemoryBudgetBytes      = MemoryBudgetBytes.load(std::memory_order_acquire);
        S.TotalAssetsLoaded      = TotalAssetsLoaded.load(std::memory_order_relaxed);
        S.TotalAssetsFailed      = TotalAssetsFailed.load(std::memory_order_relaxed);
        S.TotalAssetsEvicted     = TotalAssetsEvicted.load(std::memory_order_relaxed);
        S.TotalChunksStreamed    = TotalChunksStreamed.load(std::memory_order_relaxed);
        S.TotalBytesReadFromVFS  = TotalBytesReadFromVFS.load(std::memory_order_relaxed);
        S.TotalBytesDecompressed = TotalBytesDecompressed.load(std::memory_order_relaxed);
        return S;
    }

    bool IsAsyncIOActive() const noexcept override { return bHasAsyncIO; }

    void EnumerateLoadedSlots(std::vector<Maho::FAssetSlotInspectInfo>& OutSlots) const override
    {
        std::lock_guard Lock(Mutex);
        OutSlots.clear();
        for (std::size_t I = 0; I < Slots.size(); ++I)
        {
            const FSlot& Slot = Slots[I];
            if (!Slot.bInUse) { continue; }
            Maho::FAssetSlotInspectInfo Info{};
            Info.Handle      = Maho::FAssetHandle{ static_cast<std::uint32_t>(I), Slot.Generation };
            Info.Guid        = Slot.Guid;
            Info.VirtualPath = Slot.VirtualPath;
            Info.AssetType   = Slot.AssetType;
            Info.State       = Slot.State;
            Info.RefCount    = Slot.RefCount + Slot.DependencyRefs;
            Info.LoadGen     = Slot.LoadGen;
            Info.LastUseSeq  = Slot.LastUseSeq;
            Info.LastError   = Slot.Error;
            if (Slot.Asset)
            {
                Info.MemoryFootprintBytes = Slot.Asset->GetMemoryFootprintBytes();
                Info.ResidentChunkCount   = static_cast<std::uint32_t>(Slot.Asset->GetResidentChunks().size());
            }
            OutSlots.push_back(std::move(Info));
        }
    }

private:
    struct FDependency
    {
        Maho::FAssetGuid Guid{};
        Maho::FAssetHandle Pin{};
    };

    struct FSlot
    {
        std::uint32_t                            Generation = 0;
        bool                                     bInUse     = false;
        Maho::FAssetGuid                         Guid{};
        std::string                              VirtualPath;
        Maho::EAssetType                         AssetType  = Maho::EAssetType::Unknown;
        // Only caller references can hold outgoing direct dependencies.
        // Incoming dependency pins keep this slot resident, never its children.
        std::uint32_t                            RefCount   = 0;
        std::uint32_t                            DependencyRefs = 0;
        std::uint64_t                            LastUseSeq = 0;
        std::uint64_t                            LoadGen    = 0;
        Maho::EAssetLoadState                    State      = Maho::EAssetLoadState::Unloaded;
        std::shared_ptr<Maho::IAssetObject>      Asset;
        std::string                              Error;
        std::vector<Maho::FAssetLoadCallback>    PendingCallbacks;
        std::vector<FDependency>                 Dependencies;
    };

    static bool CanEvict(const FSlot& Slot) noexcept
    {
        return Slot.bInUse && !Slot.RefCount && !Slot.DependencyRefs
            && Slot.State != Maho::EAssetLoadState::Queued && Slot.State != Maho::EAssetLoadState::Loading;
    }

    // Caller holds Mutex, has checked CanEvict and releases the object after unlocking.
    std::shared_ptr<Maho::IAssetObject> EvictLocked(std::uint32_t Index)
    {
        auto& Slot = Slots[Index];
        FreeSlots.push_back(Index);
        GuidToSlot.erase(Slot.Guid);
        Slot.bInUse = false;
        Slot.Guid = {};
        Slot.VirtualPath.clear();
        Slot.Dependencies = std::vector<FDependency>{};
        Slot.Error.clear();
        Slot.State = Maho::EAssetLoadState::Unloaded;
        return std::move(Slot.Asset);
    }

    struct FPendingRead
    {
        Maho::FAssetHandle Handle{};
        Maho::FAssetRecord Record;
        std::uint64_t LoadGen = 0;
        std::shared_ptr<Maho::IAssetFactory> Factory;
    };

    // A new read is needed only on a miss or retry. Callers attach either
    // a handle reference or a dependency pin before releasing Mutex.
    Maho::FAssetHandle PrepareReadLocked(const Maho::FAssetRecord& Record, FPendingRead& Read)
    {
        std::uint32_t Index;
        if (const auto It = GuidToSlot.find(Record.Guid); It != GuidToSlot.end())
        {
            Index = It->second;
            FSlot& Slot = Slots[Index];
            Slot.LastUseSeq = ++AccessSeq;
            if (Slot.State == Maho::EAssetLoadState::Ready || Slot.State == Maho::EAssetLoadState::Queued
                || Slot.State == Maho::EAssetLoadState::Loading)
            {
                return { Index, Slot.Generation };
            }
        }
        else
        {
            if (FreeSlots.empty())
            {
                Index = static_cast<std::uint32_t>(Slots.size());
                Slots.emplace_back();
            }
            else
            {
                Index = FreeSlots.back();
                FreeSlots.pop_back();
            }
            FSlot& Slot = Slots[Index];
            if (++Slot.Generation == 0u) { ++Slot.Generation; }
            Slot.bInUse = true;
            Slot.Guid = Record.Guid;
            Slot.LastUseSeq = ++AccessSeq;
            GuidToSlot.emplace(Record.Guid, Index);
        }
        FSlot& Slot = Slots[Index];
        Slot.VirtualPath = Record.VirtualPath;
        Slot.AssetType = Record.AssetType;
        Slot.State = Maho::EAssetLoadState::Queued;
        Slot.LoadGen = ++NextLoadGen;
        Slot.Error.clear();
        // Preserve the exact manifest of this load across re-registration
        // and warm hits, without calling a custom asset under Mutex.
        Slot.Dependencies.clear();
        if (!Record.Dependencies.empty())
        {
            std::unordered_set<Maho::FAssetGuid, Maho::FAssetGuidHasher> Seen;
            Seen.reserve(Record.Dependencies.size());
            for (const auto Guid : Record.Dependencies)
            {
                if (Guid.IsValid() && Guid != Record.Guid && Seen.insert(Guid).second)
                {
                    Slot.Dependencies.push_back({ Guid, {} });
                }
            }
        }
        Read.Handle = { Index, Slot.Generation };
        Read.Record = Record;
        Read.LoadGen = Slot.LoadGen;
        if (const auto It = Factories.find(Record.AssetType); It != Factories.end()) { Read.Factory = It->second; }
        return Read.Handle;
    }

    void PinDependenciesLocked(Maho::FAssetHandle Owner, std::vector<FPendingRead>& Reads)
    {
        const auto Count = Slots[Owner.Index].Dependencies.size();
        for (std::size_t I = 0; I < Count; ++I)
        {
            // PrepareReadLocked may grow Slots, so do not retain slot references.
            const auto Dep = Slots[Owner.Index].Dependencies[I];
            if (Dep.Pin.IsValid() && Slots[Dep.Pin.Index].State != Maho::EAssetLoadState::Failed) { continue; }
            const auto It = RegistryByGuid.find(Dep.Guid);
            if (It == RegistryByGuid.end()) { continue; }
            // A failed child can be retried without taking another reference.
            FPendingRead Read;
            const auto Child = PrepareReadLocked(It->second, Read);
            if (!Dep.Pin.IsValid())
            {
                Slots[Owner.Index].Dependencies[I].Pin = Child;
                ++Slots[Child.Index].DependencyRefs;
            }
            if (Read.Handle.IsValid()) { Reads.push_back(std::move(Read)); }
        }
    }

    void UnpinDependenciesLocked(FSlot& Owner)
    {
        for (auto& Dep : Owner.Dependencies)
        {
            if (!Dep.Pin.IsValid()) { continue; }
            auto& Child = Slots[Dep.Pin.Index];
            --Child.DependencyRefs;
            Child.LastUseSeq = ++AccessSeq;
            Dep.Pin = {};
        }
    }

    struct FAssetIOCompletion
    {
        Maho::FAssetHandle                   Handle{};
        Maho::FAssetGuid                     Guid{};
        std::uint64_t                        LoadGen        = 0;
        bool                                 bAlreadyReady  = false;
        bool                                 bSucceeded     = false;
        std::shared_ptr<Maho::IAssetObject>  Asset;
        std::shared_ptr<Maho::IAssetFactory> Factory;
        std::string                          Error;
        Maho::FAssetLoadCallback             DirectCallback;
    };

    struct FChunkIOCompletion
    {
        Maho::FAssetChunkRequestId RequestId{};
        Maho::FAssetHandle         Handle{};
        Maho::FAssetGuid           Guid{};
        Maho::EAssetChunkKind      Kind             = Maho::EAssetChunkKind::Metadata;
        std::uint16_t              LevelIndex       = 0;
        bool                       bSucceeded       = false;
        bool                       bAlreadyResident = false;
        Maho::FAssetChunkData      Chunk;
        std::string                Error;
    };

    void DispatchAssetIO(Maho::FAssetHandle Handle,
        Maho::FAssetRecord Record,
        std::uint64_t LoadGen,
        Maho::FAssetLoadOptions Options,
        std::shared_ptr<Maho::IAssetFactory> Factory)
    {
        auto Work = [this, Handle, Record = std::move(Record), LoadGen, Options, Factory = std::move(Factory)]() mutable
        {
            {
                std::lock_guard Lock(Mutex);
                if (Handle.Index < Slots.size())
                {
                    FSlot& Slot = Slots[Handle.Index];
                    if (Slot.bInUse && Slot.Generation == Handle.Generation && Slot.LoadGen == LoadGen)
                    {
                        Slot.State = Maho::EAssetLoadState::Loading;
                    }
                    else
                    {
                        return; // Cancelled before IO even started.
                    }
                }
            }

            FAssetIOCompletion Done{};
            Done.Handle  = Handle;
            Done.Guid    = Record.Guid;
            Done.LoadGen = LoadGen;
            Done.Factory = Factory;

            if (bStopping.load(std::memory_order_acquire) || Services == nullptr)
            {
                Done.bSucceeded = false;
                Done.Error      = "asset service stopping";
            }
            else if (auto VfsLease = Services->Acquire<Maho::IVirtualFileSystem>())
            {
                Maho::FAssetHeader Header{};
                std::uint64_t FileSize  = 0;
                std::uint64_t BytesRead = 0;
                if (!ReadAssetHeaderFromVFS(*VfsLease, Record.VirtualPath, Header, FileSize, BytesRead, Done.Error))
                {
                    Done.bSucceeded = false;
                }
                else if (Header.Guid != Record.Guid || Header.AssetType != Record.AssetType
                    || (Record.ChunkCount && (Header.Dependencies != Record.Dependencies
                        || Header.TypeTag != Record.TypeTag || Header.SchemaVersion != Record.SchemaVersion
                        || Header.TargetPlatform != Record.TargetPlatform || Header.SourceHash64 != Record.SourceHash64
                        || Header.Chunks.size() != Record.ChunkCount || FileSize != Record.FileSizeBytes)))
                {
                    // A path may have been remounted or recooked since its header was scanned.
                    Done.Error = "asset identity or dependencies changed since registration, rescan required";
                    Done.bSucceeded = false;
                }
                else
                {
                    TotalBytesReadFromVFS.fetch_add(BytesRead, std::memory_order_relaxed);
                    std::vector<Maho::FAssetChunkData> DecodedChunks;
                    bool bAllChunksOk = true;
                    for (const Maho::FAssetChunkDesc& Desc : Header.Chunks)
                    {
                        if (!ShouldIncludeInInitialLoad(Header, Desc, Options.bLoadAllChunks))
                        {
                            continue;
                        }
                        Maho::FAssetChunkData Chunk{};
                        std::uint64_t ChunkRead = 0;
                        std::uint64_t ChunkDec  = 0;
                        if (!ReadAndDecodeSingleChunk(*VfsLease, Record.VirtualPath, Desc,
                                Chunk, ChunkRead, ChunkDec, Done.Error))
                        {
                            bAllChunksOk = false;
                            break;
                        }
                        TotalBytesReadFromVFS.fetch_add(ChunkRead, std::memory_order_relaxed);
                        TotalBytesDecompressed.fetch_add(ChunkDec, std::memory_order_relaxed);
                        TotalChunksStreamed.fetch_add(1u, std::memory_order_relaxed);
                        DecodedChunks.push_back(std::move(Chunk));
                    }

                    if (bAllChunksOk)
                    {
                        try
                        {
                            if (Factory)
                            {
                                Done.Asset = Factory->DecodeOnIOThread(Header, std::move(DecodedChunks), Done.Error);
                                if (Done.Asset && (Done.Asset->GetGuid() != Record.Guid
                                    || Done.Asset->GetAssetType() != Record.AssetType
                                    || Done.Asset->GetHeader().Guid != Record.Guid
                                    || Done.Asset->GetHeader().AssetType != Record.AssetType))
                                {
                                    Done.Asset.reset();
                                    Done.Error = "factory returned an asset with a different identity";
                                }
                            }
                            else
                            {
                                Done.Asset = std::make_shared<FGenericAssetObject>(
                                    std::move(Header), std::move(DecodedChunks));
                            }
                            Done.bSucceeded = static_cast<bool>(Done.Asset);
                            if (!Done.bSucceeded && Done.Error.empty())
                            {
                                Done.Error = "factory DecodeOnIOThread returned null";
                            }
                        }
                        catch (...)
                        {
                            Done.bSucceeded = false;
                            Done.Error      = "exception in DecodeOnIOThread";
                        }
                    }
                }
            }
            else
            {
                Done.bSucceeded = false;
                Done.Error      = "VFS service unavailable";
            }

            CompletedAssetMailbox.Push(std::move(Done));
        };

        if (bHasAsyncIO)
        {
            InFlightAssetIO.fetch_add(1u, std::memory_order_acq_rel);
            const bool bPosted = IOServer.TryPost([this, Fn = std::move(Work)]() mutable
            {
                struct FGuard
                {
                    std::atomic<std::size_t>& C;
                    ~FGuard() { C.fetch_sub(1u, std::memory_order_acq_rel); }
                } G{ InFlightAssetIO };
                Fn();
            });
            if (!bPosted)
            {
                InFlightAssetIO.fetch_sub(1u, std::memory_order_acq_rel);
                FAssetIOCompletion Failed{};
                Failed.Handle     = Handle;
                Failed.Guid       = Record.Guid;
                Failed.LoadGen    = LoadGen;
                Failed.bSucceeded = false;
                Failed.Error      = "AssetIO server rejected task";
                CompletedAssetMailbox.Push(std::move(Failed));
            }
        }
        else
        {
            Work();
        }
    }

    void FinalizeAssetCompletion(FAssetIOCompletion&& Done)
    {
        // A cache hit is also delivered through the mailbox. Reject stale work before
        // invoking consumer or factory code, then revalidate after external finalization.
        {
            std::lock_guard Lock(Mutex);
            if (Done.Handle.Index >= Slots.size()) { return; }
            const FSlot& Slot = Slots[Done.Handle.Index];
            if (!Slot.bInUse || Slot.Generation != Done.Handle.Generation
                || Slot.LoadGen != Done.LoadGen) { return; }
        }

        if (Done.bAlreadyReady)
        {
            if (Done.DirectCallback)
            {
                Maho::FAssetLoadCompletion Comp{};
                Comp.Handle = Done.Handle;
                Comp.Guid   = Done.Guid;
                Comp.State  = Maho::EAssetLoadState::Ready;
                Comp.Asset  = Done.Asset;
                Done.DirectCallback(Comp);
            }
            return;
        }

        // Main-thread factory finalization (outside Mutex).
        if (Done.bSucceeded && Done.Asset && Done.Factory)
        {
            try
            {
                if (!Done.Factory->FinalizeOnMainThread(*Done.Asset, Done.Error))
                {
                    Done.bSucceeded = false;
                    Done.Asset.reset();
                }
            }
            catch (...)
            {
                Done.bSucceeded = false;
                Done.Asset.reset();
                Done.Error = "exception in FinalizeOnMainThread";
            }
        }

        std::vector<Maho::FAssetLoadCallback> Callbacks;
        Maho::FAssetLoadCompletion Comp{};
        Comp.Handle = Done.Handle;
        Comp.Guid   = Done.Guid;

        {
            std::lock_guard Lock(Mutex);
            if (Done.Handle.Index >= Slots.size()) { return; }
            FSlot& Slot = Slots[Done.Handle.Index];
            if (!Slot.bInUse || Slot.Generation != Done.Handle.Generation
                || Slot.LoadGen != Done.LoadGen)
            {
                return; // Stale completion from a cancelled or evicted load.
            }

            if (Done.bSucceeded && Done.Asset)
            {
                Slot.Asset = Done.Asset;
                Slot.State = Maho::EAssetLoadState::Ready;
                Slot.Error.clear();
                Slot.LastUseSeq = ++AccessSeq;
                TotalAssetsLoaded.fetch_add(1u, std::memory_order_relaxed);
            }
            else
            {
                Slot.Asset.reset();
                Slot.State = Maho::EAssetLoadState::Failed;
                UnpinDependenciesLocked(Slot);
                Slot.Error = Done.Error;
                TotalAssetsFailed.fetch_add(1u, std::memory_order_relaxed);
            }

            Comp.State = Slot.State;
            Comp.Asset = Slot.Asset;
            Comp.Error = Slot.Error;
            Callbacks.swap(Slot.PendingCallbacks);
        }

        for (auto& Cb : Callbacks)
        {
            // A previous subscriber may synchronously evict the object and reuse the slot.
            if (!IsCurrentSlot(Done.Handle)) { break; }
            if (Cb) { Cb(Comp); }
        }
    }

    bool IsCurrentSlot(Maho::FAssetHandle Handle) const
    {
        std::lock_guard Lock(Mutex);
        return Handle.Index < Slots.size() && Slots[Handle.Index].bInUse
            && Slots[Handle.Index].Generation == Handle.Generation;
    }

    void FinalizeChunkCompletion(FChunkIOCompletion&& Done)
    {
        Maho::FAssetChunkCallback Callback;
        std::shared_ptr<Maho::IAssetObject> AssetObj;
        std::shared_ptr<Maho::IAssetFactory> Factory;

        {
            std::lock_guard Lock(Mutex);
            if (const auto It = PendingChunkCallbacks.find(Done.RequestId.Value);
                It != PendingChunkCallbacks.end())
            {
                Callback = std::move(It->second);
                PendingChunkCallbacks.erase(It);
            }

            if (Done.Handle.Index < Slots.size())
            {
                FSlot& Slot = Slots[Done.Handle.Index];
                if (Slot.bInUse && Slot.Generation == Done.Handle.Generation
                    && Slot.State == Maho::EAssetLoadState::Ready && Slot.Asset)
                {
                    Slot.LastUseSeq = ++AccessSeq;
                    AssetObj        = Slot.Asset;
                    if (Done.bSucceeded && !Done.bAlreadyResident)
                    {
                        if (auto* Generic = dynamic_cast<FGenericAssetObject*>(Slot.Asset.get()))
                        {
                            Maho::FAssetChunkData Copy = Done.Chunk;
                            Generic->UpsertChunk(std::move(Copy));
                        }
                    }
                    if (const auto Fit = Factories.find(Slot.AssetType); Fit != Factories.end())
                    {
                        Factory = Fit->second;
                    }
                }
            }
        }

        // Callback ownership has been drained even if the old slot was recycled.
        if (!AssetObj) { return; }
        if (Done.bSucceeded && Factory)
        {
            try
            {
                Factory->OnChunkStreamedOnMainThread(*AssetObj, Done.Chunk);
            }
            catch (...) {}
        }

        if (Callback && IsCurrentSlot(Done.Handle))
        {
            Maho::FAssetChunkCompletion Comp{};
            Comp.RequestId  = Done.RequestId;
            Comp.Handle     = Done.Handle;
            Comp.Guid       = Done.Guid;
            Comp.Kind       = Done.Kind;
            Comp.LevelIndex = Done.LevelIndex;
            Comp.bSucceeded = Done.bSucceeded;
            Comp.Chunk      = std::move(Done.Chunk);
            Comp.Error      = std::move(Done.Error);
            Callback(Comp);
        }
    }

    Maho::FServiceRegistry* Services = nullptr;

    std::atomic<bool>        bStopping{ false };
    std::atomic<std::size_t> ActiveCalls{ 0 };
    std::atomic<std::size_t> InFlightAssetIO{ 0 };
    std::atomic<std::size_t> InFlightChunkIO{ 0 };
    bool                     bHasAsyncIO = false;

    Maho::FThreadedServer              IOServer;
    Maho::TMailbox<FAssetIOCompletion> CompletedAssetMailbox;
    Maho::TMailbox<FChunkIOCompletion> CompletedChunkMailbox;

    mutable std::mutex Mutex;
    std::unordered_map<Maho::FAssetGuid, Maho::FAssetRecord, Maho::FAssetGuidHasher> RegistryByGuid;
    std::unordered_map<std::string, Maho::FAssetGuid>                                 PathToGuid;
    std::unordered_map<Maho::EAssetType, std::shared_ptr<Maho::IAssetFactory>>        Factories;

    std::vector<FSlot>                                                          Slots;
    std::unordered_map<Maho::FAssetGuid, std::uint32_t, Maho::FAssetGuidHasher> GuidToSlot;
    std::vector<std::uint32_t>                                                  FreeSlots;

    bool bChunkTurn = false;
    std::deque<FAssetIOCompletion>                                              PendingAssetCompletions;
    std::deque<FChunkIOCompletion>                                              PendingChunkCompletions;
    std::unordered_map<std::uint64_t, Maho::FAssetChunkCallback>                PendingChunkCallbacks;

    std::uint64_t AccessSeq       = 0;
    std::uint64_t NextLoadGen     = 0;
    std::uint64_t NextChunkReqId  = 0;

    std::atomic<std::uint64_t> MemoryBudgetBytes{ 0 };
    std::atomic<std::uint64_t> TotalAssetsLoaded{ 0 };
    std::atomic<std::uint64_t> TotalAssetsFailed{ 0 };
    std::atomic<std::uint64_t> TotalAssetsEvicted{ 0 };
    std::atomic<std::uint64_t> TotalChunksStreamed{ 0 };
    std::atomic<std::uint64_t> TotalBytesReadFromVFS{ 0 };
    std::atomic<std::uint64_t> TotalBytesDecompressed{ 0 };
};

class FAssetModule final : public Maho::IModule
{
public:
    bool Startup(Maho::FModuleContext& Context) override
    {
        Services = &Context.Services;
        Service  = std::make_unique<FAssetService>(Services);
        if (!Service->Initialize())
        {
            Service.reset();
            return false;
        }
        if (!Services->Register<Maho::IAssetService>(Service.get()))
        {
            Service->Shutdown();
            Service.reset();
            return false;
        }
        bRegistered = true;
        return true;
    }

    void RequestStop(Maho::FModuleContext&) noexcept override
    {
        if (Service)
        {
            Service->BeginStop();
        }
    }

    Maho::EModuleStopStatus PollStop(Maho::FModuleContext&) noexcept override
    {
        if (!Service) { return Maho::EModuleStopStatus::Ready; }
        return Service->PollStopReady()
            ? Maho::EModuleStopStatus::Ready
            : Maho::EModuleStopStatus::Pending;
    }

    void Shutdown(Maho::FModuleContext&) noexcept override
    {
        if (bRegistered && Services && Service)
        {
            (void)Services->Unregister<Maho::IAssetService>(Service.get());
            bRegistered = false;
        }
        if (Service)
        {
            Service->Shutdown();
            Service.reset();
        }
        Services = nullptr;
    }

private:
    Maho::FServiceRegistry*        Services = nullptr;
    std::unique_ptr<FAssetService> Service;
    bool                           bRegistered = false;
};

constexpr const char* KAssetDependencies[] = { "VFS", nullptr };

} // namespace

MAHO_IMPLEMENT_MODULE(FAssetModule, MAHO_LOGICAL_MODULE_NAME, KAssetDependencies)
