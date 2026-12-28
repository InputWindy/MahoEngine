// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <Core/HAL/Network.h>
#include <Core/Module/ServiceRegistry.h>
#include <Network/Delivery.h>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <vector>

namespace Maho
{
// Local identity for one TCP attempt, unique within a service lifetime. Never
// serialize this as a player ID. Reconnecting to the same address gets a new ID.
struct FConnectionId
{
    std::uint64_t Value = 0;
    explicit operator bool() const noexcept { return Value != 0; }
    bool operator==(const FConnectionId&) const = default;
};

enum class ENetworkEvent { Connected, Message, Disconnected, Datagram, DatagramError, ListenerError };
enum class EDisconnectReason { None, Local, Remote, SocketError, InvalidFrame, Timeout, ResourceExhausted };

struct FNetworkEvent
{
    ENetworkEvent Type{};
    FConnectionId Connection{}; // TCP only
    HAL::FEndpoint Remote{};
    std::vector<std::byte> Payload; // owning copy, only Message or Datagram
    EDisconnectReason Reason{};
    HAL::ESocketError Error{};
    std::size_t UnsentMessages = 0; // includes a partially written frame on disconnect
};

struct FNetworkConfig
{
    std::size_t MaxConnections = 64;
    std::size_t MaxMessageBytes = 1024 * 1024;
    std::size_t MaxDatagramBytes = 1200;
    // Per TCP connection. Counts the entire frame until its final byte leaves.
    std::size_t MaxQueuedBytes = 2 * 1024 * 1024;
    std::size_t MaxQueuedMessages = 512;
    // Endpoint delivery queue. A separate terminal slot per connection ensures
    // that disconnects can always be reported, even when consumers stall.
    std::size_t MaxInboxBytes = 4 * 1024 * 1024;
    std::size_t MaxInboxEvents = 1024;
    // One nonblocking read and write per visited connection. Limit bytes in
    // each direction independently. Visits rotate across the active set.
    std::size_t ConnectionsPerPump = 64;
    std::size_t BytesPerConnectionPerPump = 64 * 1024;
    std::size_t MessagesPerConnectionPerPump = 64;
    std::size_t AcceptsPerPump = 8;
    std::size_t DatagramsPerPump = 32;
    // Zero disables the corresponding timer. Use a monotonic clock. No
    // background activity: timers and connection completion advance on Pump.
    std::chrono::milliseconds ConnectTimeout{10000};
    std::chrono::milliseconds IdleTimeout{30000};
    std::chrono::milliseconds HeartbeatInterval{5000};
};

struct FSendOptions
{
    // Zero means ordered, non-replaceable. A new nonzero key replaces the
    // unstarted sample with the same key on this connection, at the queue tail.
    std::uint64_t ReplaceKey = 0;
    // Optional local deadline for a replaceable sample to start transmission.
    std::chrono::steady_clock::time_point ExpiresAt = std::chrono::steady_clock::time_point::max();
};

struct FConnectionStats
{
    bool Connected = false;
    std::size_t QueuedMessages = 0;
    std::size_t QueuedBytes = 0;
    std::size_t BufferedReceiveBytes = 0;
    std::uint64_t BytesSent = 0, BytesReceived = 0; // TCP framing and heartbeats included
    std::uint64_t MessagesSent = 0, MessagesReceived = 0;
    std::uint64_t Replaced = 0, Expired = 0, SendBackPressure = 0, ReceiveBackPressure = 0;
    // Socket calls and partial transfers are distinct from sender admission.
    std::uint64_t SendCalls = 0, WouldBlockSends = 0, PartialSends = 0;
    std::uint64_t HeartbeatsSent = 0, HeartbeatsReceived = 0;
    std::size_t PeakQueuedBytes = 0;
    // Largest single ordered payload admissible right now, excluding framing.
    // Zero if stopped, not connected or out of credit. A nonempty payload up
    // to this size sent next on the same driver will not hit BackPressure.
    // This does not reserve space or guarantee allocation or delivery.
    std::size_t AvailablePayloadBytes = 0;
};

struct FNetworkStats
{
    std::size_t Connections = 0; // includes pending attempts
    std::size_t InboxEvents = 0, InboxBytes = 0;
    std::uint64_t Disconnects = 0, UnsentMessages = 0, Timeouts = 0;
    std::uint64_t DatagramsSent = 0, DatagramsReceived = 0, DatagramErrors = 0;
    std::uint64_t InboxBackPressure = 0;
};

// Single driver. Serialize all methods, including destruction. Different
// endpoints can run independently. No callbacks, worker threads or hidden
// retries. Destroy before releasing the INetwork lease. Destruction aborts all
// sessions and discards pending input/output; pump and drain explicitly first.
class INetworkEndpoint
{
public:
    virtual ~INetworkEndpoint() = default;

    // An endpoint supports one TCP listener, multiple outgoing and accepted
    // TCP connections and an independent UDP binding, in any combination.
    [[nodiscard]] virtual ENetworkResult Listen(const HAL::FEndpoint& Local) noexcept = 0;
    [[nodiscard]] virtual HAL::FEndpoint LocalAddress() const noexcept = 0; // listener only
    [[nodiscard]] virtual ENetworkResult Connect(const HAL::FEndpoint& Remote, FConnectionId& Out) noexcept = 0;
    // Immediate local abort. The terminal event reports discarded output.
    [[nodiscard]] virtual ENetworkResult Disconnect(FConnectionId Id) noexcept = 0;
    // Nonempty TCP payload. Ok means copied into the bounded sender queue.
    // Delivery is ordered on a live connection. No application acknowledgement.
    [[nodiscard]] virtual ENetworkResult Send(FConnectionId Id, std::span<const std::byte> Payload,
                                             FSendOptions Options = {}) noexcept = 0;

    [[nodiscard]] virtual ENetworkResult BindDatagram(const HAL::FEndpoint& Local) noexcept = 0;
    [[nodiscard]] virtual HAL::FEndpoint DatagramAddress() const noexcept = 0;
    // One immediate UDP send, including empty datagrams. No retry or ordering.
    [[nodiscard]] virtual ENetworkResult SendTo(const HAL::FEndpoint& Remote,
                                               std::span<const std::byte> Payload) noexcept = 0;

    // Connection failures are delivered as events. One failed peer never
    // aborts other visits. Drain events to resume reads after inbox pressure.
    [[nodiscard]] virtual ENetworkResult Pump() noexcept = 0;
    [[nodiscard]] virtual bool PollEvent(FNetworkEvent& Out) noexcept = 0;
    [[nodiscard]] virtual FNetworkStats Stats() const noexcept = 0;
    [[nodiscard]] virtual bool ConnectionStats(FConnectionId Id, FConnectionStats& Out) const noexcept = 0;
    // Last synchronous SocketError. Asynchronous failures carry their own code.
    [[nodiscard]] virtual HAL::ESocketError LastSocketError() const noexcept = 0;
};

class INetwork
{
public:
    virtual ~INetwork() = default;
    // Concurrent factory. Returns null on invalid limits, allocation failure
    // or module stop. Existing endpoints then allow inspection and cleanup.
    [[nodiscard]] virtual std::unique_ptr<INetworkEndpoint> CreateEndpoint(
        const FNetworkConfig& Config = {}) noexcept = 0;
};
} // namespace Maho
