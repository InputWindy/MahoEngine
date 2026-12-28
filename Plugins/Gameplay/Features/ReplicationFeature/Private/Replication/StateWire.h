// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <Replication/ReplicationTypes.h>

#include <algorithm>
#include <array>
#include <limits>
#include <type_traits>

namespace Maho::Gameplay::ReplicationDetail
{
using FBytes = std::span<const std::byte>;
using FRows = std::span<const FReplicationRow>;
using EResult = EReplicationResult;
using FAck = std::array<std::byte, KReplicationAckBytes>;
constexpr auto KRemove = (std::numeric_limits<std::uint32_t>::max)();

struct FHeader
{
    std::uint64_t Sequence = 0;
    std::uint64_t Step = 0;
    std::uint64_t Base = 0;
    std::uint64_t BaseTag = 0;
    std::uint64_t Tag = 0;
    bool Complete = false;
    bool BaseRetired = false;
};

struct FOperation
{
    FReplicationRow Row;
    bool Remove = false;
};

// MRP1, little endian. Explicit widths on all platforms, no object representation
// or native struct padding on the wire. Tag correlates an ACK and the exact base
// with packet contents. It detects accidental damage, not malicious senders.
constexpr std::uint32_t KMagic = 0x3150524d;
constexpr std::uint32_t KState = 1;
constexpr std::uint32_t KComplete = 2;
constexpr std::uint32_t KAck = 4;
constexpr std::uint32_t KBaseRetired = 8;

inline std::uint64_t Fingerprint(FBytes Bytes) noexcept
{
    std::uint64_t Value = 14695981039346656037ull;
    for (const auto Byte : Bytes) { Value = (Value ^ std::to_integer<unsigned>(Byte)) * 1099511628211ull; }
    return Value;
}

template<class T>
inline void Write(std::span<std::byte>& Out, T Value) noexcept
{
    static_assert(std::is_unsigned_v<T>);
    for (std::size_t I = 0; I != sizeof(T); ++I)
    {
        Out[I] = static_cast<std::byte>(Value & 0xffu);
        Value >>= 8;
    }
    Out = Out.subspan(sizeof(T));
}

// Each caller first checks the full fixed-width block it is about to read.
template<class T>
[[nodiscard]] inline T Read(FBytes& In) noexcept
{
    static_assert(std::is_unsigned_v<T>);
    T Value = 0;
    for (std::size_t I = 0; I != sizeof(T); ++I)
    {
        Value |= std::to_integer<T>(In[I]) << (8 * I);
    }
    In = In.subspan(sizeof(T));
    return Value;
}

inline void WritePrefix(std::span<std::byte>& Out, std::uint32_t Kind,
    const FReplicationScope& Scope, std::uint64_t Sequence) noexcept
{
    Write(Out, KMagic);
    Write(Out, Kind);
    Write(Out, Scope.World);
    Write(Out, Scope.Epoch);
    Write(Out, Scope.Observer);
    Write(Out, Scope.Schema);
    Write(Out, Sequence);
}

inline EResult ReadPrefix(FBytes& In, const FReplicationScope& Scope,
    std::uint32_t& Kind, std::uint64_t& Sequence) noexcept
{
    if (Read<std::uint32_t>(In) != KMagic) { return EResult::Invalid; }
    Kind = Read<std::uint32_t>(In);
    const FReplicationScope Actual{Read<std::uint64_t>(In), Read<std::uint64_t>(In),
        Read<std::uint64_t>(In), Read<std::uint32_t>(In)};
    if (Actual != Scope) { return EResult::WrongScope; }
    Sequence = Read<std::uint64_t>(In);
    return Sequence ? EResult::Success : EResult::Invalid;
}

inline void WriteAck(FAck& Ack, const FReplicationScope& Scope, const FHeader& Header) noexcept
{
    std::span<std::byte> Out{Ack};
    WritePrefix(Out, KAck, Scope, Header.Sequence);
    Write(Out, Header.Tag);
}

inline EResult ReadAck(FBytes In, const FReplicationScope& Scope, FHeader& Header) noexcept
{
    if (In.size() != KReplicationAckBytes) { return EResult::Invalid; }
    std::uint32_t Kind{};
    const auto Result = ReadPrefix(In, Scope, Kind, Header.Sequence);
    if (Result != EResult::Success) { return Result; }
    Header.Tag = Read<std::uint64_t>(In);
    return Kind == KAck ? EResult::Success : EResult::Invalid;
}

inline void WritePacket(std::span<std::byte> Packet, const FReplicationScope& Scope, FHeader& Header,
    std::span<const FOperation> Operations) noexcept
{
    auto Out = Packet;
    const auto Kind = KState | (Header.Complete ? KComplete : 0) | (Header.BaseRetired ? KBaseRetired : 0);
    WritePrefix(Out, Kind, Scope, Header.Sequence);
    Write(Out, Header.Step);
    Write(Out, Header.Base);
    Write(Out, Header.BaseTag);
    Write(Out, static_cast<std::uint32_t>(Operations.size()));
    for (const auto& [Row, Remove] : Operations)
    {
        Write(Out, Row.Key.Object);
        Write(Out, Row.Key.Generation);
        Write(Out, Row.Key.Domain);
        Write(Out, Remove ? KRemove : static_cast<std::uint32_t>(Row.Payload.size()));
        if (!Remove)
        {
            std::copy(Row.Payload.begin(), Row.Payload.end(), Out.begin());
            Out = Out.subspan(Row.Payload.size());
        }
    }
    Header.Tag = Fingerprint(Packet.first(Packet.size() - sizeof(Header.Tag)));
    Write(Out, Header.Tag);
}

inline EResult ReadHeader(FBytes& In, const FReplicationScope& Scope, FHeader& Header,
    std::uint32_t& Count) noexcept
{
    if (In.size() < KReplicationHeaderBytes) { return EResult::Invalid; }
    auto Tail = In.last(sizeof(Header.Tag));
    In = In.first(In.size() - Tail.size());
    Header.Tag = Read<std::uint64_t>(Tail);
    if (Header.Tag != Fingerprint(In)) { return EResult::Invalid; }

    std::uint32_t Kind{};
    const auto Result = ReadPrefix(In, Scope, Kind, Header.Sequence);
    if (Result != EResult::Success) { return Result; }
    if ((Kind & ~(KComplete | KBaseRetired)) != KState) { return EResult::Invalid; }
    Header.Complete = (Kind & KComplete) != 0;
    Header.BaseRetired = (Kind & KBaseRetired) != 0;
    Header.Step = Read<std::uint64_t>(In);
    Header.Base = Read<std::uint64_t>(In);
    Header.BaseTag = Read<std::uint64_t>(In);
    Count = Read<std::uint32_t>(In);
    if (Header.Base >= Header.Sequence || (!Header.Base && Header.BaseTag)
        || (Header.BaseRetired && (!Header.Base || Header.Base != Header.Sequence - 1))
        || Count > In.size() / KReplicationOperationBytes) { return EResult::Invalid; }
    return EResult::Success;
}

inline bool Valid(FReplicationKey Key) noexcept { return Key.Object && Key.Generation && Key.Domain; }

inline EResult ReadOperations(FBytes In, std::uint32_t Count, const FReplicationLimits& Limits,
    std::vector<FOperation>& Operations)
{
    if (Count > Limits.MaxRecords * 2) { return EResult::Capacity; }
    Operations.reserve(Count);
    FReplicationKey Previous{};
    for (std::uint32_t I = 0; I != Count; ++I)
    {
        if (In.size() < KReplicationOperationBytes) { return EResult::Invalid; }
        const FReplicationKey Key{Read<std::uint64_t>(In), Read<std::uint32_t>(In), Read<std::uint32_t>(In)};
        const auto Size = Read<std::uint32_t>(In);
        if (!Valid(Key) || Key <= Previous || (Size != KRemove && Size > In.size())) { return EResult::Invalid; }
        const auto Bytes = Size == KRemove ? 0u : Size;
        Operations.push_back({{Key, In.first(Bytes)}, Size == KRemove});
        In = In.subspan(Bytes);
        Previous = Key;
    }
    return In.empty() ? EResult::Success : EResult::Invalid;
}
} // namespace Maho::Gameplay::ReplicationDetail
