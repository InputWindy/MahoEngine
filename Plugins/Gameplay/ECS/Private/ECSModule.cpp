// Copyright (c) 2026 Maho Engine contributors.
#include <Core/Diagnostics/Fatal.h>
#include <Core/Module/Module.h>
#include <ECS/EntityCommandBuffer.h>
#include <ECS/IECS.h>
#include <ECS/IECSRegistryFactory.h>

#include "ArchetypeStorage.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace
{

class FECSRegistry final : public Maho::IECSRegistry
{
public:
    explicit FECSRegistry(std::string InName)
        : Name(std::move(InName))
    {
    }

    [[nodiscard]] std::string_view GetName() const noexcept override { return Name; }

    bool RegisterComponentRaw(const Maho::FComponentTypeDesc& Desc) override { return Storage.RegisterComponent(Desc); }
    [[nodiscard]] bool IsComponentRegisteredRaw(const void* TypeId) const noexcept override { return Storage.IsComponentRegistered(TypeId); }
    [[nodiscard]] std::string_view GetComponentNameRaw(const void* TypeId) const noexcept override { return Storage.GetComponentName(TypeId); }
    [[nodiscard]] std::uint8_t* GetOrCreateComponentLedgerTokenRaw(const void* TypeId) override { return Storage.GetOrCreateLedgerToken(TypeId); }

    [[nodiscard]] std::size_t GetRegisteredComponentCount() const noexcept override { return Storage.GetRegisteredComponentCount(); }
    [[nodiscard]] std::size_t GetArchetypeCount() const noexcept override { return Storage.GetArchetypeCount(); }
    [[nodiscard]] std::size_t GetChunkCount() const noexcept override { return Storage.GetChunkCount(); }

    void EnumerateRegisteredComponents(std::vector<Maho::FComponentTypeDesc>& OutDescs) const override
    {
        Storage.EnumerateRegisteredComponents(OutDescs);
    }

    void EnumerateArchetypes(std::vector<Maho::FArchetypeInspectInfo>& OutArchetypes) const override
    {
        Storage.EnumerateArchetypes(OutArchetypes);
    }

    void EnumerateSingletonTypes(std::vector<const void*>& OutTypeIds) const override
    {
        Storage.EnumerateSingletonTypes(OutTypeIds);
    }

    bool GetEntityComponentTypes(Maho::FEntity Entity, std::vector<const void*>& OutTypeIds) const override
    {
        return Storage.GetEntityComponentTypes(Entity, OutTypeIds);
    }

    [[nodiscard]] bool GetComponentDescriptorRaw(const void* TypeId,
        Maho::FComponentTypeDesc& OutDesc) const noexcept override
    {
        return Storage.GetComponentDescriptor(TypeId, OutDesc);
    }

    Maho::FEntity CreateEntityInPartitionRaw(Maho::FChunkGroupId ChunkGroup,
        std::span<const Maho::FComponentTypeDesc> Types,
        std::span<const void* const> InitialData) override
    {
        return Storage.CreateEntity(ChunkGroup, Types, InitialData);
    }

    [[nodiscard]] bool ApplyBatchRaw(std::span<const Maho::FEcsEntityEdit> Edits,
        std::span<Maho::FEntity> OutEntities) noexcept override
    {
        return Storage.ApplyBatch(Edits, OutEntities);
    }

    bool DestroyEntity(Maho::FEntity Entity) override { return Storage.DestroyEntity(Entity); }
    [[nodiscard]] bool IsAlive(Maho::FEntity Entity) const noexcept override { return Storage.IsAlive(Entity); }
    [[nodiscard]] std::size_t GetEntityCount() const noexcept override { return Storage.GetEntityCount(); }
    void Clear() override { Storage.Clear(); }

    bool AddComponentRaw(Maho::FEntity Entity, const Maho::FComponentTypeDesc& Desc, const void* Data) override
    {
        return Storage.AddComponent(Entity, Desc, Data);
    }

    bool RemoveComponentRaw(Maho::FEntity Entity, const void* TypeId) override
    {
        return Storage.RemoveComponent(Entity, TypeId);
    }

    [[nodiscard]] bool HasComponentRaw(Maho::FEntity Entity, const void* TypeId) const noexcept override
    {
        return Storage.HasComponent(Entity, TypeId);
    }

    [[nodiscard]] void* GetComponentRaw(Maho::FEntity Entity, const void* TypeId) noexcept override
    {
        return Storage.GetComponent(Entity, TypeId);
    }

    [[nodiscard]] const void* GetComponentConstRaw(Maho::FEntity Entity, const void* TypeId) const noexcept override
    {
        return Storage.GetComponentConst(Entity, TypeId);
    }

    bool SetEntityPartitionGroup(Maho::FEntity Entity, Maho::FChunkGroupId ChunkGroup) override
    {
        return Storage.SetEntityChunkGroup(Entity, ChunkGroup);
    }

    [[nodiscard]] Maho::FChunkGroupId GetEntityPartitionGroup(Maho::FEntity Entity) const noexcept override
    {
        return Storage.GetEntityChunkGroup(Entity);
    }

    void SetPartitionGroupActive(Maho::FChunkGroupId ChunkGroup, bool bActive) override
    {
        Storage.SetChunkGroupActive(ChunkGroup, bActive);
    }

    [[nodiscard]] bool IsPartitionGroupActive(Maho::FChunkGroupId ChunkGroup) const noexcept override
    {
        return Storage.IsChunkGroupActive(ChunkGroup);
    }

    std::size_t DestroyPartitionGroup(Maho::FChunkGroupId ChunkGroup) override
    {
        return Storage.DestroyChunkGroup(ChunkGroup);
    }

    [[nodiscard]] std::size_t GetPartitionGroupEntityCount(Maho::FChunkGroupId ChunkGroup) const noexcept override
    {
        return Storage.GetChunkGroupEntityCount(ChunkGroup);
    }

    bool SetSingletonRaw(const Maho::FComponentTypeDesc& Desc, const void* Data) override
    {
        return Storage.SetSingleton(Desc, Data);
    }

    bool RemoveSingletonRaw(const void* TypeId) override { return Storage.RemoveSingleton(TypeId); }
    [[nodiscard]] bool HasSingletonRaw(const void* TypeId) const noexcept override { return Storage.HasSingleton(TypeId); }
    [[nodiscard]] void* GetSingletonRaw(const void* TypeId) noexcept override { return Storage.GetSingleton(TypeId); }
    [[nodiscard]] const void* GetSingletonConstRaw(const void* TypeId) const noexcept override { return Storage.GetSingletonConst(TypeId); }

    std::size_t ReadLifecycleEvents(std::uint64_t& InOutCursor,
        std::vector<Maho::FEcsLifecycleEvent>& OutEvents,
        const void* FilterComponentTypeId,
        bool* OutOverflowed) const override
    {
        return Storage.ReadLifecycleEvents(InOutCursor, OutEvents, FilterComponentTypeId, OutOverflowed);
    }

    [[nodiscard]] std::uint64_t GetLifecycleEventSequence() const noexcept override
    {
        return Storage.GetLifecycleEventSequence();
    }

    void QueryChunksRaw(const Maho::FEntityQueryDesc& Desc,
        std::vector<Maho::FEntityChunkView>& OutChunks) override
    {
        Storage.QueryChunks(Desc, OutChunks);
    }

    void QueryChunksConstRaw(const Maho::FEntityQueryDesc& Desc,
        std::vector<Maho::FEntityChunkView>& OutChunks) const override
    {
        Storage.QueryChunksConst(Desc, OutChunks);
    }

    [[nodiscard]] std::uint64_t GetCurrentFrame() const noexcept override { return Storage.GetCurrentFrame(); }
    [[nodiscard]] std::uint64_t GetVisibilityVersion() const noexcept override { return Storage.GetVisibilityVersion(); }
    [[nodiscard]] std::uint64_t GetWriteVersion() const noexcept override { return Storage.GetWriteVersion(); }
    [[nodiscard]] std::uint64_t GetComponentWriteVersion() const noexcept override { return Storage.GetComponentWriteVersion(); }
    void BeginFrame(std::uint64_t FrameNumber) override { Storage.BeginFrame(FrameNumber); }

    void Playback(Maho::FEntityCommandBuffer& Buffer) override
    {
        const std::size_t Slots = Buffer.SlotCount();
        for (std::size_t Slot = 0; Slot < Slots; ++Slot)
        {
            const auto             Cmds        = Buffer.Commands(Slot);
            const std::byte* const PayloadBase = Buffer.PayloadAt(Slot);
            const std::size_t      PayloadLen  = Buffer.PayloadSize(Slot);

            for (const Maho::FEcbCommand& Cmd : Cmds)
            {
                if (Cmd.PayloadSize > 0)
                {
                    if (PayloadBase == nullptr
                        || static_cast<std::size_t>(Cmd.PayloadOffset) > PayloadLen
                        || static_cast<std::size_t>(Cmd.PayloadSize) > (PayloadLen - Cmd.PayloadOffset))
                    {
                        continue;
                    }
                }

                switch (Cmd.Type)
                {
                case Maho::EEcbCommandType::DestroyEntity:
                    (void)Storage.DestroyEntity(Cmd.Entity);
                    break;

                case Maho::EEcbCommandType::SetPartitionGroup:
                    (void)Storage.SetEntityChunkGroup(Cmd.Entity, Cmd.PartitionGroup);
                    break;

                case Maho::EEcbCommandType::AddComponent:
                {
                    if (Cmd.PayloadSize < sizeof(Maho::FComponentTypeDesc)) { break; }
                    Maho::FComponentTypeDesc Desc{};
                    std::memcpy(&Desc, PayloadBase + Cmd.PayloadOffset, sizeof(Maho::FComponentTypeDesc));
                    const void* DataPtr = nullptr;
                    if (Desc.Size > 0)
                    {
                        const std::size_t ValOff = Maho::EcbAlignUp(
                            static_cast<std::size_t>(Cmd.PayloadOffset) + sizeof(Maho::FComponentTypeDesc),
                            Desc.Alignment);
                        if (ValOff + Desc.Size > PayloadLen) { break; }
                        DataPtr = PayloadBase + ValOff;
                    }
                    (void)Storage.AddComponent(Cmd.Entity, Desc, DataPtr);
                    break;
                }

                case Maho::EEcbCommandType::RemoveComponent:
                {
                    if (Cmd.PayloadSize < sizeof(Maho::FComponentTypeDesc)) { break; }
                    Maho::FComponentTypeDesc Desc{};
                    std::memcpy(&Desc, PayloadBase + Cmd.PayloadOffset, sizeof(Maho::FComponentTypeDesc));
                    (void)Storage.RemoveComponent(Cmd.Entity, Desc.TypeId);
                    break;
                }

                case Maho::EEcbCommandType::CreateEntity:
                {
                    const std::size_t Count     = Cmd.ComponentCount;
                    const std::size_t DescBytes = sizeof(Maho::FComponentTypeDesc) * Count;
                    if (Cmd.PayloadSize < DescBytes || Count > Maho::KMaxArchetypeComponents) { break; }

                    std::vector<Maho::FComponentTypeDesc> Descs(Count);
                    if (DescBytes > 0)
                    {
                        std::memcpy(Descs.data(), PayloadBase + Cmd.PayloadOffset, DescBytes);
                    }
                    std::vector<const void*> DataPtrs(Count, nullptr);
                    std::size_t Cursor = static_cast<std::size_t>(Cmd.PayloadOffset) + DescBytes;
                    bool bValid = true;
                    for (std::size_t I = 0; I < Count; ++I)
                    {
                        if (Descs[I].Size == 0) { continue; }
                        Cursor = Maho::EcbAlignUp(Cursor, Descs[I].Alignment);
                        if (Cursor + Descs[I].Size > PayloadLen)
                        {
                            bValid = false;
                            break;
                        }
                        DataPtrs[I] = PayloadBase + Cursor;
                        Cursor += Descs[I].Size;
                    }
                    if (bValid)
                    {
                        (void)Storage.CreateEntity(Cmd.PartitionGroup, Descs, DataPtrs);
                    }
                    break;
                }
                }
            }
        }
        Buffer.Clear();
    }

private:
    std::string                        Name;
    Maho::EcsDetail::CArchetypeStorage Storage;
};

class FECSModule final : public Maho::IModule, public Maho::IECSRegistryFactory
{
public:
    bool Startup(Maho::FModuleContext& Context) override
    {
        if (!Context.Services.Register<Maho::IECSRegistryFactory>(static_cast<Maho::IECSRegistryFactory*>(this)))
        {
            Maho::ReportError("ECS: failed to register IECSRegistryFactory");
            return false;
        }
        bAccepting.store(true, std::memory_order_release);
        return true;
    }

    void RequestStop(Maho::FModuleContext&) noexcept override
    {
        bAccepting.store(false, std::memory_order_release);
    }

    void Shutdown(Maho::FModuleContext& Context) override
    {
        try
        {
            bAccepting.store(false, std::memory_order_release);
            Context.Services.Unregister<Maho::IECSRegistryFactory>(static_cast<Maho::IECSRegistryFactory*>(this));
            std::lock_guard Lock(Mutex);
            Registries.clear();
            RegistryCount.store(0, std::memory_order_release);
            NextId = 0;
        }
        catch (...)
        {
            Maho::ReportError("ECS: unexpected exception during Shutdown");
        }
    }

    [[nodiscard]] Maho::IECSRegistry* CreateRegistry(std::string_view Name) noexcept override
    {
        try
        {
            if (!bAccepting.load(std::memory_order_acquire)) { return nullptr; }
            std::lock_guard Lock(Mutex);
            if (!bAccepting.load(std::memory_order_acquire)) { return nullptr; }
            std::string RegName(Name);
            if (RegName.empty()) { RegName = "ECSRegistry#" + std::to_string(NextId++); }
            auto Reg = std::make_unique<FECSRegistry>(std::move(RegName));
            Maho::IECSRegistry* Handle = Reg.get();
            Registries.push_back(std::move(Reg));
            RegistryCount.store(Registries.size(), std::memory_order_release);
            return Handle;
        }
        catch (...) { return nullptr; }
    }

    bool DestroyRegistry(Maho::IECSRegistry* Registry) noexcept override
    {
        try
        {
            if (Registry == nullptr) { return false; }
            std::lock_guard Lock(Mutex);
            for (auto It = Registries.begin(); It != Registries.end(); ++It)
            {
                if (It->get() == Registry)
                {
                    Registries.erase(It);
                    RegistryCount.store(Registries.size(), std::memory_order_release);
                    return true;
                }
            }
            return false;
        }
        catch (...) { return false; }
    }

    [[nodiscard]] std::size_t GetRegistryCount() const noexcept override
    {
        return RegistryCount.load(std::memory_order_acquire);
    }

private:
    mutable std::mutex                         Mutex;
    std::atomic<bool>                          bAccepting{ false };
    std::atomic<std::size_t>                   RegistryCount{ 0 };
    std::vector<std::unique_ptr<FECSRegistry>> Registries;
    std::size_t                                NextId = 0;
};

} // namespace

MAHO_IMPLEMENT_MODULE(FECSModule, "ECS", nullptr)
