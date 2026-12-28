// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <Core/HAL/Network.h>
#include <Core/Module/ServiceRegistry.h>
#include <Network/Delivery.h>
#include <memory>
#include <optional>
#include <vector>

namespace Maho
{
// Local generation for one connection within a session. Not an account or
// object identity. Never compare across sessions or reuse a route on rebind.
struct FPeerId
{
    std::uint64_t Value = 0;
    explicit operator bool() const noexcept { return Value != 0; }
    bool operator==(const FPeerId&) const = default;
};

struct FGameTransportConfig
{
    std::size_t MaxPeers = 64; // driver slots including unread terminal events
    std::size_t MaxMessageBytes = 256 * 1024; // body only
    std::size_t SendBufferBytes = 1024 * 1024; // per peer
    std::size_t ReceiveBufferBytes = 2 * 1024 * 1024; // includes stream reassembly headroom
    std::size_t ReceiveBufferMessages = 1024;
    int ConnectTimeoutMs = 10000;
    int IdleTimeoutMs = 30000;
};

enum class EPeerEvent { Incoming, Connected, Message, Disconnected };
enum class EPeerClose { None, Local, Remote, Timeout, Transport, InvalidMessage, ResourceExhausted };

struct FPeerEvent
{
    EPeerEvent Type{};
    FPeerId Peer{};
    HAL::FEndpoint Remote{};
    EPeerClose Reason{};
    EDelivery Delivery{};
    std::byte Tag{};
    std::vector<std::byte> Body;
};

struct FPeerStats
{
    bool Connected = false;
    bool Encrypted = false;
    bool Authenticated = false; // transport identity only, never player authority
    int PingMs = -1;
    int SendRateBytesPerSecond = 0;
    std::size_t PendingOrdered = 0, PendingIndependent = 0, UnacknowledgedBytes = 0;
};

// Serialize all calls including destruction on the session driver. An incoming
// connection stays pending until Accept or Disconnect. Connected only indicates
// an encrypted path. Admit a player separately before processing game data.
// Send copies on Ok. A bound is a snapshot, not a reservation. PollEvent
// delivers one owning event. Disconnect aborts, so drain application ACKs first.
// During module stop only destruction is required and new I/O is rejected.
class IGameSession
{
public:
    virtual ~IGameSession() = default;
    [[nodiscard]] virtual ENetworkResult Listen(const HAL::FEndpoint& Local) noexcept = 0;
    [[nodiscard]] virtual ENetworkResult Connect(const HAL::FEndpoint& Remote, FPeerId& Out) noexcept = 0;
    [[nodiscard]] virtual ENetworkResult Accept(FPeerId Peer) noexcept = 0;
    [[nodiscard]] virtual ENetworkResult Disconnect(FPeerId Peer) noexcept = 0;
    [[nodiscard]] virtual ENetworkResult Pump() noexcept = 0;
    [[nodiscard]] virtual bool PollEvent(FPeerEvent& Out) noexcept = 0;
    [[nodiscard]] virtual FDeliveryWindow Window(FPeerId Peer, EDelivery Delivery) const noexcept = 0;
    [[nodiscard]] virtual ENetworkResult Send(FPeerId Peer, FMessageView Message) noexcept = 0;
    [[nodiscard]] virtual bool Stats(FPeerId Peer, FPeerStats& Out) const noexcept = 0;
};

class IGameTransport
{
public:
    virtual ~IGameTransport() = default;
    // Exclusive library owner. One live session per process with multiple
    // peers in either direction. Session creation/destruction may block.
    // Destroy before releasing the lease. Invalid limits, busy, stop or
    // initialization failure return null. No global callback registration
    // or library calls by consumers.
    [[nodiscard]] virtual std::unique_ptr<IGameSession> Open(
        const FGameTransportConfig& Config = {}) noexcept = 0;
};

// Use on an already admitted connection. This type references no SDK and
// contains no address or datagram framing. The sender and receiver must agree
// on the type of delivery used for state.
class FGameRoute final
{
public:
    using FEndpoint = IGameSession;
    using FEvent = FPeerEvent;
    explicit FGameRoute(FPeerId Id, EDelivery State = EDelivery::Independent) noexcept
        : Peer(Id), Images(State) {}
    [[nodiscard]] bool IsValid() const noexcept
    {
        return Peer && (Images == EDelivery::Ordered || Images == EDelivery::Independent);
    }
    [[nodiscard]] bool IsMixed() const noexcept { return Images == EDelivery::Independent; }
    [[nodiscard]] FDeliveryWindow Window(const FEndpoint& Net, EDelivery D) const noexcept
    {
        return Net.Window(Peer, D);
    }
    [[nodiscard]] std::optional<FMessageView> Inspect(const FEvent& E) const noexcept
    {
        if (!IsValid() || E.Type != EPeerEvent::Message || E.Peer != Peer || E.Body.empty()) return {};
        return FMessageView{E.Delivery, E.Tag, E.Body};
    }
    [[nodiscard]] ENetworkResult Send(FEndpoint& Net, FMessageView Message) const noexcept
    {
        return IsValid() ? Net.Send(Peer, Message) : ENetworkResult::InvalidArgument;
    }
private:
    FPeerId Peer;
    EDelivery Images;
};
} // namespace Maho
