// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include "StateWire.h"

#include <memory>
#include <utility>

namespace Maho::Gameplay::ReplicationDetail
{
// Both providers consume the same protocol. Sparse state shares unchanged
// immutable payloads, packed state copies each changed image into one block.
// Neither publishes a reference to an input or an unloadable control block.
struct FImage
{
    std::vector<FReplicationRow> Rows;
#if defined(MAHO_REPLICATION_PACKED_IMAGE)
    std::vector<std::byte> Storage;
#else
    std::vector<std::shared_ptr<const std::byte[]>> Owners;
#endif
    std::size_t Bytes = 0;

    void Reserve(std::size_t Capacity)
    {
        Rows.reserve(Capacity);
#if !defined(MAHO_REPLICATION_PACKED_IMAGE)
        Owners.reserve(Capacity);
#endif
    }

    void Clear() noexcept
    {
        Rows.clear();
#if defined(MAHO_REPLICATION_PACKED_IMAGE)
        Storage.clear();
#else
        Owners.clear();
#endif
        Bytes = 0;
    }

    bool Compatible(FReplicationKey Key) const noexcept
    {
        return Rows.empty() || Rows.back().Key.Object != Key.Object
            || Rows.back().Key.Generation == Key.Generation;
    }

    // The base already validated this sorted run. Only the join with the
    // previous output key and the new image totals need checking again.
    EResult Keep(const FImage& Source, std::size_t Begin, std::size_t End, const FReplicationLimits& Limits)
    {
        if (End - Begin > Limits.MaxRecords - Rows.size()) { return EResult::Capacity; }
        if (!Compatible(Source.Rows[Begin].Key)) { return EResult::Invalid; }
        std::size_t Size = 0;
        for (std::size_t I = Begin; I < End; ++I) { Size += Source.Rows[I].Payload.size(); }
        if (Size > Limits.MaxStateBytes - Bytes) { return EResult::Capacity; }
        Rows.insert(Rows.end(), Source.Rows.data() + Begin, Source.Rows.data() + End);
#if !defined(MAHO_REPLICATION_PACKED_IMAGE)
        Owners.insert(Owners.end(), Source.Owners.data() + Begin, Source.Owners.data() + End);
#endif
        Bytes += Size;
        return EResult::Success;
    }

    EResult Append(const FReplicationRow& Row, const FReplicationLimits& Limits)
    {
        if (Rows.size() == Limits.MaxRecords || Row.Payload.size() > Limits.MaxStateBytes - Bytes)
        {
            return EResult::Capacity;
        }
        if (!Compatible(Row.Key)) { return EResult::Invalid; }
#if defined(MAHO_REPLICATION_PACKED_IMAGE)
        Rows.push_back({Row.Key, Row.Payload});
#else
        std::shared_ptr<const std::byte[]> Owner;
        if (!Row.Payload.empty())
        {
            auto Buffer = std::make_shared<std::byte[]>(Row.Payload.size());
            std::copy(Row.Payload.begin(), Row.Payload.end(), Buffer.get());
            Owner = std::move(Buffer);
        }
        Rows.push_back({Row.Key, Owner ? FBytes{Owner.get(), Row.Payload.size()} : FBytes{}});
        Owners.push_back(std::move(Owner));
#endif
        Bytes += Row.Payload.size();
        return EResult::Success;
    }

    void Seal()
    {
#if defined(MAHO_REPLICATION_PACKED_IMAGE)
        Storage.reserve(Bytes);
        for (auto& Row : Rows)
        {
            const auto Offset = Storage.size();
            if (!Row.Payload.empty()) { Storage.insert(Storage.end(), Row.Payload.begin(), Row.Payload.end()); }
            Row.Payload = FBytes{Storage}.subspan(Offset);
        }
#endif
    }
};

struct FFrame
{
    FHeader Header;
    std::shared_ptr<FImage> Image;
    std::vector<std::byte> Wire;

    FRows Rows() const noexcept { return Image ? FRows{Image->Rows} : FRows{}; }
    FReplicationView View() const noexcept
    {
        return {Header.Sequence, Header.Step, Header.Sequence && !Header.Base, Rows(), Header.Complete, Header.Base};
    }
};

inline bool Equal(FBytes A, FBytes B) noexcept
{
    return std::equal(A.begin(), A.end(), B.begin(), B.end());
}

// Both peers materialize the exact same state from the named base, not the
// newest local image. This matters when a change is reverted before its ACK.
inline EResult Materialize(const FFrame& Base, std::span<const FOperation> Operations,
    const FReplicationLimits& Limits, std::shared_ptr<FImage>& Spare, FFrame& Next)
{
    if (Operations.empty())
    {
        Next.Image = Base.Image;
        return EResult::Success;
    }
    const auto Old = Base.Rows();
    const auto Capacity = Old.size() + (std::min)(Limits.MaxRecords - Old.size(), Operations.size());
    auto Image = std::move(Spare);
    if (!Image) { Image = std::make_shared<FImage>(); }
    Image->Reserve(Capacity);
    std::size_t I = 0;
    while (I != Old.size() || !Operations.empty())
    {
        if (Operations.empty() || (I != Old.size() && Old[I].Key < Operations.front().Row.Key))
        {
            const auto Begin = I++;
            if (Operations.empty()) { I = Old.size(); }
            else { while (I < Old.size() && Old[I].Key < Operations.front().Row.Key) { ++I; } }
            const auto Result = Image->Keep(*Base.Image, Begin, I, Limits);
            if (Result != EResult::Success) { return Result; }
            continue;
        }
        const auto& [Row, Remove] = Operations.front();
        const bool Exists = I != Old.size() && Old[I].Key == Row.Key;
        if (Remove)
        {
            if (!Exists) { return EResult::Invalid; }
        }
        else
        {
            const auto Result = Image->Append(Row, Limits);
            if (Result != EResult::Success) { return Result; }
        }
        I += Exists ? 1u : 0u;
        Operations = Operations.subspan(1);
    }
    Image->Seal();
    Next.Image = std::move(Image);
    return EResult::Success;
}

inline EResult Normalize(FRows& Rows, const FReplicationLimits& Limits, std::vector<FReplicationRow>& Storage)
{
    if (Rows.size() > Limits.MaxRecords) { return EResult::Capacity; }
    const auto ByKey = [](const auto& A, const auto& B) { return A.Key < B.Key; };
    if (!std::is_sorted(Rows.begin(), Rows.end(), ByKey))
    {
        if (Storage.empty()) { Storage.assign(Rows.begin(), Rows.end()); }
        std::sort(Storage.begin(), Storage.end(), ByKey);
        Rows = Storage;
    }
    std::size_t Remaining = Limits.MaxStateBytes;
    FReplicationKey Previous{};
    for (const auto& Row : Rows)
    {
        if (!Valid(Row.Key) || Row.Key == Previous
            || (Row.Key.Object == Previous.Object && Row.Key.Generation != Previous.Generation))
        {
            return EResult::Invalid;
        }
        if (Row.Payload.size() > Remaining
            || KReplicationOperationBytes > Limits.MaxPacketBytes - KReplicationHeaderBytes
            || Row.Payload.size() > Limits.MaxPacketBytes - KReplicationHeaderBytes - KReplicationOperationBytes)
        {
            return EResult::Capacity;
        }
        Remaining -= Row.Payload.size();
        Previous = Row.Key;
    }
    return EResult::Success;
}

struct FWrite
{
    FReplicationRow Row;
    std::size_t OldBytes;
};

// The regular cursor must not follow the urgent cursor. Otherwise a hot key
// just before a large waiting row could consume the latter's allowance forever.
struct FWriteOrder
{
    static constexpr unsigned MaxPriorityBatches = 3;
    // Freeze membership, never payloads. A proposed order shares the keys
    // but advances its own offset until the new packet is committed.
    std::shared_ptr<const std::vector<FReplicationKey>> Pending;
    std::size_t Next = 0;
    FReplicationKey Urgent{};
    unsigned PriorityRemaining = MaxPriorityBatches;
};

struct FDelta
{
    std::vector<FReplicationKey> Removals;
    std::vector<FWrite> Writes;
    std::size_t RetainedBytes = 0;
    std::size_t WriteBytes = 0;
    bool MixedPriorities = false;

    void Compare(FRows Old, FRows Target)
    {
        Removals.clear();
        Writes.clear();
        if (Old.empty()) { Writes.reserve(Target.size()); }
        RetainedBytes = 0;
        WriteBytes = 0;
        MixedPriorities = false;
        while (!Old.empty() || !Target.empty())
        {
            if (Target.empty() || (!Old.empty() && Old.front().Key < Target.front().Key))
            {
                Removals.push_back(Old.front().Key);
                Old = Old.subspan(1);
                continue;
            }
            const bool Exists = !Old.empty() && Old.front().Key == Target.front().Key;
            const auto Size = Exists ? Old.front().Payload.size() : 0;
            RetainedBytes += Size;
            if (!Exists || !Equal(Old.front().Payload, Target.front().Payload))
            {
                if (!Writes.empty() && Target.front().Priority != Writes.front().Row.Priority)
                {
                    MixedPriorities = true;
                }
                Writes.push_back({Target.front(), Size});
                WriteBytes += Target.front().Payload.size();
            }
            if (Exists) { Old = Old.subspan(1); }
            Target = Target.subspan(1);
        }
    }

    bool Fits(std::size_t Available) const noexcept
    {
        return WriteBytes <= Available
            && Removals.size() + Writes.size() <= (Available - WriteBytes) / KReplicationOperationBytes;
    }

    // A regular head blocked by the state limit is owed the next turn.
    // Free the most space first, even if a hot lower key shrinks each tick.
    void Release(std::size_t Needed, std::size_t Limit, std::vector<FOperation>& Operations,
        std::size_t& PacketBytes)
    {
        auto End = std::partition(Writes.begin(), Writes.end(), [&](const FWrite& Write)
        {
            return Write.OldBytes > Write.Row.Payload.size()
                && KReplicationOperationBytes + Write.Row.Payload.size() <= Limit - PacketBytes;
        });
        const auto Lower = [](const FWrite& A, const FWrite& B)
        {
            const auto BytesA = A.OldBytes - A.Row.Payload.size();
            const auto BytesB = B.OldBytes - B.Row.Payload.size();
            if (BytesA != BytesB) { return BytesA < BytesB; }
            if (A.OldBytes != B.OldBytes) { return A.OldBytes > B.OldBytes; }
            return A.Row.Key > B.Row.Key;
        };
        std::make_heap(Writes.begin(), End, Lower);
        while (End != Writes.begin() && Limit - PacketBytes >= KReplicationOperationBytes)
        {
            std::pop_heap(Writes.begin(), End, Lower);
            const auto& [Row, OldBytes] = *--End;
            const auto Cost = KReplicationOperationBytes + Row.Payload.size();
            if (Cost > Limit - PacketBytes) { continue; }
            Operations.push_back({Row, false});
            PacketBytes += Cost;
            const auto Released = OldBytes - Row.Payload.size();
            if (Released >= Needed) { break; }
            Needed -= Released;
        }
    }

    void SelectUrgent(std::size_t Free, std::size_t Limit, FWriteOrder& Order,
        std::vector<FOperation>& Operations, std::size_t& PacketBytes)
    {
        const auto Lower = [Pivot = Order.Urgent](const FWrite& A, const FWrite& B)
        {
            if (A.Row.Priority != B.Row.Priority) { return A.Row.Priority < B.Row.Priority; }
            const bool WrapA = A.Row.Key <= Pivot;
            const bool WrapB = B.Row.Key <= Pivot;
            return WrapA != WrapB ? WrapA : A.Row.Key > B.Row.Key;
        };
        auto End = Writes.end();
        if (Free < WriteBytes)
        {
            // Skip the blocked prefix in linear time. Candidates below the
            // first feasible write may still benefit from a preceding shrink.
            const FWrite* Best = nullptr;
            for (const auto& Write : Writes)
            {
                if (Write.Row.Payload.size() <= Free + Write.OldBytes && (!Best || Lower(*Best, Write)))
                    Best = &Write;
            }
            if (!Best) { return; }
            End = std::partition(Writes.begin(), End,
                [First = *Best, &Lower](const FWrite& Write) { return !Lower(First, Write); });
        }
        std::make_heap(Writes.begin(), End, Lower);
        while (End != Writes.begin() && Limit - PacketBytes >= KReplicationOperationBytes)
        {
            std::pop_heap(Writes.begin(), End, Lower);
            const auto& [Row, OldBytes] = *--End;
            if (Row.Payload.size() > Free + OldBytes) { continue; }
            const auto Cost = KReplicationOperationBytes + Row.Payload.size();
            if (Cost > Limit - PacketBytes) { break; }
            Free = Free + OldBytes - Row.Payload.size();
            Operations.push_back({Row, false});
            PacketBytes += Cost;
            Order.Urgent = Row.Key;
        }
        if (Operations.size() > Removals.size()) { --Order.PriorityRemaining; }
    }

    // Merge the remaining round with the current differences. Missing keys
    // expire and newcomers cannot insert themselves ahead of a waiting key.
    void SelectRegular(std::size_t Free, std::size_t Limit, FWriteOrder& Order,
        std::vector<FOperation>& Operations, std::size_t& PacketBytes)
    {
        const auto TryWrite = [&](const FWrite& Write)
        {
            const auto& [Row, OldBytes] = Write;
            const auto Cost = KReplicationOperationBytes + Row.Payload.size();
            if (Row.Payload.size() > Free + OldBytes || Cost > Limit - PacketBytes) { return false; }
            Free = Free + OldBytes - Row.Payload.size();
            Operations.push_back({Row, false});
            PacketBytes += Cost;
            return true;
        };
        const FWrite* Blocked = nullptr;
        if (Order.Pending)
        {
            const auto& Keys = *Order.Pending;
            auto It = std::lower_bound(Writes.begin(), Writes.end(), Keys[Order.Next],
                [](const FWrite& Write, FReplicationKey Key) { return Write.Row.Key < Key; });
            for (; Order.Next < Keys.size() && It != Writes.end(); ++Order.Next)
            {
                const auto Key = Keys[Order.Next];
                while (It != Writes.end() && It->Row.Key < Key) { ++It; }
                if (It != Writes.end() && It->Row.Key == Key)
                {
                    if (!TryWrite(*It)) { Blocked = &*It; break; }
                    ++It;
                }
            }
        }
        if (!Blocked)
        {
            // Use remaining capacity for the new round. The old tail is
            // already in key order, so skip duplicate writes in one pass.
            const auto TailEnd = Operations.size();
            auto Tail = Removals.size();
            for (auto It = Writes.begin(); It != Writes.end(); ++It)
            {
                if (Tail < TailEnd && Operations[Tail].Row.Key == It->Row.Key) { ++Tail; continue; }
                if (TryWrite(*It)) { continue; }
                Blocked = &*It;
                auto Keys = std::make_shared<std::vector<FReplicationKey>>();
                Keys->reserve(static_cast<std::size_t>(Writes.end() - It));
                for (; It != Writes.end(); ++It) { Keys->push_back(It->Row.Key); }
                Order.Pending = std::move(Keys);
                Order.Next = 0;
                break;
            }
        }
        if (Operations.size() > Removals.size()) { Order.PriorityRemaining = FWriteOrder::MaxPriorityBatches; }
        else if (Blocked && Blocked->Row.Payload.size() > Free + Blocked->OldBytes)
        {
            Release(Blocked->Row.Payload.size() - Free - Blocked->OldBytes, Limit, Operations, PacketBytes);
            if (Operations.size() > Removals.size()) { Order.PriorityRemaining = 0; }
        }
    }

    // All withdrawals must fit or the caller resets from empty.
    EResult Select(std::size_t Limit, std::size_t MaxBytes, FWriteOrder& Order,
        std::vector<FOperation>& Operations, std::size_t& PacketBytes, bool& Complete)
    {
        PacketBytes = KReplicationHeaderBytes + Removals.size() * KReplicationOperationBytes;
        Operations.reserve((std::min)(Removals.size() + Writes.size(),
            (Limit - KReplicationHeaderBytes) / KReplicationOperationBytes));
        for (auto Key : Removals) { Operations.push_back({{Key, {}}, true}); }
        const bool All = Fits(Limit - KReplicationHeaderBytes);
        if (All)
        {
            for (const auto& Write : Writes) { Operations.push_back({Write.Row, false}); }
            PacketBytes += WriteBytes + Writes.size() * KReplicationOperationBytes;
            Order.Pending.reset();
            Order.Next = 0;
            Order.PriorityRemaining = FWriteOrder::MaxPriorityBatches;
        }
        else if (MixedPriorities && Order.PriorityRemaining)
            SelectUrgent(MaxBytes - RetainedBytes, Limit, Order, Operations, PacketBytes);
        else
            SelectRegular(MaxBytes - RetainedBytes, Limit, Order, Operations, PacketBytes);
        Complete = Operations.size() == Removals.size() + Writes.size();
        if (!Complete && Operations.empty()) { return EResult::Budget; }
        if (!All || !Removals.empty())
        {
            std::sort(Operations.begin(), Operations.end(),
                [](const auto& A, const auto& B) { return A.Row.Key < B.Row.Key; });
        }
        return EResult::Success;
    }
};
} // namespace Maho::Gameplay::ReplicationDetail
