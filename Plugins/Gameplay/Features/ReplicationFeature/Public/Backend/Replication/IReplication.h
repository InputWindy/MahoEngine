// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <Replication/ReplicationTypes.h>

#include <limits>

namespace Maho::Gameplay
{
// One unidirectional endpoint per scope. The first successful Build or Stage
// selects sender or receiver respectively. Inputs are borrowed synchronously.
// Views are borrowed until the next successful mutation or DestroyStream.
// Calls never throw. Rejected operations leave all published views intact.
class IReplicationStream
{
public:
    // Sender. Visible is the complete authorized projection in any order;
    // omit a key to withdraw it. To defer updates, keep the key and lower its
    // Priority. During contention at most three priority batches precede one
    // fair rotation. Increasing Step alone can publish progress.
    // On Success send Packet(). For !Staged().Complete give Build another
    // allowance. Each partial image is independently applied and acknowledged.
    // Budget and Capacity preserve the old window: withhold old packets when
    // permissions changed. Retry() is valid only while still authorized.
    // Pending states are not application-confirmed.
    // Outstanding counts replayable packets only. Withdrawing a key retires
    // previous retries, but bounded image history can still validate delayed
    // ACKs. An ACK never restores a retry. ForceFull discards both histories
    // of pending work, retaining monotonic sequence IDs and Current().
    [[nodiscard]] virtual EReplicationResult Build(std::uint64_t Step,
        std::span<const FReplicationRecord> Visible,
        std::size_t ByteBudget = (std::numeric_limits<std::size_t>::max)(),
        bool ForceFull = false) noexcept = 0;
    [[nodiscard]] virtual EReplicationResult BuildRows(std::uint64_t Step,
        std::span<const FReplicationRow> Visible,
        std::size_t ByteBudget = (std::numeric_limits<std::size_t>::max)(),
        bool ForceFull = false) noexcept = 0;
    [[nodiscard]] virtual std::span<const std::byte> Packet() const noexcept = 0;
    // The retryable suffix ends at Staged().Sequence and has no holes.
    // Offset zero is its oldest packet. Out-of-range queries return empty.
    [[nodiscard]] virtual std::span<const std::byte> Retry(std::size_t Offset = 0) const noexcept = 0;
    [[nodiscard]] virtual std::size_t Outstanding() const noexcept = 0;
    [[nodiscard]] virtual EReplicationResult Acknowledge(std::span<const std::byte> Ack) noexcept = 0;

    // Receiver. Only Success exposes a new candidate to apply. Commit after
    // domain acceptance (allocation-free). Discard to reject and allow retry.
    // Duplicate and Stale never reapply state. Resend Ack() for a lost ACK.
    // BasePending allows a retransmission. NeedFull requests a new projection
    // when the base is unavailable and retry cannot close the gap.
    [[nodiscard]] virtual EReplicationResult Stage(std::span<const std::byte> Packet) noexcept = 0;
    // Run Install exactly once with a valid staged candidate and no further
    // fallible stream work. A false result preserves both the current image
    // and its ACK. No reentry. The caller discards or retries the candidate.
    using FInstall = bool (*)(void*) noexcept;
    [[nodiscard]] virtual EReplicationResult Commit(FInstall Install = nullptr, void* Context = nullptr) noexcept = 0;
    virtual void Discard() noexcept = 0;
    [[nodiscard]] virtual std::span<const std::byte> Ack() const noexcept = 0;

    // Latest pending/candidate, and last application-confirmed image.
    [[nodiscard]] virtual FReplicationView Staged() const noexcept = 0;
    [[nodiscard]] virtual FReplicationView Current() const noexcept = 0;

protected:
    virtual ~IReplicationStream() = default;
};

// Logical module Replication. Serialize calls without reentry on the startup
// thread. Keep the service lease through DestroyStream. After RequestStop,
// existing borrowers may still inspect and destroy streams. Null on failure.
class IReplicationService
{
public:
    [[nodiscard]] virtual IReplicationStream* CreateStream(FReplicationScope Scope,
        FReplicationLimits Limits = {}) noexcept = 0;
    virtual void DestroyStream(IReplicationStream* Stream) noexcept = 0;

protected:
    virtual ~IReplicationService() = default;
};
} // namespace Maho::Gameplay
