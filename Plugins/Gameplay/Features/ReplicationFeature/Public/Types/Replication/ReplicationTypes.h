// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <compare>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace Maho::Gameplay
{
// Nonzero logical values negotiated outside the state stream. Use a fresh Epoch
// when either endpoint is recreated, authority changes or a session restarts.
struct FReplicationScope
{
    std::uint64_t World = 0;
    std::uint64_t Epoch = 0;
    std::uint64_t Observer = 0;
    std::uint32_t Schema = 1;
    bool operator==(const FReplicationScope&) const noexcept = default;
};

// A visible object has one live generation across its domains. All fields
// must be nonzero. Domain-specific data is opaque, including empty payloads.
struct FReplicationKey
{
    std::uint64_t Object = 0;
    std::uint32_t Generation = 0;
    std::uint32_t Domain = 0;
    auto operator<=>(const FReplicationKey&) const noexcept = default;
};

// Priority is sender-local scheduling metadata, never state. Higher values
// compete first for a partial allowance. Changing it alone emits no update.
struct FReplicationRecord
{
    FReplicationKey Key{};
    std::vector<std::byte> Payload;
    std::uint32_t Priority = 0;
    bool operator==(const FReplicationRecord& Other) const noexcept
    {
        return Key == Other.Key && Payload == Other.Payload;
    }
};

// Non-owning form for producer buffers and stream-owned image views.
struct FReplicationRow
{
    FReplicationKey Key{};
    std::span<const std::byte> Payload;
    std::uint32_t Priority = 0; // input only, always zero in published views
};

struct FReplicationLimits
{
    std::size_t MaxRecords = 65536;
    std::size_t MaxStateBytes = 8 * 1024 * 1024; // sum of payload lengths per image
    std::size_t MaxPacketBytes = 64 * 1024;
    // Sender retains at most this many unacknowledged images, including
    // retired retries. Receiver retains this many bases behind Current().
    std::size_t MaxInFlight = 16;
};

// A complete, sorted image after this packet, even for a delta. Sequence zero
// denotes no image. Step samples the projection, not every individual value.
// Full starts from empty. Complete reports whether this packet caught up to
// every visible record at Step; false means Build needs another budget slice.
struct FReplicationView
{
    std::uint64_t Sequence = 0;
    std::uint64_t Step = 0;
    bool Full = false;
    std::span<const FReplicationRow> Records;
    bool Complete = false;
    std::uint64_t Base = 0;
};

enum class EReplicationResult : std::uint8_t
{
    Success,
    Unchanged,   // identical projection and step, no new packet
    WindowFull,  // bounded flight window; retry or explicitly rebuild
    Duplicate,   // already committed, ACK can be repeated
    Stale,       // superseded sequence or decreasing step
    BasePending, // a later baseline has not arrived yet, retry the gap
    NeedFull,    // missing retired, expired or divergent baseline, rebuild
    WrongScope,
    Invalid,     // malformed input, wrong direction or no candidate to commit
    Capacity,    // hard stream limit, allocation or sequence exhaustion
    Budget,      // this byte allowance cannot hold one required operation
    Stopped      // wrong thread or provider stopping
};

inline constexpr std::size_t KReplicationHeaderBytes = 80;
inline constexpr std::size_t KReplicationOperationBytes = 20;
inline constexpr std::size_t KReplicationAckBytes = 52;
} // namespace Maho::Gameplay
