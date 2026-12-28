// Copyright (c) 2026 Maho Engine contributors.
#include "Endpoint.h"

#include <algorithm>

namespace Maho::NetworkPrivate
{
FEndpoint::FEndpoint(FServiceState& InState, const FNetworkConfig& InConfig)
    : State(InState), Config(InConfig),
      Inbox(Config.MaxInboxEvents + Config.MaxConnections),
      Scratch(std::max(Config.MaxDatagramBytes,
                       std::min(Config.BytesPerConnectionPerPump, Config.MaxMessageBytes + HeaderBytes)))
{
}

EResult FEndpoint::SocketFailure(EError Error) noexcept
{
    LastError = Error;
    return EResult::SocketError;
}

EResult FEndpoint::Listen(const HAL::FEndpoint& Local) noexcept
{
    return Bind(Local, HAL::ESocketType::TCP);
}

EResult FEndpoint::BindDatagram(const HAL::FEndpoint& Local) noexcept
{
    return Bind(Local, HAL::ESocketType::UDP);
}

EResult FEndpoint::Bind(const HAL::FEndpoint& Local, HAL::ESocketType Type) noexcept
{
    if (State.Stopping.load()) return EResult::Stopping;
    const bool Tcp = Type == HAL::ESocketType::TCP;
    auto& Destination = Tcp ? Listener : Datagram;
    if (Destination.IsOpen()) return EResult::AlreadyOpen;

    HAL::FSocket Socket;
    HAL::FEndpoint Address;
    auto Error = Socket.Open(Local.Family, Type);
    if (Error == EError::None) Error = Socket.Bind(Local);
    if (Error == EError::None && Tcp) Error = Socket.Listen(static_cast<int>(Config.MaxConnections));
    if (Error == EError::None) Error = Socket.LocalEndpoint(Address);
    if (Error != EError::None) return SocketFailure(Error);
    Destination = std::move(Socket);
    (Tcp ? ListeningAt : BoundAt) = Address;
    return EResult::Ok;
}

bool FEndpoint::Room(std::size_t Bytes) noexcept
{
    if (Counters.InboxEvents < Config.MaxInboxEvents && Bytes <= Config.MaxInboxBytes - Counters.InboxBytes)
        return true;
    ++Counters.InboxBackPressure;
    return false;
}

void FEndpoint::Publish(FNetworkEvent Event) noexcept
{
    // Ordinary events require Room(). Each active connection owns a separate
    // preallocated terminal slot. Admission pauses until those slots drain.
    const auto Tail = (Head + Counters.InboxEvents) % Inbox.size();
    ++Counters.InboxEvents;
    Counters.InboxBytes += Event.Payload.size();
    Inbox[Tail] = std::move(Event);
}

bool FEndpoint::PollEvent(FNetworkEvent& Out) noexcept
{
    if (Counters.InboxEvents == 0) return false;
    --Counters.InboxEvents;
    Counters.InboxBytes -= Inbox[Head].Payload.size();
    Out = std::move(Inbox[Head]);
    Head = (Head + 1) % Inbox.size();
    return true;
}

EResult FEndpoint::Admit(HAL::FSocket Socket, const HAL::FEndpoint& Remote, bool Connecting,
                         FConnectionId& Out) noexcept
{
    const auto Id = State.AllocateId();
    if (!Id) return EResult::ResourceExhausted;
    try
    {
        auto& Peer = Peers.try_emplace(Id.Value).first->second;
        Peer.Socket = std::move(Socket);
        Peer.Remote = Remote;
        Peer.Connecting = Connecting;
        Peer.LastReceived = Peer.LastSent = FClock::now();
        ++Counters.Connections;
        Out = Id;
        return EResult::Ok;
    }
    catch (...) { return EResult::ResourceExhausted; }
}

EResult FEndpoint::Connect(const HAL::FEndpoint& Remote, FConnectionId& Out) noexcept
{
    if (State.Stopping.load()) return EResult::Stopping;
    if (!Remote.Port) return EResult::InvalidArgument;
    if (Peers.size() >= Config.MaxConnections || !Room()) return EResult::BackPressure;

    HAL::FSocket Socket;
    auto Error = Socket.Open(Remote.Family, HAL::ESocketType::TCP);
    if (Error != EError::None) return SocketFailure(Error);
    Error = Socket.Connect(Remote);
    if (Error != EError::None && Error != EError::WouldBlock) return SocketFailure(Error);
    return Admit(std::move(Socket), Remote, Error == EError::WouldBlock, Out);
}

void FEndpoint::Accept() noexcept
{
    if (!Listener.IsOpen()) return;
    for (std::size_t N = 0; N < Config.AcceptsPerPump && Peers.size() < Config.MaxConnections && Room(); ++N)
    {
        HAL::FSocket Socket;
        HAL::FEndpoint Remote;
        auto Error = Listener.Accept(Socket, Remote);
        if (Error == EError::WouldBlock)
        {
            ListenerFailure = EError::None;
            break;
        }
        if (Error == EError::None)
        {
            FConnectionId Id;
            if (Admit(std::move(Socket), Remote, false, Id) == EResult::Ok)
            {
                ListenerFailure = EError::None;
                continue;
            }
            Error = EError::ResourceExhausted;
        }
        // One event per failure episode. An exhausted listener must leave
        // room for messages and EOF on the connections that can free handles.
        if (ListenerFailure == Error) break;
        ListenerFailure = Error;
        FNetworkEvent Event;
        Event.Type = ENetworkEvent::ListenerError;
        Event.Error = Error;
        Publish(std::move(Event));
        break;
    }
}

void FEndpoint::Retire(FPeerIt It, EDisconnectReason Reason, EError Error) noexcept
{
    FNetworkEvent Event;
    Event.Type = ENetworkEvent::Disconnected;
    Event.Connection = {It->first};
    Event.Remote = It->second.Remote;
    Event.Reason = Reason;
    Event.Error = Error;
    Event.UnsentMessages = It->second.Stats.QueuedMessages;
    Counters.UnsentMessages += Event.UnsentMessages;
    ++Counters.Disconnects;
    if (Reason == EDisconnectReason::Timeout) ++Counters.Timeouts;
    --Counters.Connections;
    Peers.erase(It);
    Publish(std::move(Event));
}

EResult FEndpoint::Disconnect(FConnectionId Id) noexcept
{
    const auto It = Peers.find(Id.Value);
    if (It == Peers.end()) return EResult::UnknownConnection;
    Retire(It, EDisconnectReason::Local);
    return EResult::Ok;
}

bool FEndpoint::ConnectionStats(FConnectionId Id, FConnectionStats& Out) const noexcept
{
    const auto It = Peers.find(Id.Value);
    if (It == Peers.end())
    {
        Out = {};
        return false;
    }
    Out = It->second.Stats;
    const auto Free = Config.MaxQueuedBytes - Out.QueuedBytes;
    if (Out.Connected && !State.Stopping.load() && Out.QueuedMessages < Config.MaxQueuedMessages
        && Free > HeaderBytes)
        Out.AvailablePayloadBytes = std::min(Config.MaxMessageBytes, Free - HeaderBytes);
    return true;
}

EResult FEndpoint::SendTo(const HAL::FEndpoint& Remote, std::span<const std::byte> Payload) noexcept
{
    if (State.Stopping.load()) return EResult::Stopping;
    if (!Datagram.IsOpen()) return EResult::NotOpen;
    if (Payload.size() > Config.MaxDatagramBytes) return EResult::TooLarge;
    if (!Remote.Port || Remote.Family != BoundAt.Family) return EResult::InvalidArgument;
    const auto Result = Datagram.SendTo(Payload, Remote);
    if (Result.Error == EError::WouldBlock) return EResult::BackPressure;
    if (Result.Error != EError::None || Result.Bytes != Payload.size())
    {
        ++Counters.DatagramErrors;
        return SocketFailure(Result.Error == EError::None ? EError::Failed : Result.Error);
    }
    ++Counters.DatagramsSent;
    return EResult::Ok;
}

void FEndpoint::ReceiveDatagrams() noexcept
{
    if (!Datagram.IsOpen()) return;
    const auto Buffer = std::span(Scratch).first(Config.MaxDatagramBytes);
    // Reserve capacity for a maximum-sized packet before consuming one.
    for (std::size_t N = 0; N < Config.DatagramsPerPump && Room(Buffer.size()); ++N)
    {
        FNetworkEvent Event;
        const auto Result = Datagram.ReceiveFrom(Buffer, Event.Remote);
        if (Result.Error == EError::WouldBlock) break;
        Event.Error = Result.Error;
        if (Result.Error == EError::None)
        {
            try
            {
                const auto Packet = Buffer.first(Result.Bytes);
                Event.Payload.assign(Packet.begin(), Packet.end());
                Event.Type = ENetworkEvent::Datagram;
                ++Counters.DatagramsReceived;
                Publish(std::move(Event));
                continue;
            }
            catch (...) { Event.Error = EError::ResourceExhausted; }
        }
        Event.Type = ENetworkEvent::DatagramError;
        ++Counters.DatagramErrors;
        Publish(std::move(Event));
        if (Result.Error != EError::Truncated) break;
    }
}

void FEndpoint::VisitConnections() noexcept
{
    if (Peers.empty()) return;
    auto It = Peers.lower_bound(NextVisit);
    if (It == Peers.end()) It = Peers.begin();
    const auto Count = std::min(Peers.size(), Config.ConnectionsPerPump);
    // On contention advance the first visit by one, independent of payloads.
    // Rotating by visit count starves every second peer for (4 peers, 2 visits,
    // 1 slot). Rotating after the last delivery starves the middle of a
    // (1, 8, 1) byte stream when each pass has an 8-byte allowance.
    const auto Pressure = Counters.InboxBackPressure;
    const auto Before = Counters.InboxEvents;
    std::uint64_t NextLeader = 0;
    for (std::size_t N = 0; N < Count; ++N)
    {
        const auto Current = It++;
        if (It == Peers.end()) It = Peers.begin();
        NextVisit = It->first;
        if (N == 0) NextLeader = NextVisit;
        try { Visit(Current, FClock::now()); }
        catch (...) { Retire(Current, EDisconnectReason::ResourceExhausted); }
    }
    if (Counters.InboxBackPressure != Pressure && Counters.InboxEvents != Before)
        NextVisit = NextLeader;
}

EResult FEndpoint::Pump() noexcept
{
    if (State.Stopping.load()) return EResult::Stopping;
    const auto Before = Counters.InboxEvents;
    const auto Pressure = Counters.InboxBackPressure;
    const auto Start = NextVisit;
    if (DatagramFirst) ReceiveDatagrams();
    const auto AfterDatagrams = Counters.InboxEvents;
    const bool DrainFirst = ListenerFailure != EError::None && !DatagramFirst;
    if (!DrainFirst) Accept();
    VisitConnections();
    if (DrainFirst) Accept();
    // A large TCP message may need the entire byte budget. Give this group
    // a TCP-first pass if it competed with datagrams, even if a small one fit.
    if (AfterDatagrams > Before && Counters.InboxBackPressure != Pressure)
        NextVisit = Start;
    if (!DatagramFirst) ReceiveDatagrams();
    DatagramFirst = !DatagramFirst;
    return EResult::Ok;
}
} // namespace Maho::NetworkPrivate
