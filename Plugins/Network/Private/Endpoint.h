// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <Network/INetwork.h>

#include <atomic>
#include <list>
#include <map>
#include <utility>

namespace Maho::NetworkPrivate
{
using FClock = std::chrono::steady_clock;
using FTime = FClock::time_point;
using EError = HAL::ESocketError;
using EResult = ENetworkResult;

constexpr std::size_t HeaderBytes = 4;

struct FServiceState
{
    std::atomic<bool> Stopping{false};
    std::atomic<std::uint64_t> NextId{1};

    FConnectionId AllocateId() noexcept;
};

struct FFrame
{
    std::vector<std::byte> Wire;
    FSendOptions Options;
    std::size_t Offset = 0;
};

struct FPeer
{
    HAL::FSocket Socket;
    HAL::FEndpoint Remote;
    FConnectionStats Stats;
    bool Connecting = false;
    FTime LastReceived{};
    FTime LastSent{};
    FTime NextExpiry = FTime::max();
    std::list<FFrame> Frames;
    std::size_t HeartbeatOffset = 0;
    std::vector<std::byte> Input;
    std::size_t Consumed = 0;
};

using FPeers = std::map<std::uint64_t, FPeer>;
using FPeerIt = FPeers::iterator;

class FEndpoint final : public INetworkEndpoint
{
public:
    FEndpoint(FServiceState& InState, const FNetworkConfig& InConfig);
    EResult Listen(const HAL::FEndpoint& Local) noexcept override;
    HAL::FEndpoint LocalAddress() const noexcept override { return ListeningAt; }
    EResult Connect(const HAL::FEndpoint& Remote, FConnectionId& Out) noexcept override;
    EResult Disconnect(FConnectionId Id) noexcept override;
    EResult Send(FConnectionId Id, std::span<const std::byte> Payload, FSendOptions Options) noexcept override;
    EResult BindDatagram(const HAL::FEndpoint& Local) noexcept override;
    HAL::FEndpoint DatagramAddress() const noexcept override { return BoundAt; }
    EResult SendTo(const HAL::FEndpoint& Remote, std::span<const std::byte> Payload) noexcept override;
    EResult Pump() noexcept override;
    bool PollEvent(FNetworkEvent& Out) noexcept override;
    FNetworkStats Stats() const noexcept override { return Counters; }
    bool ConnectionStats(FConnectionId Id, FConnectionStats& Out) const noexcept override;
    EError LastSocketError() const noexcept override { return LastError; }

private:
    EResult SocketFailure(EError Error) noexcept;
    EResult Bind(const HAL::FEndpoint& Local, HAL::ESocketType Type) noexcept;
    bool Room(std::size_t Bytes = 0) noexcept;
    void Publish(FNetworkEvent Event) noexcept;
    void Retire(FPeerIt It, EDisconnectReason Reason, EError Error = EError::None) noexcept;
    EResult Admit(HAL::FSocket Socket, const HAL::FEndpoint& Remote, bool Connecting,
                  FConnectionId& Out) noexcept;
    void Accept() noexcept;
    void ReceiveDatagrams() noexcept;
    void VisitConnections() noexcept;
    void Visit(FPeerIt It, FTime Now);
    void Expire(FPeer& Peer, FTime Now) noexcept;
    EError Write(FPeer& Peer, FTime Now) noexcept;
    bool Read(FPeerIt It, FTime Now);

    FServiceState& State;
    const FNetworkConfig Config;
    HAL::FSocket Listener, Datagram;
    HAL::FEndpoint ListeningAt{}, BoundAt{};
    EError LastError = EError::None;
    EError ListenerFailure = EError::None;
    FPeers Peers;
    std::uint64_t NextVisit = 0;
    bool DatagramFirst = false;
    std::vector<FNetworkEvent> Inbox;
    std::size_t Head = 0;
    std::vector<std::byte> Scratch;
    FNetworkStats Counters;
};
} // namespace Maho::NetworkPrivate
