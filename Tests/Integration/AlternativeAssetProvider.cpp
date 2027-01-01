// Copyright (c) 2026 Maho Engine contributors.
/// @file
/// @brief Alternative `Asset` module implementation used to verify R1-4 build-time plugin replacement
///        without modifying any consumer code or logical module name.
#include <Asset/IAsset.h>
#include <VFS/VirtualPath.h>
#include <Core/Module/Module.h>

#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace
{

class FAltAssetObject final : public Maho::IAssetObject
{
public:
    explicit FAltAssetObject(Maho::FAssetHeader H) : Header(std::move(H)) {}

    [[nodiscard]] Maho::FAssetGuid GetGuid() const noexcept override { return Header.Guid; }
    [[nodiscard]] Maho::EAssetType GetAssetType() const noexcept override { return Header.AssetType; }
    [[nodiscard]] std::uint64_t GetMemoryFootprintBytes() const noexcept override { return 128u; }
    [[nodiscard]] const Maho::FAssetHeader& GetHeader() const noexcept override { return Header; }
    [[nodiscard]] const Maho::FAssetChunkData* FindChunk(Maho::EAssetChunkKind, std::uint16_t) const noexcept override { return nullptr; }
    [[nodiscard]] std::span<const Maho::FAssetChunkData> GetResidentChunks() const noexcept override { return {}; }

private:
    Maho::FAssetHeader Header;
};

class FAlternativeAssetService final : public Maho::IAssetService
{
public:
    std::size_t ScanContentRoot(std::string_view) override { return 0; }

    bool RegisterAssetRecord(const Maho::FAssetRecord& Record) override
    {
        std::string Canonical;
        if (!Record.Guid.IsValid() || !Maho::TryNormalizeVirtualPath(Record.VirtualPath, Canonical)) { return false; }
        std::lock_guard Lock(Mutex);
        for (const auto& [Guid, Entry] : Records)
        {
            if (Record.Guid != Guid && Entry.VirtualPath == Canonical) { return false; }
        }
        Records[Record.Guid] = Record;
        Records[Record.Guid].VirtualPath = std::move(Canonical);
        return true;
    }

    void ClearRegistry() override
    {
        std::lock_guard Lock(Mutex);
        Records.clear();
    }

    bool FindRecordByGuid(const Maho::FAssetGuid& Guid, Maho::FAssetRecord& OutRecord) const override
    {
        std::lock_guard Lock(Mutex);
        const auto It = Records.find(Guid);
        if (It == Records.end()) { return false; }
        OutRecord = It->second;
        return true;
    }

    bool FindRecordByPath(std::string_view VirtualPath, Maho::FAssetRecord& OutRecord) const override
    {
        std::string Canonical;
        if (!Maho::TryNormalizeVirtualPath(VirtualPath, Canonical)) { return false; }
        std::lock_guard Lock(Mutex);
        for (const auto& [G, R] : Records)
        {
            if (R.VirtualPath == Canonical) { OutRecord = R; return true; }
        }
        return false;
    }

    std::size_t GetRegisteredAssetCount() const noexcept override
    {
        std::lock_guard Lock(Mutex);
        return Records.size();
    }

    void EnumerateRegisteredAssets(std::vector<Maho::FAssetRecord>& OutRecords) const override
    {
        std::lock_guard Lock(Mutex);
        OutRecords.clear();
        for (const auto& [G, R] : Records) { OutRecords.push_back(R); }
    }

    bool RegisterFactory(Maho::EAssetType, std::shared_ptr<Maho::IAssetFactory>) override { return true; }
    void UnregisterFactory(Maho::EAssetType) override {}

    Maho::FAssetHandle LoadAsync(const Maho::FAssetGuid& Guid, const Maho::FAssetLoadOptions&,
        Maho::FAssetLoadCallback OnComplete) override
    {
        std::lock_guard Lock(Mutex);
        const auto It = Records.find(Guid);
        if (It == Records.end()) { return {}; }
        Maho::FAssetHeader H{};
        H.Guid        = Guid;
        H.AssetType   = It->second.AssetType;
        H.VirtualPath = It->second.VirtualPath;
        H.TypeTag     = "AlternativeAssetProvider";
        const std::uint32_t Idx = static_cast<std::uint32_t>(Objects.size());
        Objects.push_back(std::make_shared<FAltAssetObject>(std::move(H)));
        const Maho::FAssetHandle Handle{ Idx, 1u };
        if (OnComplete)
        {
            Pending.push_back({ Handle, Guid, Maho::EAssetLoadState::Ready, Objects.back(), {}, std::move(OnComplete) });
        }
        return Handle;
    }

    Maho::FAssetHandle LoadAsyncByPath(std::string_view VirtualPath, const Maho::FAssetLoadOptions& Opt,
        Maho::FAssetLoadCallback OnComplete) override
    {
        Maho::FAssetRecord Rec{};
        if (!FindRecordByPath(VirtualPath, Rec)) { return {}; }
        return LoadAsync(Rec.Guid, Opt, std::move(OnComplete));
    }

    Maho::FAssetHandle LoadSync(const Maho::FAssetGuid& Guid, const Maho::FAssetLoadOptions& Opt) override
    {
        return LoadAsync(Guid, Opt, {});
    }

    Maho::FAssetChunkRequestId RequestChunkAsync(Maho::FAssetHandle, Maho::EAssetChunkKind,
        std::uint16_t, Maho::EAssetLoadPriority, Maho::FAssetChunkCallback) override { return {}; }

    bool CancelLoad(Maho::FAssetHandle) override { return false; }
    bool Release(Maho::FAssetHandle) override { return true; }
    bool AddRef(Maho::FAssetHandle) override { return true; }

    Maho::EAssetLoadState GetLoadState(Maho::FAssetHandle Handle) const noexcept override
    {
        std::lock_guard Lock(Mutex);
        return (Handle.IsValid() && Handle.Index < Objects.size())
            ? Maho::EAssetLoadState::Ready : Maho::EAssetLoadState::Unloaded;
    }

    std::shared_ptr<Maho::IAssetObject> GetAsset(Maho::FAssetHandle Handle) const override
    {
        std::lock_guard Lock(Mutex);
        return (Handle.IsValid() && Handle.Index < Objects.size()) ? Objects[Handle.Index] : nullptr;
    }

    std::shared_ptr<Maho::IAssetObject> FindLoadedAsset(const Maho::FAssetGuid& Guid) const override
    {
        std::lock_guard Lock(Mutex);
        for (const auto& Obj : Objects)
        {
            if (Obj && Obj->GetGuid() == Guid) { return Obj; }
        }
        return nullptr;
    }

    std::size_t PumpCompleted(std::size_t) override
    {
        std::vector<FPending> Batch;
        {
            std::lock_guard Lock(Mutex);
            Batch.swap(Pending);
        }
        for (auto& P : Batch)
        {
            Maho::FAssetLoadCompletion C{ P.Handle, P.Guid, P.State, P.Asset, P.Error };
            if (P.Cb) { P.Cb(C); }
        }
        return Batch.size();
    }

    void FlushAsyncLoads() override { (void)PumpCompleted(0); }
    void SetMemoryBudgetBytes(std::uint64_t) override {}
    std::size_t CollectGarbage(std::uint64_t) override { return 0; }
    Maho::FAssetStreamingStats GetStats() const override { return {}; }
    bool IsAsyncIOActive() const noexcept override { return false; }

private:
    struct FPending
    {
        Maho::FAssetHandle                  Handle;
        Maho::FAssetGuid                    Guid;
        Maho::EAssetLoadState               State;
        std::shared_ptr<Maho::IAssetObject> Asset;
        std::string                         Error;
        Maho::FAssetLoadCallback            Cb;
    };

    mutable std::mutex Mutex;
    std::unordered_map<Maho::FAssetGuid, Maho::FAssetRecord, Maho::FAssetGuidHasher> Records;
    std::vector<std::shared_ptr<Maho::IAssetObject>> Objects;
    std::vector<FPending> Pending;
};

class FAlternativeAssetModule final : public Maho::IModule
{
public:
    bool Startup(Maho::FModuleContext& Context) override
    {
        Services = &Context.Services;
        Service  = std::make_unique<FAlternativeAssetService>();
        return Services->Register<Maho::IAssetService>(Service.get());
    }

    void Shutdown(Maho::FModuleContext&) noexcept override
    {
        if (Services && Service)
        {
            (void)Services->Unregister<Maho::IAssetService>(Service.get());
        }
        Service.reset();
        Services = nullptr;
    }

private:
    Maho::FServiceRegistry*                   Services = nullptr;
    std::unique_ptr<FAlternativeAssetService> Service;
};

constexpr const char* KAltAssetDeps[] = { "VFS", nullptr };

} // namespace

MAHO_IMPLEMENT_MODULE(FAlternativeAssetModule, MAHO_LOGICAL_MODULE_NAME, KAltAssetDeps)
