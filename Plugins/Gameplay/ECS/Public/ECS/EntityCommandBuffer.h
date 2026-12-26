// Adapted from Maho2 (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
/// @file
/// @brief Thread-safe Entity Command Buffer (ECB) for recording structural changes inside parallel
///        queries and replaying them deterministically at frame boundaries.
#pragma once

#include <ECS/IECS.h>
#include <Runtime/Async/WorkerPool.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <mutex>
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
    EEcbCommandType Type           = EEcbCommandType::DestroyEntity;
    FEntity         Entity{};
    FChunkGroupId   PartitionGroup = KGlobalChunkGroup;
    std::uint32_t   ComponentCount = 0;
    std::uint32_t   PayloadOffset  = 0;
    std::uint32_t   PayloadSize    = 0;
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
        : Buckets((ParallelSlots == 0) ? 1u : ParallelSlots)
    {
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
            if (!Stream.Commands.empty()) { return false; }
        }
        return ExternalBucket.Commands.empty();
    }

    [[nodiscard]] std::size_t CommandCount() const noexcept
    {
        std::size_t Total = ExternalBucket.Commands.size();
        for (const FCommandStream& Stream : Buckets) { Total += Stream.Commands.size(); }
        return Total;
    }

    [[nodiscard]] std::size_t SlotCount() const noexcept { return Buckets.size() + 1u; }

    void Clear() noexcept
    {
        for (FCommandStream& Stream : Buckets)
        {
            Stream.Commands.clear();
            Stream.Payload.clear();
        }
        std::lock_guard Lock(ExternalMutex);
        ExternalBucket.Commands.clear();
        ExternalBucket.Payload.clear();
    }

    [[nodiscard]] std::span<const FEcbCommand> Commands(std::size_t Slot) const noexcept
    {
        if (Slot < Buckets.size())  { return Buckets[Slot].Commands; }
        if (Slot == Buckets.size()) { return ExternalBucket.Commands; }
        return {};
    }

    [[nodiscard]] const std::byte* PayloadAt(std::size_t Slot) const noexcept
    {
        if (Slot < Buckets.size())  { return Buckets[Slot].Payload.data(); }
        if (Slot == Buckets.size()) { return ExternalBucket.Payload.data(); }
        return nullptr;
    }

    [[nodiscard]] std::size_t PayloadSize(std::size_t Slot) const noexcept
    {
        if (Slot < Buckets.size())  { return Buckets[Slot].Payload.size(); }
        if (Slot == Buckets.size()) { return ExternalBucket.Payload.size(); }
        return 0;
    }

    struct FCommandStream
    {
        std::vector<FEcbCommand> Commands;
        std::vector<std::byte>   Payload;
    };

private:
    static bool AppendAlignedPayload(FCommandStream& Stream, const void* Source,
        std::size_t Bytes, std::size_t Alignment, std::uint32_t& OutOffset)
    {
        const std::size_t Aligned = EcbAlignUp(Stream.Payload.size(), Alignment);
        if (Aligned > std::numeric_limits<std::uint32_t>::max()
            || Bytes > (std::numeric_limits<std::uint32_t>::max() - Aligned))
        {
            return false;
        }
        Stream.Payload.resize(Aligned + Bytes);
        if (Bytes != 0 && Source != nullptr)
        {
            std::memcpy(Stream.Payload.data() + Aligned, Source, Bytes);
        }
        OutOffset = static_cast<std::uint32_t>(Aligned);
        return true;
    }

    std::vector<FCommandStream> Buckets;
    mutable std::mutex          ExternalMutex;
    FCommandStream              ExternalBucket;
};

class FEntityCommandBuffer::FParallelWriter
{
public:
    FParallelWriter(FEntityCommandBuffer& InBuffer, std::size_t InSlot, bool bInExternal) noexcept
        : Buffer(&InBuffer), Slot(InSlot), bUseExternal(bInExternal) {}

    void DestroyEntity(FEntity Entity)
    {
        WithStream([&](FCommandStream& Stream)
        {
            FEcbCommand Cmd{};
            Cmd.Type   = EEcbCommandType::DestroyEntity;
            Cmd.Entity = Entity;
            Stream.Commands.push_back(Cmd);
        });
    }

    void SetPartitionGroup(FEntity Entity, FChunkGroupId Group)
    {
        WithStream([&](FCommandStream& Stream)
        {
            FEcbCommand Cmd{};
            Cmd.Type           = EEcbCommandType::SetPartitionGroup;
            Cmd.Entity         = Entity;
            Cmd.PartitionGroup = Group;
            Stream.Commands.push_back(Cmd);
        });
    }

    template <CComponent T>
    void AddComponent(FEntity Entity, const T& Value)
    {
        static_assert(!std::is_empty_v<T>, "Use AddTag<T>() for zero-byte tag components");
        WithStream([&](FCommandStream& Stream)
        {
            const FComponentTypeDesc Desc = MakeComponentDesc<T>();
            std::uint32_t Offset = 0;
            if (!FEntityCommandBuffer::AppendAlignedPayload(Stream, &Desc, sizeof(FComponentTypeDesc),
                    alignof(FComponentTypeDesc), Offset))
            {
                return;
            }
            std::uint32_t ValOffset = 0;
            if (!FEntityCommandBuffer::AppendAlignedPayload(Stream, &Value, sizeof(T), alignof(T), ValOffset))
            {
                Stream.Payload.resize(Offset);
                return;
            }
            FEcbCommand Cmd{};
            Cmd.Type           = EEcbCommandType::AddComponent;
            Cmd.Entity         = Entity;
            Cmd.ComponentCount = 1;
            Cmd.PayloadOffset  = Offset;
            Cmd.PayloadSize    = static_cast<std::uint32_t>((ValOffset + sizeof(T)) - Offset);
            Stream.Commands.push_back(Cmd);
        });
    }

    template <CComponent T>
    void AddTag(FEntity Entity)
    {
        static_assert(std::is_empty_v<T>, "AddTag<T> requires an empty (tag) component struct");
        WithStream([&](FCommandStream& Stream)
        {
            const FComponentTypeDesc Desc = MakeComponentDesc<T>();
            std::uint32_t Offset = 0;
            if (!FEntityCommandBuffer::AppendAlignedPayload(Stream, &Desc, sizeof(FComponentTypeDesc),
                    alignof(FComponentTypeDesc), Offset))
            {
                return;
            }
            FEcbCommand Cmd{};
            Cmd.Type           = EEcbCommandType::AddComponent;
            Cmd.Entity         = Entity;
            Cmd.ComponentCount = 1;
            Cmd.PayloadOffset  = Offset;
            Cmd.PayloadSize    = static_cast<std::uint32_t>(sizeof(FComponentTypeDesc));
            Stream.Commands.push_back(Cmd);
        });
    }

    template <CComponent T>
    void RemoveComponent(FEntity Entity)
    {
        WithStream([&](FCommandStream& Stream)
        {
            const FComponentTypeDesc Desc = MakeComponentDesc<T>();
            std::uint32_t Offset = 0;
            if (!FEntityCommandBuffer::AppendAlignedPayload(Stream, &Desc, sizeof(FComponentTypeDesc),
                    alignof(FComponentTypeDesc), Offset))
            {
                return;
            }
            FEcbCommand Cmd{};
            Cmd.Type           = EEcbCommandType::RemoveComponent;
            Cmd.Entity         = Entity;
            Cmd.ComponentCount = 1;
            Cmd.PayloadOffset  = Offset;
            Cmd.PayloadSize    = static_cast<std::uint32_t>(sizeof(FComponentTypeDesc));
            Stream.Commands.push_back(Cmd);
        });
    }

    template <CComponent... Ts>
    void CreateEntity(const Ts&... Values) { CreateEntityInPartition(KGlobalChunkGroup, Values...); }

    template <CComponent... Ts>
    void CreateEntityInPartition(FChunkGroupId ChunkGroup, const Ts&... Values)
    {
        constexpr std::size_t Count = sizeof...(Ts);
        const std::array<FComponentTypeDesc, Count> Descs{ MakeComponentDesc<Ts>()... };
        const std::array<const void*, Count>        Data{ PayloadOf(Values)... };

        WithStream([&](FCommandStream& Stream)
        {
            const std::size_t DescBytes = sizeof(FComponentTypeDesc) * Count;
            std::uint32_t Offset = 0;
            if (!FEntityCommandBuffer::AppendAlignedPayload(Stream, Descs.data(), DescBytes,
                    alignof(FComponentTypeDesc), Offset))
            {
                return;
            }
            for (std::size_t Index = 0; Index < Count; ++Index)
            {
                if (Descs[Index].Size == 0) { continue; }
                std::uint32_t CompOff = 0;
                if (!FEntityCommandBuffer::AppendAlignedPayload(Stream, Data[Index], Descs[Index].Size,
                        Descs[Index].Alignment, CompOff))
                {
                    Stream.Payload.resize(Offset);
                    return;
                }
            }
            FEcbCommand Cmd{};
            Cmd.Type           = EEcbCommandType::CreateEntity;
            Cmd.PartitionGroup = ChunkGroup;
            Cmd.ComponentCount = static_cast<std::uint32_t>(Count);
            Cmd.PayloadOffset  = Offset;
            Cmd.PayloadSize    = static_cast<std::uint32_t>(Stream.Payload.size() - Offset);
            Stream.Commands.push_back(Cmd);
        });
    }

private:
    template <typename TFn>
    void WithStream(TFn&& Fn)
    {
        if (bUseExternal)
        {
            std::lock_guard Lock(Buffer->ExternalMutex);
            Fn(Buffer->ExternalBucket);
        }
        else
        {
            Fn(Buffer->Buckets[Slot]);
        }
    }

    template <CComponent T>
    [[nodiscard]] static const void* PayloadOf(const T& Value) noexcept
    {
        return std::is_empty_v<T> ? nullptr : static_cast<const void*>(&Value);
    }

    FEntityCommandBuffer* Buffer       = nullptr;
    std::size_t           Slot         = 0;
    bool                  bUseExternal = false;
};

inline FEntityCommandBuffer::FParallelWriter FEntityCommandBuffer::AsParallelWriter(
    const FWorkerPool& Pool) noexcept
{
    const std::int32_t WorkerIdx = Pool.GetCurrentWorkerIndex();
    if (WorkerIdx >= 0 && static_cast<std::size_t>(WorkerIdx) < Buckets.size())
    {
        return FParallelWriter(*this, static_cast<std::size_t>(WorkerIdx), false);
    }
    return FParallelWriter(*this, 0, true);
}

inline FEntityCommandBuffer::FParallelWriter FEntityCommandBuffer::AsParallelWriter(
    std::size_t SlotIndex) noexcept
{
    if (SlotIndex < Buckets.size())
    {
        return FParallelWriter(*this, SlotIndex, false);
    }
    return FParallelWriter(*this, 0, true);
}

} // namespace Maho
