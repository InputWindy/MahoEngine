// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <Replication/ReplicationTypes.h>
#include <array>
#include <deque>
#include <map>

namespace Maho::Gameplay
{
// One ordered lane per agreed scope. A reconnect may retain both ends.
// Recreating either journal requires a fresh epoch and business reconciliation.
// Driver-only, no reentry. All spans expire on mutation of their owner.
enum class ECommandLane : std::uint8_t { Input, Event };
enum class ECommandResult : std::uint8_t
{
    Success, Duplicate, Stale, WrongScope, Invalid, Conflict, WindowFull, Capacity
};

struct FCommandLimits
{
    std::size_t MaxPending = 64; // 1..64, matches the receipt window
    std::size_t MaxPayloadBytes = 4096;
    std::size_t MaxBufferedBytes = 64 * 1024; // encoded bytes including headers
};

struct FCommandView
{
    std::uint64_t Sequence = 0;
    std::uint64_t Step = 0;
    FReplicationKey Target{};
    std::uint64_t AuthorityEpoch = 0;
    std::span<const std::byte> Payload;
};

struct FCommandDecisions
{
    std::uint64_t First = 0;
    std::uint64_t Last = 0;
    std::uint64_t AcceptedMask = 0; // bit zero is Last. Zero bits are terminal rejections.
    [[nodiscard]] bool Accepted(std::uint64_t Sequence) const noexcept
    {
        return First && Sequence >= First && Sequence <= Last && Last - Sequence < 64 &&
            (AcceptedMask & (std::uint64_t{1} << (Last - Sequence))) != 0;
    }
};

inline constexpr std::size_t KCommandHeaderBytes = 80;
inline constexpr std::size_t KCommandReceiptBytes = 52;

class FCommandOutbox final
{
public:
    explicit FCommandOutbox(FReplicationScope Scope, FCommandLimits Limits = {}, ECommandLane Lane = ECommandLane::Input);
    FCommandOutbox(const FCommandOutbox&) = delete;
    FCommandOutbox& operator=(const FCommandOutbox&) = delete;
    [[nodiscard]] ECommandResult Submit(std::uint64_t Step, FReplicationKey Target,
        std::uint64_t AuthorityEpoch, std::span<const std::byte> Payload) noexcept;
    // Oldest unconfirmed first. Retry exactly these bytes on a new connection.
    [[nodiscard]] std::span<const std::byte> Packet(std::size_t Index = 0) const noexcept;
    [[nodiscard]] ECommandResult Confirm(std::span<const std::byte> Receipt, FCommandDecisions& NewlyDecided) noexcept;
    [[nodiscard]] std::uint64_t Confirmed() const noexcept { return Through; }
    [[nodiscard]] std::size_t Pending() const noexcept { return Queue.size(); }
    [[nodiscard]] std::size_t BufferedBytes() const noexcept { return Bytes; }
private:
    FReplicationScope Session;
    FCommandLimits Budget;
    ECommandLane Lane;
    friend class FReplicationModel;
    // Used only while enqueuing a fanout or revoking an event before send.
    void UndoEvent() noexcept;
    // Allocation failure leaves the original packet and budget unchanged.
    void CancelEvent(std::size_t Index);
    FCommandView PeekEvent(std::size_t Index) const noexcept;
    std::deque<std::vector<std::byte>> Queue;
    std::size_t Bytes = 0;
    std::uint64_t Through = 0, Decisions = 0;
};

class FCommandInbox final
{
public:
    explicit FCommandInbox(FReplicationScope Scope, FCommandLimits Limits = {}, ECommandLane Lane = ECommandLane::Input);
    FCommandInbox(const FCommandInbox&) = delete;
    FCommandInbox& operator=(const FCommandInbox&) = delete;
    [[nodiscard]] ECommandResult Receive(std::span<const std::byte> Packet) noexcept;
    // Zero Sequence means a gap or an empty inbox. Recoverable failure leaves it pending.
    [[nodiscard]] FCommandView Next() const noexcept;
    // Call on the driver exactly at the domain decision boundary. This records
    // admission or rejection, never speculative execution or packet receipt.
    [[nodiscard]] bool Decide(std::uint64_t Sequence, bool Accepted) noexcept;
    [[nodiscard]] std::span<const std::byte> Receipt() const noexcept;
    [[nodiscard]] std::uint64_t Decided() const noexcept { return Through; }
    [[nodiscard]] std::size_t Pending() const noexcept { return Packets.size(); }
    [[nodiscard]] std::size_t BufferedBytes() const noexcept { return Bytes; }
private:
    FReplicationScope Session;
    FCommandLimits Budget;
    ECommandLane Lane;
    std::map<std::uint64_t, std::vector<std::byte>> Packets;
    std::size_t Bytes = 0;
    std::uint64_t Through = 0, Decisions = 0;
    std::array<std::byte, KCommandReceiptBytes> Result{};
};
} // namespace Maho::Gameplay
