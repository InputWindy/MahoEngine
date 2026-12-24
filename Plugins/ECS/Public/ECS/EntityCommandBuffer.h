// Adapted from Maho2 (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
/// @file
/// @brief Per-worker lock-free Entity Command Buffer (ECB) for recording structural changes
///        inside parallel queries and replaying them deterministically at frame boundaries.
#pragma once

#include <ECS/IECS.h>
#include <Runtime/Async/WorkerPool.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <vector>

namespace Maho
{

enum class EEcbCommandType : std::uint8_t
{
    DestroyEntity     = 0,
    AddComponent      = 1,
    RemoveComponent   = 2,
    CreateEntity      = 3,
    SetPartitionGroup = 4,
};

struct FEcbCommand
{
    EEcbCommandType   Type           = EEcbCommandType::DestroyEntity;
    FEntity           Entity{};
    FPartitionGroupId PartitionGroup = KGlobalPartitionGroup;
    std::uint32_t     ComponentCount = 0;
    std::uint32_t     PayloadOffset  = 0;
    std::uint32_t     PayloadSize    = 0;
};

[[nodiscard]] inline std::size_t EcbAlignUp(std::size_t Value, std::size_t Alignment) noexcept
{
    return (Alignment <= 1u) ? Value : ((Value + Alignment - 1u) / Alignment) * Alignment;
}

class FEntityCommandBuffer
{
public:
    class FParallelWriter;

    explicit FEntityCommandBuffer(std::size_t ParallelSlots = 1)
    {
        Buckets.resize((ParallelSlots == 0) ? 1u : ParallelSlots);
    }

    explicit FEntityCommandBuffer(const FWorkerPool& Pool)
        : FEntityCommandBuffer(Pool.GetParallelSlotCount())
    {
    }

    FEntityCommandBuffer(const FEntityCommandBuffer&) = delete;
    FEntityCommandBuffer& operator=(const FEntityCommandBuffer&) = delete;

    [[nodiscard]] FParallelWriter AsParallelWriter(const FWorkerPool& Pool) noexcept;
    [[nodiscard]] FParallelWriter AsParallelWriter(std::size_t SlotIndex) noexcept;

    [[nodiscard]] bool Empty() const noexcept
    {
        for (const FCommandStream& Stream : Buckets)
        {
            if (!Stream.Commands.empty())
            {
                return false;
            }
        }
        return true;
    }

    [[nodiscard]] std::size_t CommandCount() const noexcept
    {
        std::size_t Total = 0;
        for (const FCommandStream& Stream : Buckets)
        {
            Total += Stream.Commands.size();
        }
        return Total;
    }

    [[nodiscard]] std::size_t SlotCount() const noexcept { return Buckets.size(); }

    void Clear() noexcept
    {
        for (FCommandStream& Stream : Buckets)
        {
            Stream.Commands.clear();
            Stream.Payload.clear();
        }
    }

    [[nodiscard]] std::span<const FEcbCommand> Commands(std::size_t Slot) const noexcept
    {
        return Buckets[Slot].Commands;
    }

    [[nodiscard]] const std::byte* PayloadAt(std::size_t Slot) const noexcept
    {
        return Buckets[Slot].Payload.data();
    }

    struct FCommandStream
    {
        std::vector<FEcbCommand> Commands;
        std::vector<std::byte>   Payload;
    };

private:
    std::uint32_t AppendPayload(std::size_t Slot, const void* Source, std::size_t Bytes)
    {
        std::vector<std::byte>& Arena  = Buckets[Slot].Payload;
        const std::uint32_t     Offset = static_cast<std::uint32_t>(Arena.size());
        const std::size_t       OldSz  = Arena.size();
        Arena.resize(OldSz + Bytes);
        if (Bytes != 0)
        {
            std::memcpy(Arena.data() + OldSz, Source, Bytes);
        }
        return Offset;
    }

    std::vector<FCommandStream> Buckets;
};

class FEntityCommandBuffer::FParallelWriter
{
public:
    FParallelWriter(FEntityCommandBuffer& InBuffer, std::size_t InSlot) noexcept
        : Buffer(&InBuffer)
        , Slot(InSlot)
    {
    }

    void DestroyEntity(FEntity Entity)
    {
        FEcbCommand Cmd{};
        Cmd.Type   = EEcbCommandType::DestroyEntity;
        Cmd.Entity = Entity;
        Buffer->Buckets[Slot].Commands.push_back(Cmd);
    }

    void SetPartitionGroup(FEntity Entity, FPartitionGroupId Group)
    {
        FEcbCommand Cmd{};
        Cmd.Type           = EEcbCommandType::SetPartitionGroup;
        Cmd.Entity         = Entity;
        Cmd.PartitionGroup = Group;
        Buffer->Buckets[Slot].Commands.push_back(Cmd);
    }

    template <CComponent T>
    void AddComponent(FEntity Entity, const T& Value)
    {
        static_assert(!std::is_empty_v<T>, "Use AddTag<T>() for zero-byte tag components");
        FEcbCommand Cmd{};
        Cmd.Type           = EEcbCommandType::AddComponent;
        Cmd.Entity         = Entity;
        Cmd.ComponentCount = 1;
        Cmd.PayloadSize    = static_cast<std::uint32_t>(sizeof(FComponentTypeDesc) + sizeof(T));
        const FComponentTypeDesc Desc = MakeComponentDesc<T>();
        Cmd.PayloadOffset = Buffer->AppendPayload(Slot, &Desc, sizeof(FComponentTypeDesc));
        (void)Buffer->AppendPayload(Slot, &Value, sizeof(T));
        Buffer->Buckets[Slot].Commands.push_back(Cmd);
    }

    template <CComponent T>
    void AddTag(FEntity Entity)
    {
        static_assert(std::is_empty_v<T>, "AddTag<T> requires an empty (tag) component struct");
        FEcbCommand Cmd{};
        Cmd.Type           = EEcbCommandType::AddComponent;
        Cmd.Entity         = Entity;
        Cmd.ComponentCount = 1;
        Cmd.PayloadSize    = static_cast<std::uint32_t>(sizeof(FComponentTypeDesc));
        const FComponentTypeDesc Desc = MakeComponentDesc<T>();
        Cmd.PayloadOffset = Buffer->AppendPayload(Slot, &Desc, sizeof(FComponentTypeDesc));
        Buffer->Buckets[Slot].Commands.push_back(Cmd);
    }

    template <CComponent T>
    void RemoveComponent(FEntity Entity)
    {
        FEcbCommand Cmd{};
        Cmd.Type           = EEcbCommandType::RemoveComponent;
        Cmd.Entity         = Entity;
        Cmd.ComponentCount = 1;
        Cmd.PayloadSize    = static_cast<std::uint32_t>(sizeof(FComponentTypeDesc));
        const FComponentTypeDesc Desc = MakeComponentDesc<T>();
        Cmd.PayloadOffset = Buffer->AppendPayload(Slot, &Desc, sizeof(FComponentTypeDesc));
        Buffer->Buckets[Slot].Commands.push_back(Cmd);
    }

    template <CComponent... Ts>
    void CreateEntity(const Ts&... Values)
    {
        CreateEntityInPartition(KGlobalPartitionGroup, Values...);
    }

    template <CComponent... Ts>
    void CreateEntityInPartition(FPartitionGroupId PartitionGroup, const Ts&... Values)
    {
        constexpr std::size_t Count = sizeof...(Ts);
        const std::array<FComponentTypeDesc, Count> Descs{ MakeComponentDesc<Ts>()... };
        const std::array<const void*, Count>        Data{ PayloadOf(Values)... };

        FEcbCommand Cmd{};
        Cmd.Type           = EEcbCommandType::CreateEntity;
        Cmd.PartitionGroup = PartitionGroup;
        Cmd.ComponentCount = static_cast<std::uint32_t>(Count);

        const std::size_t   DescBytes = sizeof(FComponentTypeDesc) * Count;
        const std::uint32_t Offset    = Buffer->AppendPayload(Slot, Descs.data(), DescBytes);

        std::size_t Cursor = DescBytes;
        for (std::size_t Index = 0; Index < Count; ++Index)
        {
            if (Descs[Index].Size == 0)
            {
                continue;
            }
            const std::size_t Aligned = EcbAlignUp(Cursor, Descs[Index].Alignment);
            if (Aligned > Cursor)
            {
                std::vector<std::byte>& Arena = Buffer->Buckets[Slot].Payload;
                Arena.resize(Arena.size() + (Aligned - Cursor));
                Cursor = Aligned;
            }
            (void)Buffer->AppendPayload(Slot, Data[Index], Descs[Index].Size);
            Cursor += Descs[Index].Size;
        }

        Cmd.PayloadOffset = Offset;
        Cmd.PayloadSize   = static_cast<std::uint32_t>(Cursor);
        Buffer->Buckets[Slot].Commands.push_back(Cmd);
    }

private:
    template <CComponent T>
    [[nodiscard]] static const void* PayloadOf(const T& Value) noexcept
    {
        return std::is_empty_v<T> ? nullptr : static_cast<const void*>(&Value);
    }

    FEntityCommandBuffer* Buffer = nullptr;
    std::size_t           Slot   = 0;
};

inline FEntityCommandBuffer::FParallelWriter FEntityCommandBuffer::AsParallelWriter(
    const FWorkerPool& Pool) noexcept
{
    return AsParallelWriter(Pool.GetCurrentParallelSlot());
}

inline FEntityCommandBuffer::FParallelWriter FEntityCommandBuffer::AsParallelWriter(
    std::size_t SlotIndex) noexcept
{
    return FParallelWriter(*this, SlotIndex % Buckets.size());
}

} // namespace Maho
