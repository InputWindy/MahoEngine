// Copyright (c) 2026 Maho Engine contributors.
#include <MahoPlugins.h>
#include <Replication/IReplication.h>
#include <Replication/ReplicationRetry.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <random>
#include <string_view>

#if __has_include(<GameplayFramework/GameplayFramework.h>) || __has_include(<ECS/IECS.h>) \
    || __has_include(<Runtime/EngineBase.h>) || __has_include(<RenderFramework/RenderFramework.h>)
#error Standalone replication must not require a world, runtime or renderer.
#endif

namespace
{
using namespace Maho;
using namespace Maho::Gameplay;
using E = EReplicationResult;
using FBytes = std::vector<std::byte>;
using FRecords = std::vector<FReplicationRecord>;
using FBuffer = std::span<const std::byte>;

#define CHECK(...) do { if (!(__VA_ARGS__)) { \
    std::fprintf(stderr, "Replication line %d: %s\n", __LINE__, #__VA_ARGS__); std::_Exit(EXIT_FAILURE); \
} } while (false)

constexpr FReplicationScope Scope{5, 7, 11, 13};
constexpr auto Header = KReplicationHeaderBytes;
constexpr auto Op = KReplicationOperationBytes;
constexpr auto Max = (std::numeric_limits<std::size_t>::max)();

FBytes Copy(FBuffer Bytes) { return {Bytes.begin(), Bytes.end()}; }
bool Same(FBuffer A, FBuffer B) { return std::equal(A.begin(), A.end(), B.begin(), B.end()); }

FRecords Values(std::size_t Count, std::size_t Size = 4)
{
    FRecords Records;
    for (std::size_t I = 1; I <= Count; ++I)
    {
        Records.push_back({{I, 1, 1}, FBytes(Size, static_cast<std::byte>(I))});
    }
    return Records;
}

void CheckRows(FReplicationView View, const FRecords& Expected)
{
    CHECK(View.Sequence && View.Records.size() == Expected.size());
    for (std::size_t I = 0; I != Expected.size(); ++I)
    {
        CHECK(View.Records[I].Key == Expected[I].Key);
        CHECK(View.Records[I].Priority == 0);
        CHECK(Same(View.Records[I].Payload, Expected[I].Payload));
    }
}

void Deliver(IReplicationStream& Sender, IReplicationStream& Receiver)
{
    CHECK(Receiver.Stage(Sender.Packet()) == E::Success);
    CHECK(Receiver.Commit() == E::Success);
    CHECK(Sender.Acknowledge(Receiver.Ack()) == E::Success);
    CHECK(Sender.Current().Sequence == Receiver.Current().Sequence);
}

void CheckStreams(IReplicationService& Service)
{
    CHECK(!Service.CreateStream({}));
    CHECK(!Service.CreateStream({1, 2, 3, 0}));
    CHECK(!Service.CreateStream({1, 0, 3, 4}));
    CHECK(!Service.CreateStream(Scope, {.MaxRecords = 0}));
    CHECK(!Service.CreateStream(Scope, {.MaxPacketBytes = Header - 1}));
    CHECK(!Service.CreateStream(Scope, {.MaxInFlight = 0}));

    auto* Tx = Service.CreateStream(Scope);
    auto* Rx = Service.CreateStream(Scope);
    CHECK(Tx && Rx && Tx != Rx && !Tx->Current().Sequence && !Rx->Staged().Sequence);
    CHECK(Tx->Packet().empty() && Tx->Retry().empty() && Rx->Ack().empty());
    CHECK(Rx->Commit() == E::Invalid);
    CHECK(Tx->Build(0, {}, Header - 1) == E::Budget);
    CHECK(Tx->Build(0, {}) == E::Success && Tx->Packet().size() == Header);
    CHECK(Tx->Stage(Tx->Packet()) == E::Invalid);
    const auto First = Copy(Tx->Packet());
    for (const auto Wrong : {FReplicationScope{6, 7, 11, 13}, FReplicationScope{5, 8, 11, 13},
        FReplicationScope{5, 7, 12, 13}, FReplicationScope{5, 7, 11, 14}})
    {
        auto* Observer = Service.CreateStream(Wrong);
        CHECK(Observer && Observer->Stage(First) == E::WrongScope);
        CHECK(!Observer->Current().Sequence && !Observer->Staged().Sequence);
        Service.DestroyStream(Observer);
    }

    CHECK(Rx->Stage(First) == E::Success && Rx->Staged().Full && Rx->Staged().Complete);
    CHECK(Rx->Build(0, {}) == E::Invalid && Rx->Ack().empty());
    Rx->Discard();
    CHECK(!Rx->Staged().Sequence && Rx->Commit() == E::Invalid);
    CHECK(!Rx->Current().Sequence && Rx->Ack().empty() && !Tx->Current().Sequence);
    CHECK(Rx->Stage(Tx->Retry()) == E::Success && Rx->Commit() == E::Success);
    CHECK(Rx->Ack().size() == KReplicationAckBytes && Rx->Commit() == E::Invalid);
    CHECK(Rx->Stage(First) == E::Duplicate && !Rx->Staged().Sequence);
    const auto Ack = Copy(Rx->Ack());
    for (std::size_t I = 0; I < Ack.size(); ++I)
    {
        auto Bad = Ack;
        Bad[I] ^= std::byte{1};
        CHECK(Tx->Acknowledge(Bad) != E::Success && Tx->Outstanding() == 1);
    }
    CHECK(Tx->Acknowledge(FBuffer{Ack}.first(Ack.size() - 1)) == E::Invalid);
    CHECK(Tx->Acknowledge(Ack) == E::Success && Tx->Acknowledge(Ack) == E::Duplicate);
    CHECK(!Tx->Outstanding() && Tx->Packet().empty() && Tx->Retry().empty());
    CHECK(Tx->Build(0, {}) == E::Unchanged);
    CHECK(Tx->Build(1, {}) == E::Success && Tx->Staged().Base == 1);
    Deliver(*Tx, *Rx);
    CHECK(Rx->Current().Step == 1 && Tx->Build(0, {}) == E::Stale);

    auto Sorted = Values(3);
    Sorted.insert(Sorted.begin() + 1, FReplicationRecord{{1, 1, 2}, {}});
    auto Unsorted = Sorted;
    std::reverse(Unsorted.begin(), Unsorted.end());
    CHECK(Tx->Build(1, Unsorted) == E::Success);
    Unsorted.clear();
    CheckRows(Tx->Staged(), Sorted);
    Deliver(*Tx, *Rx);
    CheckRows(Rx->Current(), Sorted);
    CHECK(Tx->BuildRows(1, Rx->Current().Records) == E::Unchanged);
    Sorted[0].Key.Generation = 2;
    CHECK(Tx->Build(1, Sorted) == E::Invalid);
    Sorted[1].Key.Generation = 2;
    CHECK(Tx->Build(1, Sorted) == E::Success);
    Deliver(*Tx, *Rx);
    CheckRows(Rx->Current(), Sorted);
    Sorted.push_back(Sorted[1]);
    CHECK(Tx->Build(2, Sorted) == E::Invalid);
    Sorted.back().Key.Object = 0;
    CHECK(Tx->Build(2, Sorted) == E::Invalid);
    CHECK(!Tx->Outstanding() && Tx->Current().Step == 1);
    Service.DestroyStream(Rx);
    Service.DestroyStream(Tx);
}

void CheckObservers(IReplicationService& Service)
{
    auto Different = Scope;
    ++Different.Observer;
    auto* TxA = Service.CreateStream(Scope);
    auto* RxA = Service.CreateStream(Scope);
    auto* TxB = Service.CreateStream(Different);
    auto* RxB = Service.CreateStream(Different);
    CHECK(TxA && TxB && RxA && RxB);
    const auto Whole = Values(9);
    const auto Part = Values(3);
    CHECK(TxA->Build(9, Whole) == E::Success && TxB->Build(9, Part) == E::Success);
    CHECK(RxA->Stage(TxB->Packet()) == E::WrongScope && RxB->Stage(TxA->Packet()) == E::WrongScope);
    CHECK(RxA->Stage(TxA->Packet()) == E::Success && RxA->Commit() == E::Success);
    CHECK(TxB->Acknowledge(RxA->Ack()) == E::WrongScope && !TxB->Current().Sequence);
    Deliver(*TxB, *RxB);
    CHECK(!TxA->Current().Sequence && TxA->Outstanding() == 1);
    CHECK(TxB->Build(10, {}) == E::Success);
    Deliver(*TxB, *RxB);
    CHECK(RxB->Current().Records.empty());
    CheckRows(RxA->Current(), Whole);

    // Loss of continuity requires a new epoch, even if sequence numbers
    // happen to coincide. No old packet or ACK can satisfy the new scope.
    const auto RetiredImage = Copy(TxA->Packet());
    const auto RetiredAck = Copy(RxA->Ack());
    Service.DestroyStream(TxA);
    Service.DestroyStream(RxA);
    auto Fresh = Scope;
    ++Fresh.Epoch;
    TxA = Service.CreateStream(Fresh);
    RxA = Service.CreateStream(Fresh);
    CHECK(TxA && RxA && TxA->Build(0, Part) == E::Success);
    CHECK(TxA->Acknowledge(RetiredAck) == E::WrongScope);
    CHECK(RxA->Stage(RetiredImage) == E::WrongScope);
    Deliver(*TxA, *RxA);
    CheckRows(RxA->Current(), Part);
    Service.DestroyStream(TxA);
    Service.DestroyStream(RxA);
    Service.DestroyStream(TxB);
    Service.DestroyStream(RxB);
}

void CheckPipelining(IReplicationService& Service)
{
    constexpr FReplicationLimits Limits{.MaxInFlight = 3};
    auto* Tx = Service.CreateStream(Scope, Limits);
    auto* Rx = Service.CreateStream(Scope, Limits);
    auto A = Values(8);
    CHECK(Tx && Rx && Tx->Build(1, A) == E::Success);
    Deliver(*Tx, *Rx);
    const auto Root = Tx->Current().Sequence;
    auto B = A;
    auto C = A;
    B[0].Payload[0] = std::byte{99};
    C[1].Payload.clear();
    CHECK(Tx->Build(2, B) == E::Success && Tx->Staged().Base == Root);
    const auto PacketB = Copy(Tx->Packet());
    CHECK(Tx->Build(3, C) == E::Success && Tx->Staged().Base == Root);
    const auto PacketC = Copy(Tx->Packet());
    CHECK(PacketB.size() == Header + Op + 4 && PacketC.size() == Header + Op);
    CHECK(Tx->Outstanding() == 2 && Tx->Current().Sequence == Root);
    CHECK(Rx->Stage(PacketB) == E::Success && Rx->Commit() == E::Success);
    const auto AckB = Copy(Rx->Ack());
    CheckRows(Rx->Current(), B);
    CHECK(Rx->Stage(PacketC) == E::Success);
    CheckRows(Rx->Staged(), C); // first key reverted to the shared base
    CheckRows(Rx->Current(), B);
    CHECK(Same(AckB, Rx->Ack()));
    CHECK(Rx->Commit() == E::Success && Rx->Stage(PacketC) == E::Duplicate);
    CHECK(Rx->Stage(PacketB) == E::Stale);
    CHECK(Tx->Acknowledge(Rx->Ack()) == E::Success && !Tx->Outstanding());
    CHECK(Tx->Acknowledge(AckB) == E::Stale);
    CheckRows(Tx->Current(), C);

    CHECK(Tx->Build(4, A) == E::Success);
    const auto Skipped = Copy(Tx->Packet());
    CHECK(Tx->Build(5, B) == E::Success && Tx->Build(6, C) == E::Success);
    CHECK(Tx->Build(7, A) == E::WindowFull && Same(Skipped, Tx->Retry()));
    CHECK(Rx->Stage(Tx->Packet()) == E::Success && Rx->Commit() == E::Success);
    CHECK(Rx->Current().Step == 6 && Rx->Stage(Skipped) == E::Stale);
    CheckRows(Rx->Current(), C);
    CHECK(Tx->Acknowledge(Rx->Ack()) == E::Success && !Tx->Outstanding());

    CHECK(Tx->Build(7, A) == E::Success);
    const auto Superseded = Copy(Tx->Packet());
    CHECK(Rx->Stage(Superseded) == E::Success && Rx->Commit() == E::Success);
    const auto OldAck = Copy(Rx->Ack());
    CHECK(Tx->Build(8, B, Max, true) == E::Success && Tx->Outstanding() == 1);
    CHECK(Tx->Acknowledge(OldAck) == E::Stale && Tx->Staged().Full);
    Deliver(*Tx, *Rx);
    CHECK(Rx->Stage(Superseded) == E::Stale);
    CheckRows(Rx->Current(), B);
    Service.DestroyStream(Tx);
    Service.DestroyStream(Rx);
}

void CheckRetrySelection(IReplicationService& Service)
{
    auto* Tx = Service.CreateStream(Scope, {8, 64, 512, 4});
    auto* Rx = Service.CreateStream(Scope, {8, 64, 512, 4});
    auto Rows = Values(2);
    Rows.back().Payload.resize(8);
    const auto Small = Header + Op + 4;
    FReplicationRetryCursor Cursor;
    CHECK(Tx && Rx && Cursor.Select(*Tx, Max).Packet.empty());
    CHECK(Tx->Build(1, Rows, Small) == E::Success);
    const auto First = Copy(Tx->Packet());
    CHECK(Tx->Build(1, Rows, Small + 4) == E::Success);
    const auto Second = Copy(Tx->Packet());
    CHECK(Tx->Retry(2).empty() && Tx->Retry(Max).empty());
    CHECK(Same(Tx->Retry(1), Second) && Rx->Stage(Second) == E::BasePending);
    CHECK(Same(Cursor.Select(*Tx, Max).Packet, First));
    const auto H = Cursor.Select(*Tx, Max);
    CHECK(H.Head == 1 && Same(H.Packet, First));
    Cursor.Accepted(H.Head);
    CHECK(Same(Cursor.Select(*Tx, Small).Packet, First));
    CHECK(Same(Cursor.Select(*Tx, Max).Packet, Second));
    Cursor.Accepted(Cursor.Select(*Tx, Max).Head);
    for (int I = 0; I < 4; ++I)
    {
        const auto Retry = Cursor.Select(*Tx, Max);
        CHECK(Retry.Head == 1 && Same(Retry.Packet, First));
        Cursor.Accepted(Retry.Head);
    }
    CHECK(Rx->Stage(First) == E::Success && Rx->Commit() == E::Success);
    CHECK(Tx->Acknowledge(Rx->Ack()) == E::Success);
    CHECK(Cursor.Select(*Tx, Max).Head == 2 && Same(Cursor.Select(*Tx, Max).Packet, Second));
    Cursor.Accepted(2);
    Rows.resize(1);
    CHECK(Tx->Build(2, Rows) == E::Success && Tx->Outstanding() == 1);
    CHECK(Tx->Build(3, Rows) == E::Success && Tx->Outstanding() == 2);
    CHECK(Tx->Current().Sequence == 1 && Cursor.Select(*Tx, Max).Head == 3);
    CHECK(Same(Cursor.Select(*Tx, Max).Packet, Tx->Retry()) && Tx->Retry(2).empty());
    CHECK(Tx->Build(4, Rows, Max, true) == E::Success && Cursor.Select(*Tx, Max).Head == 5);
    Service.DestroyStream(Tx);
    Service.DestroyStream(Rx);
}

void CheckBudget(IReplicationService& Service)
{
    const auto One = Header + Op + 4;
    const FReplicationLimits Limits{8, 32, Header + 8 * (Op + 4), 4};
    auto* Tx = Service.CreateStream(Scope, Limits);
    auto* Rx = Service.CreateStream(Scope, Limits);
    auto Rows = Values(8);
    CHECK(Tx && Rx && Tx->Build(1, Rows, One - 1) == E::Budget);
    CHECK(Tx->Build(1, Values(9)) == E::Capacity && !Tx->Outstanding());
    CHECK(Tx->Build(1, Values(1, 33)) == E::Capacity);
    std::array<FBytes, 4> Batch;
    for (std::size_t I = 0; I < Batch.size(); ++I)
    {
        CHECK(Tx->Build(1, Rows, One) == E::Success);
        Batch[I] = Copy(Tx->Packet());
        CHECK(Batch[I].size() == One && Tx->Staged().Records.size() == I + 1);
        CHECK(!Tx->Staged().Complete && Tx->Staged().Base == I);
    }
    CHECK(Tx->Build(1, Rows, One) == E::WindowFull);
    CHECK(Rx->Stage(Batch[1]) == E::BasePending && Rx->Ack().empty());
    CHECK(Rx->Stage(Tx->Retry()) == E::Success && Rx->Commit() == E::Success);
    CHECK(Rx->Stage(Batch.back()) == E::BasePending && Rx->Current().Sequence == 1);
    for (std::size_t I = 1; I < Batch.size(); ++I)
    {
        CHECK(Rx->Stage(Batch[I]) == E::Success && Rx->Commit() == E::Success);
    }
    CHECK(Rx->Stage(Tx->Retry()) == E::Stale && Tx->Acknowledge(Rx->Ack()) == E::Success);
    CHECK(Tx->Outstanding() == 0);

    // The lowest key changes on every step. The remaining keys still advance.
    for (std::size_t I = 4; I < Rows.size(); ++I)
    {
        Rows[0].Payload[0] = static_cast<std::byte>(I);
        CHECK(Tx->Build(I, Rows, One) == E::Success);
        Deliver(*Tx, *Rx);
        CHECK(Rx->Current().Records.size() == I + 1);
    }
    CHECK(!Rx->Current().Complete);
    CHECK(Tx->Build(8, Rows, One) == E::Success);
    Deliver(*Tx, *Rx);
    CHECK(Rx->Current().Complete);
    CheckRows(Rx->Current(), Rows);

    // Remove a key that was present in an unacknowledged write. Retrying
    // either a new packet or a saved frame must not reintroduce the key.
    Rows.back().Payload[0] = std::byte{88};
    CHECK(Tx->Build(9, Rows, One) == E::Success);
    const auto Old = Copy(Tx->Packet());
    Rows.pop_back();
    Rows.front().Payload[0] = std::byte{42};
    CHECK(Tx->Build(10, Rows, One) == E::Success && !Tx->Staged().Complete);
    CHECK(Tx->Outstanding() == 1 && Tx->Retry().size() == Header + Op);
    CHECK(Tx->Staged().Records.back().Key.Object == 7);
    Deliver(*Tx, *Rx);
    CHECK(Rx->Stage(Old) == E::Stale && Rx->Current().Records.size() == 7);

    Rows.resize(2);
    CHECK(Tx->Build(11, Rows, One) == E::Success && Tx->Staged().Full);
    Deliver(*Tx, *Rx);
    CHECK(Rx->Current().Records.size() == 1);
    CHECK(Tx->Build(11, Rows, One) == E::Success && Tx->Staged().Complete);
    Deliver(*Tx, *Rx);
    CheckRows(Rx->Current(), Rows);

    // A shrink can free the bytes for a lower-key growth. No published
    // intermediate image exceeds MaxStateBytes.
    Rows[1].Payload.resize(28);
    CHECK(Tx->Build(12, Rows) == E::Success);
    Deliver(*Tx, *Rx);
    std::swap(Rows[0].Payload, Rows[1].Payload);
    CHECK(Tx->Build(13, Rows, Header + Op + 28) == E::Success && !Tx->Staged().Complete);
    Deliver(*Tx, *Rx);
    CHECK(Rx->Current().Records[0].Payload.size() == 4 && Rx->Current().Records[1].Payload.size() == 4);
    CHECK(Tx->Build(13, Rows) == E::Success);
    Deliver(*Tx, *Rx);
    CheckRows(Rx->Current(), Rows);
    CHECK(Tx->Build(14, {}) == E::Success);
    Deliver(*Tx, *Rx);
    CHECK(Rx->Current().Records.empty() && Rx->Current().Complete);

    auto* Small = Service.CreateStream(Scope, {.MaxPacketBytes = One});
    CHECK(Small && Small->Build(1, Values(1, 5)) == E::Capacity);
    CHECK(Small->Build(1, Values(1, 4)) == E::Success);
    CHECK(Small->Build(2, Values(1, 5)) == E::Capacity && Small->Staged().Sequence == 1);
    Service.DestroyStream(Small);
    Service.DestroyStream(Rx);
    Service.DestroyStream(Tx);
}

void CheckWithdrawalAndLimits(IReplicationService& Service)
{
    constexpr FReplicationLimits Limits{16, 128, 1024, 3};
    auto* Tx = Service.CreateStream(Scope, Limits);
    auto* Rx = Service.CreateStream(Scope, Limits);
    auto Rows = Values(10);
    CHECK(Tx && Rx && Tx->Build(1, Rows) == E::Success);
    Deliver(*Tx, *Rx);

    // Fill the window while losing every ACK. A withdrawal supersedes all
    // retries even if the next budget can only hold a reset header.
    for (std::uint64_t Step = 2; Step < 5; ++Step)
    {
        Rows[0].Payload[1] ^= std::byte{1};
        CHECK(Tx->Build(Step, Rows) == E::Success);
        CHECK(Rx->Stage(Tx->Packet()) == E::Success && Rx->Commit() == E::Success);
    }
    const auto Before = Copy(Tx->Retry());
    const auto SkippedAck = Copy(Rx->Ack());
    CHECK(Tx->Build(5, Rows) == E::WindowFull);
    Rows.pop_back();
    CHECK(Tx->Build(5, Rows, Header) == E::Success && Tx->Outstanding() == 1);
    CHECK(Tx->Retry().size() == Header && Tx->Staged().Full && !Tx->Staged().Complete);
    CHECK(Rx->Stage(Tx->Retry()) == E::Success && Rx->Commit() == E::Success);
    CHECK(Rx->Current().Records.empty() && Rx->Stage(Before) == E::Stale);
    CHECK(Tx->Build(6, Rows, Header) == E::Budget && Tx->Current().Step == 1);
    // Revoking retransmission cannot erase evidence of an earlier apply.
    CHECK(Tx->Acknowledge(SkippedAck) == E::Success && Tx->Current().Step == 4);
    CHECK(Tx->Outstanding() == 1 && Tx->Retry().size() == Header);
    CHECK(Tx->Acknowledge(Rx->Ack()) == E::Success && !Tx->Outstanding());
    for (std::uint64_t Step = 6; Step <= 12; ++Step)
    {
        CHECK(Tx->Build(Step, Rows, Header + Op + 4) == E::Success);
        CHECK(Tx->Staged().Records.size() == 1);
        CHECK(Rx->Stage(Tx->Packet()) == E::Success && Rx->Commit() == E::Success);
        CHECK(Tx->Current().Step == 5);
        if (Step != 12)
        {
            const auto Removed = Tx->Staged().Records[0].Key;
            CHECK(std::erase_if(Rows, [&](const auto& Row) { return Row.Key == Removed; }) == 1);
        }
    }
    CHECK(Tx->Outstanding() == 1 && Rx->Stage(Tx->Retry()) == E::Duplicate);
    CHECK(Tx->Acknowledge(Rx->Ack()) == E::Success && Tx->Current().Step == 12);
    CHECK(Tx->Build(12, Rows) == E::Success);
    Deliver(*Tx, *Rx);
    CheckRows(Rx->Current(), Rows);

    // One large record blocks the allowance. Hot small keys cannot hide
    // the shortage indefinitely, and raising the allowance resumes in place.
    Rows = Values(3, 0);
    Rows[1].Payload.resize(16);
    CHECK(Tx->Build(13, Rows, Header + Op, true) == E::Success);
    Deliver(*Tx, *Rx);
    CHECK(!Tx->Current().Complete && Tx->Current().Records.size() == 1);
    for (std::uint64_t Step = 14; Step < 30; ++Step)
    {
        Rows[0].Payload.assign(1, static_cast<std::byte>(Step));
        CHECK(Tx->Build(Step, Rows, Header + Op + 1) == E::Budget);
        CHECK(!Tx->Outstanding() && Tx->Current().Step == 13);
    }
    CHECK(Tx->Build(30, Rows, Header + Op + 16) == E::Success);
    Deliver(*Tx, *Rx);
    CHECK(Rx->Current().Records[1].Payload.size() == 16);
    CHECK(Tx->Build(30, Rows) == E::Success);
    Deliver(*Tx, *Rx);
    CheckRows(Rx->Current(), Rows);
    Service.DestroyStream(Rx);
    Service.DestroyStream(Tx);

    // A peer with a shorter retained history rejects a valid but expired
    // baseline. A fresh full projection repairs the gap without an epoch swap.
    Tx = Service.CreateStream(Scope, Limits);
    Rx = Service.CreateStream(Scope, {.MaxInFlight = 1});
    CHECK(Tx && Rx && Tx->Build(1, Rows) == E::Success);
    Deliver(*Tx, *Rx);
    for (std::uint64_t Step = 2; Step <= 3; ++Step)
    {
        CHECK(Tx->Build(Step, Rows) == E::Success);
        CHECK(Rx->Stage(Tx->Packet()) == E::Success && Rx->Commit() == E::Success);
    }
    CHECK(Tx->Build(4, Rows) == E::Success && Rx->Stage(Tx->Packet()) == E::NeedFull);
    CheckRows(Rx->Current(), Rows); // progress-only frames share a live image
    CHECK(Rx->Current().Step == 3 && Tx->Build(4, Rows, Max, true) == E::Success);
    Deliver(*Tx, *Rx);
    CheckRows(Rx->Current(), Rows);
    Service.DestroyStream(Tx);
    Service.DestroyStream(Rx);
}

void CheckConfirmationHistory(IReplicationService& Service)
{
    constexpr FReplicationLimits Limits{.MaxInFlight = 3};
    auto* Tx = Service.CreateStream(Scope, Limits);
    auto* Rx = Service.CreateStream(Scope, Limits);
    auto Rows = Values(4);
    CHECK(Tx && Rx && Tx->Build(1, Rows) == E::Success);
    Deliver(*Tx, *Rx);
    std::array<FBytes, 4> Acks;
    for (std::uint32_t I = 0; I != Acks.size(); ++I)
    {
        ++Rows.back().Key.Generation;
        CHECK(Tx->Build(2 + I, Rows) == E::Success);
        CHECK(Tx->Outstanding() == 1 && Same(Tx->Packet(), Tx->Retry()));
        CHECK(Rx->Stage(Tx->Packet()) == E::Success && Rx->Commit() == E::Success);
        CheckRows(Rx->Current(), Rows);
        Acks[I] = Copy(Rx->Ack());
    }
    const auto Held = Copy(Tx->Retry());
    auto Wrong = Acks[1];
    Wrong.back() ^= std::byte{1};
    CHECK(Tx->Acknowledge(Acks[0]) == E::Stale); // history is bounded
    CHECK(Tx->Acknowledge(Wrong) == E::Invalid && Tx->Current().Step == 1);
    CHECK(Tx->Acknowledge(Acks[1]) == E::Success && Tx->Current().Step == 3);
    CHECK(Tx->Acknowledge(Acks[1]) == E::Duplicate);
    CHECK(Same(Tx->Retry(), Held) && Tx->Outstanding() == 1);

    // A delayed confirmation gives a usable reference, never retry rights.
    ++Rows.back().Key.Generation;
    CHECK(Tx->Build(6, Rows, Header - 1) == E::Budget && Same(Tx->Packet(), Held));
    CHECK(Tx->Build(6, Rows, Header + 2 * Op + 4) == E::Success);
    CHECK(Tx->Staged().Base == 3 && Tx->Staged().Complete && Tx->Outstanding() == 1);
    const auto Latest = Copy(Tx->Packet());
    CHECK(Tx->Build(7, Rows) == E::Success && Tx->Outstanding() == 2);
    CHECK(Tx->Acknowledge(Acks[3]) == E::Success && Tx->Current().Step == 5);
    CHECK(Tx->Acknowledge(Acks[2]) == E::Stale);
    CHECK(Tx->Outstanding() == 2 && Same(Tx->Retry(), Latest));
    CHECK(Rx->Stage(Tx->Retry()) == E::Success && Rx->Commit() == E::Success);
    CHECK(Tx->Acknowledge(Rx->Ack()) == E::Success && Tx->Outstanding() == 1);
    CHECK(Same(Tx->Packet(), Tx->Retry()));
    Deliver(*Tx, *Rx);
    CheckRows(Tx->Current(), Rows);
    Service.DestroyStream(Rx);
    Service.DestroyStream(Tx);
}

void CheckMissingWithdrawnBase(IReplicationService& Service)
{
    constexpr auto Budget = Header + 2 * Op + 4;
    auto* Tx = Service.CreateStream(Scope);
    auto* Rx = Service.CreateStream(Scope);
    auto Rows = Values(12);
    CHECK(Tx && Rx && Tx->Build(1, Rows) == E::Success);
    Deliver(*Tx, *Rx);
    ++Rows[0].Key.Generation;
    CHECK(Tx->Build(2, Rows, Budget) == E::Success);
    const auto Lost = Copy(Tx->Packet());
    ++Rows[1].Key.Generation;
    CHECK(Tx->Build(3, Rows, Budget) == E::Success);
    CHECK(Tx->Staged().Base == 2 && Tx->Staged().Complete);
    CHECK(Tx->Outstanding() == 1 && Same(Tx->Retry(), Tx->Packet()));
    CHECK(Rx->Stage(Tx->Retry()) == E::NeedFull && !Rx->Staged().Sequence);
    CHECK(Rx->Current().Step == 1 && Tx->Acknowledge(Rx->Ack()) == E::Duplicate);
    for (std::size_t I = 0; I != Rows.size(); ++I)
    {
        CHECK(Tx->Build(3, Rows, Budget, I == 0) == E::Success);
        Deliver(*Tx, *Rx);
        CHECK(Rx->Stage(Lost) == E::Stale);
    }
    CheckRows(Rx->Current(), Rows);
    CHECK(Rx->Current().Complete);
    // The next ACK is delayed. A new revocation and two further changes
    // exceed one allowance. The preceding committed value must survive.
    Rows[0].Payload[0] = std::byte{77};
    CHECK(Tx->Build(4, Rows, Budget) == E::Success);
    CHECK(Rx->Stage(Tx->Packet()) == E::Success && Rx->Commit() == E::Success);
    const auto Prev = Rx->Current().Sequence;
    ++Rows[1].Key.Generation;
    Rows[2].Payload[0] = std::byte{88};
    CHECK(Tx->Build(5, Rows, Budget) == E::Success);
    CHECK(!Tx->Staged().Complete && Tx->Staged().Base == Prev && Tx->Outstanding() == 1);
    Deliver(*Tx, *Rx);
    CHECK(Rx->Current().Records[0].Payload[0] == std::byte{77});
    CHECK(Tx->Build(5, Rows, Max) == E::Success);
    Deliver(*Tx, *Rx);
    CheckRows(Rx->Current(), Rows);
    Service.DestroyStream(Tx);
    Service.DestroyStream(Rx);
}

// A cheaper ACK delta can still undo a stable value supplied by the tail.
// Alternate membership so the old anchor wins on every other projection.
void CheckStableValue(IReplicationService& Service)
{
    constexpr FReplicationLimits Limits{3, 96, 4096, 8};
    for (const auto Delay : {1u, 2u})
    {
        auto* Tx = Service.CreateStream(Scope, Limits);
        auto* Rx = Service.CreateStream(Scope, Limits);
        auto Rows = Values(3, 32);
        for (auto& Row : Rows) { Row.Payload.assign(32, std::byte{1}); }
        Rows.back().Key.Object = 100000;
        CHECK(Tx && Rx && Tx->Build(0, Rows) == E::Success);
        Deliver(*Tx, *Rx);
        Rows.back().Payload[0] = std::byte{77};
        Rows.back().Priority = 1;
        std::array<FBytes, 2> Acks;
        for (unsigned Step = 1; Step <= 512; ++Step)
        {
            auto& Ack = Acks[Step % Delay];
            if (Step > Delay) { CHECK(Tx->Acknowledge(Ack) == E::Success); }
            Rows[0].Key.Object = Step % 2 ? 2 : 1;
            Rows[1].Key.Object = Step + 2;
            Rows[1].Priority = Step > 1 ? 2 : 0;
            CHECK(Tx->Build(Step, Rows, Header + 3 * Op + 32) == E::Success);
            CHECK(Rx->Stage(Tx->Packet()) == E::Success && Rx->Commit() == E::Success);
            Ack = Copy(Rx->Ack());
            const auto View = Rx->Current().Records;
            CHECK(!View.empty() && View.back().Key == Rows.back().Key);
            CHECK(Same(View.back().Payload, Rows.back().Payload));
        }
        Service.DestroyStream(Tx);
        Service.DestroyStream(Rx);
    }
}

void CheckPriority(IReplicationService& Service)
{
    constexpr FReplicationLimits Limits{4, 64, 512, 3};
    constexpr auto One = Header + Op + 16;
    auto* Tx = Service.CreateStream(Scope, Limits);
    auto* Rx = Service.CreateStream(Scope, Limits);
    auto* Control = Service.CreateStream(Scope, Limits);
    CHECK(Tx && Rx && Control);

    // The first key is a distant tree. Both keys remain authorized when only
    // the boss action fits beside the budget header.
    auto Scene = Values(2, 1);
    auto& Tree = Scene[0];
    auto& Boss = Scene[1];
    Tree.Payload.resize(16);
    const auto Plain = Scene;
    Boss.Priority = (std::numeric_limits<std::uint32_t>::max)();
    CHECK(Scene == Plain);
    CHECK(Control->Build(1, Plain) == E::Success && Tx->Build(1, Scene) == E::Success);
    CHECK(Same(Control->Packet(), Tx->Packet()));
    CheckRows(Tx->Staged(), Plain);
    Deliver(*Tx, *Rx);
    CHECK(Tx->Build(1, Plain) == E::Unchanged && Tx->Build(1, Scene) == E::Unchanged);
    Service.DestroyStream(Control);

    Tree.Payload[0] = std::byte{55};
    FBytes First;
    for (unsigned Step = 2; Step <= 4; ++Step)
    {
        Boss.Payload[0] = static_cast<std::byte>(Step + 30);
        const FReplicationRow Borrowed[]{{Boss.Key, Boss.Payload, Boss.Priority}, {Tree.Key, Tree.Payload}};
        CHECK((Step == 2 ? Tx->BuildRows(Step, Borrowed, One) : Tx->Build(Step, Scene, One)) == E::Success);
        if (Step == 2) { First = Copy(Tx->Packet()); }
        CHECK(Same(Tx->Retry(), First));
        CHECK(Rx->Stage(Tx->Packet()) == E::Success && Rx->Commit() == E::Success);
        CHECK(!Rx->Current().Complete && Rx->Current().Records.size() == 2);
        CheckRows(Rx->Current(), {Plain[0], Boss});
        CheckRows(Tx->Staged(), {Plain[0], Boss});
    }
    // Delayed ACK, failed attempts and replays cannot use up the fair turn.
    Boss.Payload[0] = std::byte{77};
    CHECK(Tx->Build(5, Scene, One) == E::WindowFull && Rx->Stage(Tx->Retry()) == E::Stale);
    CHECK(Tx->Acknowledge(Rx->Ack()) == E::Success);
    for (unsigned Attempt = 0; Attempt < 5; ++Attempt)
    {
        CHECK(Tx->Build(5, Scene, One - 1) == E::Budget && !Tx->Outstanding());
    }
    CHECK(Tx->Build(5, Scene, One) == E::Success && Tx->Packet().size() == One);
    Deliver(*Tx, *Rx);
    CHECK(Same(Rx->Current().Records[0].Payload, Tree.Payload));
    CHECK(!Same(Rx->Current().Records[1].Payload, Boss.Payload));
    CHECK(Tx->Build(5, Scene, One) == E::Success);
    Deliver(*Tx, *Rx);
    CheckRows(Rx->Current(), Scene);

    // Even the highest priority cannot keep a withdrawn key in the retry
    // window or precede its removal with another write.
    Tree.Priority = Boss.Priority;
    Tree.Payload[0] = std::byte{66};
    CHECK(Tx->Build(6, Scene, One) == E::Success);
    const auto Revoked = Copy(Tx->Packet());
    Boss.Payload[0] = std::byte{78};
    CHECK(Tx->Build(7, std::span{&Boss, 1}, One) == E::Success);
    CHECK(Tx->Outstanding() == 1 && Tx->Retry().size() == Header + Op);
    Deliver(*Tx, *Rx);
    CHECK(!Rx->Current().Complete && Rx->Current().Records.size() == 1);
    CHECK(Rx->Current().Records.front().Key == Boss.Key && Rx->Stage(Revoked) == E::Stale);
    CHECK(Tx->Build(7, std::span{&Boss, 1}, One) == E::Success);
    Deliver(*Tx, *Rx);
    CheckRows(Rx->Current(), {Boss});
    Service.DestroyStream(Tx);
    Service.DestroyStream(Rx);
}

void CheckMovingKeys(IReplicationService& Service)
{
    // A moving observer replaces the highest key on every step. The low
    // key changes once. One removal and one write exactly fill the packet.
    constexpr FReplicationLimits Limits{2, 64, 256, 8};
    constexpr auto Budget = Header + 2 * Op + 32;
    for (const auto Delay : {1u, 5u})
    {
        for (const auto Priority : {0u, 1u})
        {
            auto* Tx = Service.CreateStream(Scope, Limits);
            auto* Rx = Service.CreateStream(Scope, Limits);
            auto Rows = Values(2, 32);
            CHECK(Tx && Rx && Tx->Build(0, Rows) == E::Success);
            Deliver(*Tx, *Rx);
            Rows[0].Payload[0] = std::byte{77};
            Rows[1].Priority = Priority;
            std::array<FBytes, 5> Acks;
            bool Updated = false;
            for (unsigned Step = 1; Step <= 128; ++Step)
            {
                auto& Ack = Acks[Step % Delay];
                if (Step > Delay) { CHECK(Tx->Acknowledge(Ack) == E::Success); }
                ++Rows[1].Key.Object;
                CHECK(Tx->Build(Step, Rows, Budget) == E::Success);
                CHECK(Rx->Stage(Tx->Packet()) == E::Success && Rx->Commit() == E::Success);
                Ack = Copy(Rx->Ack());
                const auto View = Rx->Current().Records;
                CHECK(!View.empty() && View.front().Key == Rows.front().Key);
                CHECK(View.size() == 1 || View.back().Key == Rows.back().Key);
                const bool Fresh = Same(View.front().Payload, Rows.front().Payload);
                CHECK(Fresh || (!Updated && Step < 4));
                Updated = Fresh;
                if (Step > 4) { CHECK(Rx->Current().Complete && View.size() == 2); }
            }
            Service.DestroyStream(Tx);
            Service.DestroyStream(Rx);
        }
    }

    // Even if the next key disappears, an increasing stream of newcomers
    // cannot postpone wrapping back to the first key indefinitely.
    auto* Tx = Service.CreateStream(Scope);
    auto* Rx = Service.CreateStream(Scope);
    auto Rows = Values(3, 32);
    CHECK(Tx && Rx && Tx->Build(0, Rows) == E::Success);
    Deliver(*Tx, *Rx);
    for (unsigned Step = 1; Step <= 64; ++Step)
    {
        Rows[0].Payload[0] = static_cast<std::byte>(Step + 10);
        Rows[1].Payload[0] = static_cast<std::byte>(Step + 10);
        ++Rows[2].Key.Object;
        CHECK(Tx->Build(Step, Rows, Budget) == E::Success);
        Deliver(*Tx, *Rx);
        const auto View = Rx->Current().Records;
        CHECK(View.size() >= 2);
        const auto I = (Step - 1) % 2;
        CHECK(Same(View[I].Payload, Rows[I].Payload));
    }
    Service.DestroyStream(Tx);
    Service.DestroyStream(Rx);
}

void CheckInsertedKeys(IReplicationService& Service)
{
    // Two changing keys move through a gap below a fixed high key. Merely
    // bounding a range lets every newcomer enter ahead of that waiting key.
    constexpr FReplicationLimits Limits{3, 96, 256, 8};
    constexpr auto Budget = Header + 2 * Op + 32;
    for (const auto Delay : {1u, 5u})
    {
        for (const auto Priority : {0u, 1u})
        {
            auto* Tx = Service.CreateStream(Scope, Limits);
            auto* Rx = Service.CreateStream(Scope, Limits);
            auto Rows = Values(3, 32);
            Rows.back().Key.Object = std::uint64_t{1} << 62;
            CHECK(Tx && Rx && Tx->Build(0, Rows) == E::Success);
            Deliver(*Tx, *Rx);
            Rows.back().Payload[0] = std::byte{77};
            Rows[0].Priority = Rows[1].Priority = Priority;
            std::array<FBytes, 5> Acks;
            bool Updated = false;
            for (unsigned Step = 1; Step <= 128; ++Step)
            {
                auto& Ack = Acks[Step % Delay];
                if (Step > Delay) { CHECK(Tx->Acknowledge(Ack) == E::Success); }
                ++Rows[0].Key.Object;
                ++Rows[1].Key.Object;
                CHECK(Tx->Build(Step, Rows, Budget) == E::Success && Tx->Packet().size() <= Budget);
                CHECK(Rx->Stage(Tx->Packet()) == E::Success && Rx->Commit() == E::Success);
                Ack = Copy(Rx->Ack());
                const auto View = Rx->Current().Records;
                CHECK(!View.empty() && View.back().Key == Rows.back().Key);
                const bool Fresh = Same(View.back().Payload, Rows.back().Payload);
                CHECK(Fresh || (!Updated && Step < (Priority ? 12u : 3u)));
                Updated = Fresh;
            }
            Service.DestroyStream(Tx);
            Service.DestroyStream(Rx);
        }
    }

    // A failed attempt preserves the old round. Its final write and the
    // first write of the new round can still share the next packet.
    auto* Tx = Service.CreateStream(Scope);
    auto* Rx = Service.CreateStream(Scope);
    auto Rows = Values(3, 32);
    CHECK(Tx && Rx && Tx->Build(0, Rows) == E::Success);
    Deliver(*Tx, *Rx);
    Rows[0].Payload[0] = Rows[2].Payload[0] = std::byte{22};
    CHECK(Tx->Build(1, Rows, Budget) == E::Success);
    Deliver(*Tx, *Rx);
    Rows[0].Payload[0] = Rows[1].Payload[0] = Rows[2].Payload[0] = std::byte{33};
    CHECK(Tx->Build(2, Rows, Header + Op + 31) == E::Budget && !Tx->Outstanding());
    CHECK(Tx->Build(2, Rows, Header + 2 * (Op + 32)) == E::Success);
    Deliver(*Tx, *Rx);
    const auto View = Rx->Current().Records;
    CHECK(View.size() == 3 && Same(View[2].Payload, Rows[2].Payload));
    CHECK(Same(View[0].Payload, Rows[0].Payload) && !Same(View[1].Payload, Rows[1].Payload));
    Service.DestroyStream(Tx);
    Service.DestroyStream(Rx);
}

void CheckReleaseOrder(IReplicationService& Service)
{
    // Releasing one byte per batch could delay the growth for 550 steps.
    // Reversing the key order must not change the number of batches.
    constexpr FReplicationLimits Limits{3, 2201, 4096, 3};
    for (const auto SmallRelease : {1u, 2u})
    {
        for (const auto Priority : {0u, 9u})
        {
            auto* Tx = Service.CreateStream(Scope, Limits);
            auto* Rx = Service.CreateStream(Scope, Limits);
            auto Rows = Values(3, 1100);
            Rows[0].Payload.resize(1);
            CHECK(Tx && Rx && Tx->Build(0, Rows) == E::Success);
            Deliver(*Tx, *Rx);
            Rows[0].Payload.resize(551);
            Rows[SmallRelease].Priority = Priority;
            Rows[3 - SmallRelease].Payload.resize(550);
            const unsigned Due = Priority ? 5 : 2;
            for (unsigned Step = 1; Step <= Due; ++Step)
            {
                Rows[SmallRelease].Payload.resize(1100 - Step);
                CHECK(Tx->Build(Step, Rows, 1200) == E::Success);
                Deliver(*Tx, *Rx);
            }
            CHECK(Same(Rx->Current().Records[0].Payload, Rows[0].Payload));
            Service.DestroyStream(Tx);
            Service.DestroyStream(Rx);
        }
    }
}

void CheckCapacityRotation(IReplicationService& Service)
{
    // The total target fits exactly. The two active rows swap their sizes
    // every step. An equal-size update must not pass a blocked growth forever.
    constexpr FReplicationLimits Limits{3, 19, 256, 2};
    constexpr auto One = Header + Op + 9;
    constexpr unsigned Steps = 128;
    for (const unsigned UrgentFrom : {Steps + 1, 1u, 2u})
    {
        auto* Tx = Service.CreateStream(Scope, Limits);
        auto* Rx = Service.CreateStream(Scope, Limits);
        auto Rows = Values(3, 9);
        Rows[0].Payload.resize(1);
        CHECK(Tx && Rx && Tx->Build(0, Rows) == E::Success);
        Deliver(*Tx, *Rx);
        Rows[0].Payload.resize(9);
        const auto Due = UrgentFrom == 1 ? 5u : 2u;
        for (unsigned Step = 1; Step <= Steps; ++Step)
        {
            const auto Large = 2 - Step % 2;
            const auto Small = 3 - Large;
            Rows[Large].Payload.assign(9, static_cast<std::byte>(Step + 10));
            Rows[Small].Payload.assign(1, static_cast<std::byte>(Step + 20));
            Rows[Large].Priority = Step >= UrgentFrom ? 99 : 0;
            Rows[Small].Priority = 0;
            if (Step == Due)
            {
                // Neither a transient budget failure nor suddenly mixed
                // priorities can hand the freed capacity back to the hot row.
                CHECK(Tx->Build(Step, Rows, One - 1) == E::Budget && !Tx->Outstanding());
            }
            CHECK(Tx->Build(Step, Rows, One) == E::Success);
            Deliver(*Tx, *Rx);
            const auto View = Rx->Current().Records;
            CHECK(View.size() == 3);
            CHECK(View[0].Payload.size() + View[1].Payload.size() + View[2].Payload.size() <= 19);
            if (Step >= Due) { CHECK(Same(View[0].Payload, Rows[0].Payload)); }
        }
        Service.DestroyStream(Tx);
        Service.DestroyStream(Rx);
    }

    // Two writes fit per packet. The blocked row is second, never first,
    // if the cursor skips over it to service the next equal-size write.
    constexpr FReplicationLimits PairLimits{5, 37, 256, 2};
    auto* Tx = Service.CreateStream(Scope, PairLimits);
    auto* Rx = Service.CreateStream(Scope, PairLimits);
    auto Rows = Values(5, 9);
    Rows[1].Payload.resize(1);
    CHECK(Tx && Rx && Tx->Build(0, Rows) == E::Success);
    Deliver(*Tx, *Rx);
    Rows[1].Payload.resize(9);
    for (unsigned Step = 1; Step <= 3; ++Step)
    {
        for (unsigned I : {0u, 2u, 3u, 4u})
        {
            const auto Size = I == (Step % 2 ? 4u : 2u) ? 1u : 9u;
            Rows[I].Payload.assign(Size, static_cast<std::byte>(Step + 20));
        }
        CHECK(Tx->Build(Step, Rows, Header + 2 * (Op + 9)) == E::Success);
        Deliver(*Tx, *Rx);
    }
    CHECK(Same(Rx->Current().Records[1].Payload, Rows[1].Payload));
    Service.DestroyStream(Tx);
    Service.DestroyStream(Rx);
}

void CheckPriorityRotation(IReplicationService& Service)
{
    constexpr std::size_t Count = 9;
    auto* Tx = Service.CreateStream(Scope);
    auto* Rx = Service.CreateStream(Scope);
    auto Scene = Values(Count, 1);
    Scene[0].Payload.resize(16);
    Scene[2].Priority = 3;
    Scene[7].Priority = Scene[8].Priority = 9;
    CHECK(Tx && Rx && Tx->Build(0, Scene) == E::Success);
    Deliver(*Tx, *Rx);
    std::array<std::size_t, Count> Last{};
    std::size_t Urgent = 0;
    // Every key changes each time. Both highest-score keys get turns and
    // every other key progresses within four complete key rotations.
    for (std::size_t Step = 1; Step <= 4 * Count * 5; ++Step)
    {
        for (auto& Row : Scene) { Row.Payload[0] = static_cast<std::byte>(Step + 10); }
        CHECK(Tx->Build(Step, Scene, Header + Op + 16) == E::Success);
        Deliver(*Tx, *Rx);
        const auto Expected = Step % 4 ? 7 + (Urgent++ % 2) : (Step / 4 - 1) % Count;
        CHECK(!Rx->Current().Complete);
        const auto Rows = Rx->Current().Records;
        CHECK(Rows.size() == Count);
        for (std::size_t I = 0; I < Count; ++I)
        {
            CHECK((Rows[I].Payload[0] == Scene[I].Payload[0]) == (I == Expected));
            if (I == Expected) { Last[I] = Step; }
            CHECK(Step - Last[I] < 4 * Count);
        }
    }
    // Several items can fit. Select the top three scores and encode them
    // in key order. The middle tier must beat unscored keys.
    auto Top = Values(Count, 1);
    Top[2].Priority = 3;
    Top[7].Priority = Top[8].Priority = 9;
    CHECK(Tx->Build(181, Top, Header + 3 * (Op + 1), true) == E::Success);
    Deliver(*Tx, *Rx);
    CheckRows(Rx->Current(), {Top[2], Top[7], Top[8]});
    Service.DestroyStream(Tx);
    Service.DestroyStream(Rx);

    // An urgent growth cannot exceed the state cap. A lower-priority shrink
    // must be allowed to free room first.
    constexpr FReplicationLimits Tight{2, 16, Header + 2 * Op + 16, 2};
    Tx = Service.CreateStream(Scope, Tight);
    Rx = Service.CreateStream(Scope, Tight);
    auto Swapped = Values(2, 2);
    Swapped[1].Payload.resize(14);
    CHECK(Tx && Rx && Tx->Build(0, Swapped) == E::Success);
    Deliver(*Tx, *Rx);
    Swapped[0].Priority = 99;
    Swapped[0].Payload.resize(14);
    CHECK(Tx->Build(1, Swapped) == E::Capacity && !Tx->Outstanding());
    Swapped[1].Payload.resize(2);
    CHECK(Tx->Build(1, Swapped, Header + Op + 14) == E::Success);
    Deliver(*Tx, *Rx);
    CHECK(!Tx->Current().Complete && Rx->Current().Records[0].Payload.size() == 2);
    CHECK(Rx->Current().Records[1].Payload.size() == 2);
    CHECK(Tx->Build(1, Swapped, Header + Op + 14) == E::Success);
    Deliver(*Tx, *Rx);
    CheckRows(Rx->Current(), Swapped);
    Service.DestroyStream(Tx);
    Service.DestroyStream(Rx);

    // Alternating hot rows can reclaim exactly the space a cold growth
    // needs. Keep the fair turn until that growth can use the freed bytes.
    constexpr FReplicationLimits FullStore{3, 19, 256, 2};
    Tx = Service.CreateStream(Scope, FullStore);
    Rx = Service.CreateStream(Scope, FullStore);
    auto Contended = Values(3, 9);
    Contended[0].Payload.resize(1);
    Contended[1].Priority = 99;
    CHECK(Tx && Rx && Tx->Build(0, Contended) == E::Success);
    Deliver(*Tx, *Rx);
    Contended[0].Payload.resize(9);
    Contended[2].Payload.resize(1);
    for (std::size_t Step = 1; Step <= 4; ++Step)
    {
        Contended[1].Payload[0] ^= std::byte{1};
        CHECK(Tx->Build(Step, Contended, Header + Op + 9) == E::Success);
        Deliver(*Tx, *Rx);
    }
    CHECK(Rx->Current().Records[2].Payload.size() == 1);
    std::swap(Contended[1].Payload, Contended[2].Payload);
    std::swap(Contended[1].Priority, Contended[2].Priority);
    CHECK(Tx->Build(5, Contended, Header + Op + 9) == E::Success);
    Deliver(*Tx, *Rx);
    CHECK(Rx->Current().Records[0].Payload.size() == 9 && Rx->Current().Records[2].Payload.size() == 1);
    CHECK(Tx->Build(5, Contended) == E::Success);
    Deliver(*Tx, *Rx);
    for (std::uint64_t Step = 6; Step < 12; ++Step)
    {
        CHECK(Tx->BuildRows(Step, Tx->Current().Records) == E::Success);
        CHECK(Tx->Packet().size() == Header);
        Deliver(*Tx, *Rx);
        CheckRows(Tx->Current(), Contended);
        CheckRows(Rx->Current(), Contended);
    }
    Service.DestroyStream(Tx);
    Service.DestroyStream(Rx);
}

// Mutate public MRP1 fixtures and refresh their envelope checksum to exercise
// the decoder beyond simple corruption checks.
void Retag(FBytes& Packet)
{
    std::uint64_t Tag = 14695981039346656037ull;
    for (std::size_t I = 0; I < Packet.size() - 8; ++I)
    {
        Tag = (Tag ^ std::to_integer<unsigned>(Packet[I])) * 1099511628211ull;
    }
    for (std::size_t I = 0; I < 8; ++I)
    {
        Packet[Packet.size() - 8 + I] = static_cast<std::byte>((Tag >> (I * 8)) & 255u);
    }
}

void CheckWire(IReplicationService& Service)
{
    auto* Tx = Service.CreateStream(Scope);
    auto* Rx = Service.CreateStream(Scope);
    auto Rows = Values(2);
    CHECK(Tx && Rx && Tx->Build(2, Rows) == E::Success);
    const auto Good = Copy(Tx->Packet());
    CHECK(Good.size() == Header + 2 * (Op + 4) && Rx->Stage(Good) == E::Success);
    for (std::size_t I = 0; I < Good.size(); ++I)
    {
        CHECK(Rx->Stage(FBuffer{Good}.first(I)) == E::Invalid);
        auto Bad = Good;
        Bad[I] ^= std::byte{1};
        CHECK(Rx->Stage(Bad) == E::Invalid);
        CHECK(!Rx->Current().Sequence && Rx->Ack().empty());
    }
    CheckRows(Rx->Staged(), Rows);
    Rx->Discard();
    auto Reject = [&](FBytes Bad)
    {
        Retag(Bad);
        CHECK(Rx->Stage(Bad) == E::Invalid);
        CHECK(!Rx->Staged().Sequence && !Rx->Current().Sequence && Rx->Ack().empty());
    };
    for (const auto Offset : {0, 4, 36, 52, 60, 68, 72, 80, 84, 88})
    {
        auto Bad = Good;
        Bad[Offset] ^= std::byte{1};
        Reject(std::move(Bad));
    }
    auto Bad = Good;
    Bad[4] |= std::byte{8}; // an empty base has no retired predecessor
    Reject(Bad);
    Bad = Good;
    Bad[96] = std::byte{1}; // duplicate key
    Reject(Bad);
    Bad[104] = std::byte{2}; // concurrent generations
    Reject(Bad);
    Bad = Good;
    Bad.insert(Bad.end() - 8, std::byte{0});
    Reject(Bad);
    Bad = Good;
    std::fill_n(Bad.begin() + 88, 4, std::byte{255});
    Bad.erase(Bad.begin() + 92, Bad.begin() + 96); // remove missing key in full image
    Reject(Bad);
    auto* Limited = Service.CreateStream(Scope, {.MaxStateBytes = 7});
    CHECK(Limited && Limited->Stage(Good) == E::Capacity && !Limited->Staged().Sequence);
    Service.DestroyStream(Limited);

    // Same identifiers and sequence, different baseline contents.
    auto* Fork = Service.CreateStream(Scope);
    auto Other = Rows;
    Other[0].Payload.clear();
    CHECK(Fork && Fork->Build(2, Other) == E::Success);
    Deliver(*Tx, *Rx);
    CHECK(Fork->Acknowledge(Rx->Ack()) == E::Invalid);
    CHECK(Rx->Stage(Fork->Packet()) == E::Invalid);
    auto* Diverged = Service.CreateStream(Scope);
    CHECK(Diverged);
    Deliver(*Fork, *Diverged);
    CHECK(Tx->Build(3, {}) == E::Success);
    CHECK(Diverged->Stage(Tx->Packet()) == E::NeedFull);
    CheckRows(Diverged->Current(), Other);
    CHECK(Tx->Build(3, Rows, Max, true) == E::Success);
    Deliver(*Tx, *Diverged);
    CheckRows(Diverged->Current(), Rows);
    Service.DestroyStream(Fork);
    Service.DestroyStream(Diverged);
    Service.DestroyStream(Tx);
    Service.DestroyStream(Rx);
}

FRecords Freeze(FReplicationView View)
{
    FRecords Out;
    for (const auto& Row : View.Records) { Out.push_back({Row.Key, Copy(Row.Payload)}); }
    return Out;
}

void CheckLoss(IReplicationService& Service, bool Prioritize)
{
    constexpr std::size_t Count = 48;
    constexpr FReplicationLimits Limits{Count, 1024, 4096, 7};
    auto* Tx = Service.CreateStream(Scope, Limits);
    auto* Rx = Service.CreateStream(Scope, Limits);
    CHECK(Tx && Rx);

    struct FEvent
    {
        FBytes Packet;
        FRecords Image;
        std::uint64_t Sequence;
        std::uint64_t Step;
    };
    std::vector<FEvent> Transit;
    std::vector<FBytes> Acks;
    FRecords World = Values(Count, 8);
    std::array<bool, Count> Hidden{};
    std::mt19937 Random{821};
    bool Recover = false;
    std::size_t Rejected = 0, Applied = 0, Missing = 0, Superseded = 0;
    for (std::uint64_t Step = 1; Step <= 4000; ++Step)
    {
        const auto Change = Random() % Count;
        World[Change].Payload[Random() % 8] ^= std::byte{1};
        if (Prioritize) { World[Change].Priority = static_cast<std::uint32_t>(Step % 4); }
        if (Step % 6 == 0) { Hidden[Change] = !Hidden[Change]; }
        if (Step % 17 == 0) { ++World[Change].Key.Generation; }
        FRecords Visible;
        for (std::size_t I = 0; I < Count; ++I)
        {
            if (!Hidden[I]) { Visible.push_back(World[I]); }
        }
        const auto Allowance = Header + (Op + 8) * (1 + Random() % 6);
        const auto Result = Tx->Build(Step, Visible, Allowance, Recover);
        CHECK(Result == E::Success || Result == E::WindowFull);
        CHECK(Tx->Outstanding() <= Limits.MaxInFlight);
        Recover = Result == E::WindowFull;
        if (Result == E::Success)
        {
            const auto Sent = Tx->Staged();
            CHECK(Tx->Packet().size() <= Allowance && Sent.Step == Step);
            for (const auto& Row : Sent.Records)
            {
                CHECK(Row.Key.Object && Row.Key.Object <= Count);
                const auto I = Row.Key.Object - 1;
                CHECK(!Hidden[I] && Row.Key == World[I].Key);
            }
            if (Sent.Complete) { CheckRows(Sent, Visible); }
            if (Random() % 5 != 0)
            {
                Transit.push_back({Copy(Tx->Packet()), Freeze(Sent), Sent.Sequence, Step});
            }
        }
        if (!Transit.empty() && (Transit.size() > 7 || Random() % 4))
        {
            const auto Index = Random() % Transit.size();
            auto Event = std::move(Transit[Index]);
            Transit.erase(Transit.begin() + static_cast<std::ptrdiff_t>(Index));
            const auto Before = Rx->Current().Sequence;
            const auto Status = Rx->Stage(Event.Packet);
            if (Status == E::Success)
            {
                CHECK(Event.Sequence > Before && Rx->Staged().Step == Event.Step);
                CheckRows(Rx->Staged(), Event.Image);
                if (Random() % 8 == 0)
                {
                    Rx->Discard();
                    CHECK(Rx->Current().Sequence == Before);
                    ++Rejected;
                }
                else
                {
                    CHECK(Rx->Commit() == E::Success);
                    CheckRows(Rx->Current(), Event.Image);
                    CHECK(Rx->Stage(Event.Packet) == E::Duplicate);
                    ++Applied;
                }
            }
            else
            {
                CHECK(Rx->Current().Sequence == Before);
                if (Status == E::NeedFull || Status == E::BasePending) { ++Missing; Recover = true; }
                else { CHECK(Status == E::Stale); ++Superseded; }
            }
            if (!Rx->Ack().empty() && Random() % 3) { Acks.push_back(Copy(Rx->Ack())); }
        }
        if (!Acks.empty() && (Acks.size() > 4 || Random() % 2))
        {
            const auto Index = Random() % Acks.size();
            const auto AckResult = Tx->Acknowledge(Acks[Index]);
            CHECK(AckResult == E::Success || AckResult == E::Stale || AckResult == E::Duplicate);
            Acks.erase(Acks.begin() + static_cast<std::ptrdiff_t>(Index));
            CHECK(Tx->Current().Sequence <= Rx->Current().Sequence);
            if (Tx->Current().Sequence == Rx->Current().Sequence) { CheckRows(Tx->Current(), Freeze(Rx->Current())); }
        }
    }
    CHECK(Rejected && Applied && Missing && Superseded);
    // No more loss, one record per allowance. The complete projection must
    // converge in at most Count packets, independent of the previous window.
    for (std::size_t I = 0; I < Count; ++I)
    {
        CHECK(Tx->Build(4001, World, Header + Op + 8, I == 0) == E::Success);
        Deliver(*Tx, *Rx);
    }
    CHECK(Rx->Current().Complete && !Tx->Outstanding());
    CheckRows(Rx->Current(), World);
    Service.DestroyStream(Tx);
    Service.DestroyStream(Rx);
}

// Opt-in throughput probe. Time includes the state sender, receiver and
// application confirmation, not transport or world-specific projection.
void Measure(IReplicationService& Service)
{
    using FClock = std::chrono::steady_clock;
    constexpr std::size_t Count = 8192;
    constexpr std::size_t Samples = 512;
    constexpr std::size_t Size = 48;
    constexpr FReplicationLimits Limits{Count, Count * Size, 1024 * 1024, 16};
    auto* Tx = Service.CreateStream(Scope, Limits);
    auto* Rx = Service.CreateStream(Scope, Limits);
    auto ValuesByKey = Values(Count, Size);
    std::vector<FReplicationRow> Rows;
    for (const auto& Record : ValuesByKey) { Rows.push_back({Record.Key, Record.Payload}); }
    CHECK(Tx && Rx && Tx->BuildRows(0, Rows) == E::Success);
    const auto Full = Tx->Packet().size();
    Deliver(*Tx, *Rx);
    const auto Begin = FClock::now();
    for (std::size_t I = 0; I < Samples; ++I) { CHECK(Tx->BuildRows(0, Rows) == E::Unchanged); }
    const auto Idle = FClock::now();
    std::size_t SparseBytes = 0;
    for (std::size_t I = 1; I <= Samples; ++I)
    {
        ValuesByKey[I].Payload[2] ^= std::byte{1};
        CHECK(Tx->BuildRows(I, Rows) == E::Success);
        SparseBytes += Tx->Packet().size();
        Deliver(*Tx, *Rx);
    }
    const auto Sparse = FClock::now();
    for (std::size_t I = 1; I <= Samples / 8; ++I)
    {
        CHECK(Tx->BuildRows(Samples + I, Rows, Max, true) == E::Success);
        Deliver(*Tx, *Rx);
    }
    const auto End = FClock::now();
    CheckRows(Rx->Current(), ValuesByKey);
    using FUs = std::chrono::duration<double, std::micro>;
    std::printf("rows=%zu payload=%zu iterations=%zu idle_us=%.2f sparse_us=%.2f full_us=%.2f "
        "sparse_bytes=%zu full_bytes=%zu ack_bytes=%zu\n", Count, Size, Samples,
        FUs(Idle - Begin).count() / Samples, FUs(Sparse - Idle).count() / Samples,
        FUs(End - Sparse).count() / (Samples / 8), SparseBytes / Samples, Full, KReplicationAckBytes);
    Service.DestroyStream(Tx);
    Service.DestroyStream(Rx);
}
} // namespace

int main(int Argc, char** Argv)
{
    FServiceRegistry Registry;
    FModuleManager Manager(Registry);
    CHECK(Manager.InstallBatch(Plugins, std::filesystem::current_path()));
    auto Service = Registry.Acquire<IReplicationService>();
    CHECK(Service);
    CheckStreams(*Service);
    CheckObservers(*Service);
    CheckPipelining(*Service);
    CheckRetrySelection(*Service);
    CheckBudget(*Service);
    CheckWithdrawalAndLimits(*Service);
    CheckConfirmationHistory(*Service);
    CheckMissingWithdrawnBase(*Service);
    CheckStableValue(*Service);
    CheckPriority(*Service);
    CheckMovingKeys(*Service);
    CheckInsertedKeys(*Service);
    CheckReleaseOrder(*Service);
    CheckCapacityRotation(*Service);
    CheckPriorityRotation(*Service);
    CheckWire(*Service);
    CheckLoss(*Service, false);
    CheckLoss(*Service, true);
    if (Argc == 2 && std::string_view{Argv[1]} == "--benchmark") { Measure(*Service); }

    auto* Active = Service->CreateStream(Scope);
    CHECK(Active && Active->Build(0, Values(1)) == E::Success);
    const auto Saved = Copy(Active->Packet());
    CHECK(Manager.BeginUninstall("Replication").IsPending());
    CHECK(!Registry.Acquire<IReplicationService>() && !Service->CreateStream(Scope));
    CHECK(Active->Build(1, {}) == E::Stopped && Same(Active->Packet(), Saved));
    CHECK(Active->Staged().Sequence == 1);
    Service->DestroyStream(Active);
    CHECK(Manager.Poll().IsPending());
    Service.Reset();
    CHECK(Manager.Wait() && !Registry.Count() && !Manager.InstalledCount());
    CHECK(Manager.InstallBatch(Plugins, std::filesystem::current_path()));
    Service = Registry.Acquire<IReplicationService>();
    CHECK(Service);
    auto* Reloaded = Service->CreateStream(Scope);
    CHECK(Reloaded && Reloaded->Stage(Saved) == E::Success && Reloaded->Commit() == E::Success);
    CheckRows(Reloaded->Current(), Values(1));
    Service->DestroyStream(Reloaded);
    Service.Reset();
    CHECK(Manager.UninstallAll() && !Registry.Count());
    return 0;
}
