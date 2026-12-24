// Adapted from Maho2 (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
#include <Core/Diagnostics/Fatal.h>
#include <Core/Module/Module.h>
#include <ECS/EntityCommandBuffer.h>
#include <ECS/IECS.h>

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

    bool RegisterComponentRaw(const Maho::FComponentTypeDesc& Desc) override
    {
        return Storage.RegisterComponent(Desc);
    }

    [[nodiscard]] std::uint8_t* GetOrCreateComponentLedgerTokenRaw(const void* TypeId) override
    {
        return Storage.GetOrCreateLedgerToken(TypeId);
    }

    [[nodiscard]] std::size_t GetRegisteredComponentCount() const noexcept override
    {
        return Storage.GetRegisteredComponentCount();
    }

    [[nodiscard]] std::size_t GetArchetypeCount() const noexcept override
    {
        return Storage.GetArchetypeCount();
    }

    [[nodiscard]] std::size_t GetChunkCount() const noexcept override
    {
        return Storage.GetChunkCount();
    }

    Maho::FEntity CreateEntityInPartitionRaw(Maho::FPartitionGroupId PartitionGroup,
        std::span<const Maho::FComponentTypeDesc> Types,
        std::span<const void* const> InitialData) override
    {
        return Storage.CreateEntity(PartitionGroup, Types, InitialData);
    }

    bool DestroyEntity(Maho::FEntity Entity) override
    {
        return Storage.DestroyEntity(Entity);
    }

    [[nodiscard]] bool IsAlive(Maho::FEntity Entity) const noexcept override
    {
        return Storage.IsAlive(Entity);
    }

    [[nodiscard]] std::size_t GetEntityCount() const noexcept override
    {
        return Storage.GetEntityCount();
    }

    void Clear() override
    {
        Storage.Clear();
    }

    bool AddComponentRaw(Maho::FEntity Entity, const Maho::FComponentTypeDesc& Desc,
        const void* Data) override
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

    [[nodiscard]] void* GetComponentRaw(Maho::FEntity Entity, const void* TypeId,
        bool bMarkWritten) noexcept override
    {
        return Storage.GetComponent(Entity, TypeId, bMarkWritten);
    }

    [[nodiscard]] const void* GetComponentConstRaw(Maho::FEntity Entity,
        const void* TypeId) const noexcept override
    {
        return Storage.GetComponentConst(Entity, TypeId);
    }

    bool SetEntityPartitionGroup(Maho::FEntity Entity, Maho::FPartitionGroupId PartitionGroup) override
    {
        return Storage.SetEntityPartitionGroup(Entity, PartitionGroup);
    }

    [[nodiscard]] Maho::FPartitionGroupId GetEntityPartitionGroup(Maho::FEntity Entity) const noexcept override
    {
        return Storage.GetEntityPartitionGroup(Entity);
    }

    void SetPartitionGroupActive(Maho::FPartitionGroupId PartitionGroup, bool bActive) override
    {
        Storage.SetPartitionGroupActive(PartitionGroup, bActive);
    }

    [[nodiscard]] bool IsPartitionGroupActive(Maho::FPartitionGroupId PartitionGroup) const noexcept override
    {
        return Storage.IsPartitionGroupActive(PartitionGroup);
    }

    std::size_t DestroyPartitionGroup(Maho::FPartitionGroupId PartitionGroup) override
    {
        return Storage.DestroyPartitionGroup(PartitionGroup);
    }

    [[nodiscard]] std::size_t GetPartitionGroupEntityCount(Maho::FPartitionGroupId PartitionGroup) const noexcept override
    {
        return Storage.GetPartitionGroupEntityCount(PartitionGroup);
    }

    void QueryChunksRaw(const Maho::FEntityQueryDesc& Desc,
        std::vector<Maho::FEntityChunkView>& OutChunks) override
    {
        Storage.QueryChunks(Desc, OutChunks);
    }

    [[nodiscard]] std::uint64_t GetCurrentFrame() const noexcept override { return CurrentFrame; }
    [[nodiscard]] std::uint64_t GetWriteVersion() const noexcept override { return Storage.GetWriteVersion(); }

    void BeginFrame(std::uint64_t FrameNumber) override
    {
        CurrentFrame = FrameNumber;
        Storage.SetWriteVersion(FrameNumber);
    }

    void Playback(Maho::FEntityCommandBuffer& Buffer) override
    {
        const std::size_t SlotCount = Buffer.SlotCount();
        for (std::size_t Slot = 0; Slot < SlotCount; ++Slot)
        {
            const auto Commands = Buffer.Commands(Slot);
            const std::byte* const Payload = Buffer.PayloadAt(Slot);

            for (const Maho::FEcbCommand& Cmd : Commands)
            {
                switch (Cmd.Type)
                {
                case Maho::EEcbCommandType::DestroyEntity:
                    (void)Storage.DestroyEntity(Cmd.Entity);
                    break;
                case Maho::EEcbCommandType::AddComponent:
                    PlaybackAddComponent(Cmd, Payload);
                    break;
                case Maho::EEcbCommandType::RemoveComponent:
                    PlaybackRemoveComponent(Cmd, Payload);
                    break;
                case Maho::EEcbCommandType::CreateEntity:
                    PlaybackCreateEntity(Cmd, Payload);
                    break;
                case Maho::EEcbCommandType::SetPartitionGroup:
                    (void)Storage.SetEntityPartitionGroup(Cmd.Entity, Cmd.PartitionGroup);
                    break;
                }
            }
        }
        Buffer.Clear();
    }

private:
    [[nodiscard]] static Maho::FComponentTypeDesc DescriptorAt(const std::byte* Base, std::size_t Index) noexcept
    {
        Maho::FComponentTypeDesc Desc{};
        std::memcpy(&Desc, Base + Index * sizeof(Maho::FComponentTypeDesc), sizeof(Desc));
        return Desc;
    }

    void PlaybackAddComponent(const Maho::FEcbCommand& Cmd, const std::byte* Payload)
    {
        if (Cmd.ComponentCount == 0)
        {
            return;
        }
        const Maho::FComponentTypeDesc Desc = DescriptorAt(Payload + Cmd.PayloadOffset, 0);
        const void* Data = (Desc.Size == 0)
            ? nullptr
            : static_cast<const void*>(Payload + Cmd.PayloadOffset + sizeof(Maho::FComponentTypeDesc));
        (void)Storage.AddComponent(Cmd.Entity, Desc, Data);
    }

    void PlaybackRemoveComponent(const Maho::FEcbCommand& Cmd, const std::byte* Payload)
    {
        if (Cmd.ComponentCount == 0)
        {
            return;
        }
        const Maho::FComponentTypeDesc Desc = DescriptorAt(Payload + Cmd.PayloadOffset, 0);
        (void)Storage.RemoveComponent(Cmd.Entity, Desc.TypeId);
    }

    void PlaybackCreateEntity(const Maho::FEcbCommand& Cmd, const std::byte* Payload)
    {
        const std::size_t Count = Cmd.ComponentCount;
        if (Count == 0)
        {
            (void)Storage.CreateEntity(Cmd.PartitionGroup, {}, {});
            return;
        }

        const std::byte* const Base = Payload + Cmd.PayloadOffset;
        std::vector<Maho::FComponentTypeDesc> Descs;
        std::vector<const void*>              Data;
        Descs.reserve(Count);
        Data.reserve(Count);

        std::size_t Cursor = Count * sizeof(Maho::FComponentTypeDesc);
        for (std::size_t Index = 0; Index < Count; ++Index)
        {
            const Maho::FComponentTypeDesc Desc = DescriptorAt(Base, Index);
            Descs.push_back(Desc);
            if (Desc.Size == 0)
            {
                Data.push_back(nullptr);
                continue;
            }
            const std::size_t Aligned = Maho::EcbAlignUp(Cursor, Desc.Alignment);
            Data.push_back(Base + Aligned);
            Cursor = Aligned + Desc.Size;
        }

        (void)Storage.CreateEntity(Cmd.PartitionGroup, Descs, Data);
    }

    std::string                     Name;
    Maho::Detail::FArchetypeStorage Storage;
    std::uint64_t                   CurrentFrame = 0;
};

class FECSModule final : public Maho::IModule, public Maho::IECSService
{
public:
    bool Startup(Maho::FModuleContext& Context) override
    {
        bAccepting.store(true, std::memory_order_release);
        if (!Context.Services.Register<Maho::IECSService>(static_cast<Maho::IECSService*>(this)))
        {
            Maho::ReportError("ECS: failed to register IECSService");
            return false;
        }
        return true;
    }

    void RequestStop(Maho::FModuleContext&) noexcept override
    {
        bAccepting.store(false, std::memory_order_release);
    }

    void Shutdown(Maho::FModuleContext& Context) override
    {
        Context.Services.Unregister<Maho::IECSService>(static_cast<Maho::IECSService*>(this));
        std::lock_guard Lock(Mutex);
        Registries.clear();
        NextAnonymousId = 0;
    }

    [[nodiscard]] Maho::IECSRegistry* CreateRegistry(std::string_view Name) override
    {
        if (!bAccepting.load(std::memory_order_acquire))
        {
            return nullptr;
        }
        std::lock_guard Lock(Mutex);
        if (!bAccepting.load(std::memory_order_acquire))
        {
            return nullptr;
        }
        std::string ContainerName(Name);
        if (ContainerName.empty())
        {
            ContainerName = "ECSRegistry#" + std::to_string(NextAnonymousId++);
        }
        auto Registry = std::make_unique<FECSRegistry>(std::move(ContainerName));
        Maho::IECSRegistry* const Handle = Registry.get();
        Registries.push_back(std::move(Registry));
        return Handle;
    }

    bool DestroyRegistry(Maho::IECSRegistry* Registry) override
    {
        if (Registry == nullptr)
        {
            return false;
        }
        std::lock_guard Lock(Mutex);
        for (auto It = Registries.begin(); It != Registries.end(); ++It)
        {
            if (It->get() == Registry)
            {
                Registries.erase(It);
                return true;
            }
        }
        return false;
    }

    [[nodiscard]] std::size_t GetRegistryCount() const noexcept override
    {
        std::lock_guard Lock(Mutex);
        return Registries.size();
    }

private:
    mutable std::mutex                         Mutex;
    std::atomic<bool>                          bAccepting{ false };
    std::vector<std::unique_ptr<FECSRegistry>> Registries;
    std::size_t                                NextAnonymousId = 0;
};

} // namespace

MAHO_IMPLEMENT_MODULE(FECSModule, "ECS", nullptr)
