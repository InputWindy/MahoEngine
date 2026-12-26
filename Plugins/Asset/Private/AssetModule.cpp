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
#include <Core/Module/Module.h>
#include <Log/ILog.h>
#include <Runtime/Async/Async.h>
#include <Runtime/Async/EventChannel.h>
#include <Runtime/Async/ThreadedServer.h>
#include <VFS/IVFS.h>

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

/// @brief Built-in generic decoded asset storing the parsed header and all resident chunks.
class FGenericAssetObject final : public Maho::IAssetObject
{
public:
    FGenericAssetObject(Maho::FAssetHeader InHeader, std::vector<Maho::FAssetChunkData>&& InChunks)
        : Header(std::move(InHeader))
        , Chunks(std::move(InChunks))
    {
        RecalculateFootprint();
    }

    [[nodiscard]] Maho::FAssetGuid GetGuid() const noexcept override { return Header.Guid; }
    [[nodiscard]] Maho::EAssetType GetAssetType() const noexcept override { return Header.AssetType; }
    [[nodiscard]] std::uint64_t    GetMemoryFootprintBytes() const noexcept override { return MemoryBytes; }
    [[nodiscard]] const Maho::FAssetHeader& GetHeader() const noexcept override { return Header; }

    [[nodiscard]] const Maho::FAssetChunkData* FindChunk(Maho::EAssetChunkKind Kind,
        std::uint16_t LevelIndex) const noexcept override
    {
        for (const Maho::FAssetChunkData& C : Chunks)
        {
            if (C.Kind == Kind && C.LevelIndex == LevelIndex)
            {
                return &C;
            }
        }
        return nullptr;
    }

    [[nodiscard]] std::span<const Maho::FAssetChunkData> GetResidentChunks() const noexcept override
    {
        return Chunks;
    }

    void UpsertChunk(Maho::FAssetChunkData&& NewChunk)
    {
        for (Maho::FAssetChunkData& C : Chunks)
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
        std::uint64_t Bytes = sizeof(FGenericAssetObject)
            + Header.VirtualPath.size() + Header.TypeTag.size()
            + Header.Dependencies.size() * sizeof(Maho::FAssetGuid)
            + Header.Chunks.size() * sizeof(Maho::FAssetChunkDesc);
        for (const Maho::FAssetChunkData& C : Chunks)
        {
            Bytes += sizeof(Maho::FAssetChunkData) + C.Bytes.size();
        }
        MemoryBytes = Bytes;
    }

    Maho::FAssetHeader                 Header;
    std::vector<Maho::FAssetChunkData> Chunks;
    std::uint64_t                      MemoryBytes = 0;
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
        const bool bAlreadyStopping = bStopping.exchange(true, std::memory_order_acq_rel);
        if (bAlreadyStopping) { return; }

        // Clear waiting callbacks under lock so no external closures survive module stop.
        try
        {
            std::lock_guard Lock(Mutex);
            for (auto& Slot : Slots)
            {
                Slot.PendingCallbacks.clear();
            }
            PendingChunkCallbacks.clear();
            Factories.clear();
        }
        catch (...) {}
    }

    [[nodiscard]] bool PollStopReady() noexcept
    {
        if (InFlightAssetIO.load(std::memory_order_acquire) != 0u) { return false; }
        if (InFlightChunkIO.load(std::memory_order_acquire) != 0u) { return false; }
        if (bHasAsyncIO && !IOServer.IsIdle()) { return false; }

        // Destroy any remaining queued callbacks, factories, or captures before reporting Ready (R0-3).
        try
        {
            CompletedAssetMailbox.Clear();
            CompletedChunkMailbox.Clear();
            std::lock_guard Lock(Mutex);
            PendingAssetCompletions.clear();
            PendingChunkCompletions.clear();
            PendingChunkCallbacks.clear();
            Factories.clear();
            for (auto& Slot : Slots)
            {
                Slot.PendingCallbacks.clear();
            }
        }
        catch (...) {}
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
            CompletedAssetMailbox.Clear();
            CompletedChunkMailbox.Clear();
            std::lock_guard Lock(Mutex);
            PendingAssetCompletions.clear();
            PendingChunkCompletions.clear();
            PendingChunkCallbacks.clear();
            Factories.clear();
            Slots.clear();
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
        if (bStopping.load(std::memory_order_acquire) || !Record.Guid.IsValid() || Record.VirtualPath.empty())
        {
            return false;
        }
        std::lock_guard Lock(Mutex);
        const auto OldIt = RegistryByGuid.find(Record.Guid);
        if (OldIt != RegistryByGuid.end() && OldIt->second.VirtualPath != Record.VirtualPath)
        {
            PathToGuid.erase(OldIt->second.VirtualPath);
        }
        RegistryByGuid[Record.Guid]     = Record;
        PathToGuid[Record.VirtualPath]  = Record.Guid;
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
        std::lock_guard Lock(Mutex);
        const auto Pit = PathToGuid.find(std::string(VirtualPath));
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
        Factories[Type] = std::move(Factory);
        return true;
    }

    void UnregisterFactory(Maho::EAssetType Type) override
    {
        std::lock_guard Lock(Mutex);
        Factories.erase(Type);
    }

    // ── 3. Async / Sync Loading ──────────────────────────────────────────────────────────────

    Maho::FAssetHandle LoadAsync(const Maho::FAssetGuid& Guid,
        const Maho::FAssetLoadOptions& Options,
        Maho::FAssetLoadCallback OnComplete) override
    {
        if (bStopping.load(std::memory_order_acquire) || !Guid.IsValid())
        {
            return {};
        }

        Maho::FAssetRecord Record{};
        Maho::FAssetHandle Handle{};
        std::uint64_t      LoadGen = 0;
        bool               bNeedDispatchIO = false;
        bool               bAlreadyReady   = false;
        std::shared_ptr<Maho::IAssetObject> ExistingAsset;
        std::shared_ptr<Maho::IAssetFactory> Factory;
        std::vector<Maho::FAssetGuid> DepsToLoad;

        {
            std::lock_guard Lock(Mutex);
            const auto RecIt = RegistryByGuid.find(Guid);
            if (RecIt == RegistryByGuid.end())
            {
                return {};
            }
            Record = RecIt->second;

            if (const auto Fit = Factories.find(Record.AssetType); Fit != Factories.end())
            {
                Factory = Fit->second;
            }

            std::uint32_t SlotIdx = 0;
            const auto ExistingIt = GuidToSlot.find(Guid);
            if (ExistingIt != GuidToSlot.end())
            {
                SlotIdx = ExistingIt->second;
                FSlot& Slot = Slots[SlotIdx];
                Slot.RefCount += 1u;
                Slot.LastUseSeq = ++AccessSeq;
                Handle = { SlotIdx, Slot.Generation };

                if (Slot.State == Maho::EAssetLoadState::Ready && Slot.Asset)
                {
                    LoadGen = Slot.LoadGen;
                    bAlreadyReady = true;
                    ExistingAsset = Slot.Asset;
                }
                else if (Slot.State == Maho::EAssetLoadState::Queued
                    || Slot.State == Maho::EAssetLoadState::Loading)
                {
                    if (OnComplete)
                    {
                        Slot.PendingCallbacks.push_back(std::move(OnComplete));
                    }
                }
                else
                {
                    // Previously failed or cancelled; retry with a new LoadGen.
                    Slot.State   = Maho::EAssetLoadState::Queued;
                    Slot.LoadGen = ++NextLoadGen;
                    Slot.Error.clear();
                    LoadGen = Slot.LoadGen;
                    if (OnComplete)
                    {
                        Slot.PendingCallbacks.push_back(std::move(OnComplete));
                    }
                    bNeedDispatchIO = true;
                }
            }
            else
            {
                if (!FreeSlots.empty())
                {
                    SlotIdx = FreeSlots.back();
                    FreeSlots.pop_back();
                }
                else
                {
                    SlotIdx = static_cast<std::uint32_t>(Slots.size());
                    Slots.emplace_back();
                }

                FSlot& Slot = Slots[SlotIdx];
                Slot.Generation  = (Slot.Generation == 0u) ? 1u : (Slot.Generation + 1u);
                if (Slot.Generation == 0u) { Slot.Generation = 1u; }
                Slot.bInUse      = true;
                Slot.Guid        = Guid;
                Slot.VirtualPath = Record.VirtualPath;
                Slot.AssetType   = Record.AssetType;
                Slot.RefCount    = 1u;
                Slot.LastUseSeq  = ++AccessSeq;
                Slot.State       = Maho::EAssetLoadState::Queued;
                Slot.LoadGen     = ++NextLoadGen;
                Slot.Asset.reset();
                Slot.Error.clear();
                Slot.PendingCallbacks.clear();
                if (OnComplete)
                {
                    Slot.PendingCallbacks.push_back(std::move(OnComplete));
                }

                GuidToSlot[Guid] = SlotIdx;
                Handle           = { SlotIdx, Slot.Generation };
                LoadGen          = Slot.LoadGen;
                bNeedDispatchIO  = true;
            }

            if (Options.bLoadDependencies && bNeedDispatchIO)
            {
                DepsToLoad = Record.Dependencies;
            }
        }

        // Enqueue dependency loads recursively (without holding Mutex).
        for (const Maho::FAssetGuid& DepGuid : DepsToLoad)
        {
            if (DepGuid.IsValid() && DepGuid != Guid)
            {
                Maho::FAssetLoadOptions DepOpts = Options;
                DepOpts.bLoadDependencies = false; // prevent cycles; 1-hop eager prefetch
                const Maho::FAssetHandle DepHandle = LoadAsync(DepGuid, DepOpts, {});
                if (DepHandle.IsValid())
                {
                    std::lock_guard Lock(Mutex);
                    if (Handle.Index < Slots.size() && Slots[Handle.Index].Generation == Handle.Generation)
                    {
                        Slots[Handle.Index].HeldDependencies.push_back(DepHandle);
                    }
                }
            }
        }

        if (bAlreadyReady)
        {
            if (OnComplete)
            {
                FAssetIOCompletion Immediate{};
                Immediate.Handle        = Handle;
                Immediate.Guid          = Guid;
                Immediate.LoadGen       = LoadGen;
                Immediate.bAlreadyReady = true;
                Immediate.bSucceeded    = true;
                Immediate.Asset         = std::move(ExistingAsset);
                Immediate.DirectCallback = std::move(OnComplete);
                CompletedAssetMailbox.Push(std::move(Immediate));
            }
            return Handle;
        }

        if (bNeedDispatchIO)
        {
            DispatchAssetIO(Handle, Record, LoadGen, Options, std::move(Factory));
        }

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
                        (void)RegisterAssetRecord(Rec);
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
        if (bStopping.load(std::memory_order_acquire) || !Handle.IsValid())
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
            if (Slot.RefCount != 1u) { return false; }
            if (Slot.State != Maho::EAssetLoadState::Queued && Slot.State != Maho::EAssetLoadState::Loading)
            {
                return false;
            }
            // Bump LoadGen so any in-flight IO completion is dropped cleanly as stale.
            Slot.LoadGen = ++NextLoadGen;
            Slot.State   = Maho::EAssetLoadState::Cancelled;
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
        std::vector<Maho::FAssetHandle> DepsToRelease;
        {
            std::lock_guard Lock(Mutex);
            if (Handle.Index >= Slots.size()) { return false; }
            FSlot& Slot = Slots[Handle.Index];
            if (!Slot.bInUse || Slot.Generation != Handle.Generation || Slot.RefCount == 0u)
            {
                return false;
            }
            Slot.RefCount -= 1u;
            Slot.LastUseSeq = ++AccessSeq;
            if (Slot.RefCount == 0u)
            {
                DepsToRelease.swap(Slot.HeldDependencies);
            }
        }
        for (const Maho::FAssetHandle& Dep : DepsToRelease)
        {
            (void)Release(Dep);
        }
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
        if (bStopping.load(std::memory_order_acquire)) { return 0; }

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
            {
                std::lock_guard Lock(Mutex);
                if (!PendingAssetCompletions.empty())
                {
                    AssetDone = std::move(PendingAssetCompletions.front());
                    PendingAssetCompletions.pop_front();
                }
            }
            if (!AssetDone.has_value()) { break; }
            FinalizeAssetCompletion(std::move(*AssetDone));
            ++Processed;
        }

        while (!bBounded || Processed < MaxCompletions)
        {
            std::optional<FChunkIOCompletion> ChunkDone;
            {
                std::lock_guard Lock(Mutex);
                if (!PendingChunkCompletions.empty())
                {
                    ChunkDone = std::move(PendingChunkCompletions.front());
                    PendingChunkCompletions.pop_front();
                }
            }
            if (!ChunkDone.has_value()) { break; }
            FinalizeChunkCompletion(std::move(*ChunkDone));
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
            if (S.RefCount == 0u
                && S.State != Maho::EAssetLoadState::Queued
                && S.State != Maho::EAssetLoadState::Loading)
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
            FSlot& S = Slots[Cand.SlotIdx];
            GuidToSlot.erase(S.Guid);
            S.bInUse = false;
            S.Guid   = {};
            S.VirtualPath.clear();
            Retired.push_back(std::move(S.Asset));
            S.Error.clear();
            S.PendingCallbacks.clear();
            S.State = Maho::EAssetLoadState::Unloaded;
            FreeSlots.push_back(Cand.SlotIdx);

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
            S.PendingCompletions = PendingAssetCompletions.size() + PendingChunkCompletions.size();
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
            Info.RefCount    = Slot.RefCount;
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
    struct FSlot
    {
        std::uint32_t                            Generation = 0;
        bool                                     bInUse     = false;
        Maho::FAssetGuid                         Guid{};
        std::string                              VirtualPath;
        Maho::EAssetType                         AssetType  = Maho::EAssetType::Unknown;
        std::uint32_t                            RefCount   = 0;
        std::uint64_t                            LastUseSeq = 0;
        std::uint64_t                            LoadGen    = 0;
        Maho::EAssetLoadState                    State      = Maho::EAssetLoadState::Unloaded;
        std::shared_ptr<Maho::IAssetObject>      Asset;
        std::string                              Error;
        std::vector<Maho::FAssetLoadCallback>    PendingCallbacks;
        std::vector<Maho::FAssetHandle>          HeldDependencies;
    };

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
            if (Cb) { Cb(Comp); }
        }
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

        if (Callback)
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
