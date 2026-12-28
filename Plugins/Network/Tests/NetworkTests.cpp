// Copyright (c) 2026 Maho Engine contributors.
#include <MahoPlugins.h>
#include <Network/INetwork.h>

#include <array>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <stdexcept>
#include <thread>

namespace
{
using namespace Maho;
using namespace std::chrono_literals;
using EResult = ENetworkResult;
using EEvent = ENetworkEvent;
#define REQUIRE(Expr) do { if (!(Expr)) throw std::runtime_error(#Expr); } while (false)

constexpr auto Local = HAL::FEndpoint::Loopback(HAL::EIPFamily::IPv4);

using FBytes = std::vector<std::byte>;

template<class F>
void Until(F&& Ready)
{
    const auto Limit = std::chrono::steady_clock::now() + 4s;
    while (!Ready())
    {
        if (std::chrono::steady_clock::now() >= Limit) throw std::runtime_error("loopback deadline");
        std::this_thread::yield();
    }
}

FNetworkEvent Next(INetworkEndpoint& Endpoint)
{
    FNetworkEvent Event;
    Until([&]
    {
        REQUIRE(Endpoint.Pump() == EResult::Ok);
        return Endpoint.PollEvent(Event);
    });
    return Event;
}

struct FPair
{
    FConnectionId OnServer, OnClient;
};

FPair Join(INetworkEndpoint& Server, INetworkEndpoint& Client)
{
    FPair Pair;
    REQUIRE(Client.Connect(Server.LocalAddress(), Pair.OnClient) == EResult::Ok);
    REQUIRE(Pair.OnClient && Client.Send(Pair.OnClient, {}) == EResult::Connecting);
    FConnectionStats Connecting;
    REQUIRE(Client.ConnectionStats(Pair.OnClient, Connecting) && !Connecting.AvailablePayloadBytes);
    const auto Connected = Next(Client);
    REQUIRE(Connected.Type == EEvent::Connected && Connected.Connection == Pair.OnClient);
    REQUIRE(Connected.Remote == Server.LocalAddress());
    const auto Accepted = Next(Server);
    REQUIRE(Accepted.Type == EEvent::Connected && Accepted.Connection);
    Pair.OnServer = Accepted.Connection;
    REQUIRE(Pair.OnClient != Pair.OnServer);
    return Pair;
}

void Framing(INetwork& Factory)
{
    FNetworkConfig C;
    C.MaxConnections = 1;
    C.MaxInboxEvents = 1;
    C.MaxInboxBytes = C.MaxMessageBytes = C.MaxDatagramBytes = 257;
    C.MaxQueuedBytes = 268;
    C.MaxQueuedMessages = 2;
    C.BytesPerConnectionPerPump = 3;
    auto Server = Factory.CreateEndpoint(C);
    auto Client = Factory.CreateEndpoint(C);
    REQUIRE(Server && Client && Server->Listen(Local) == EResult::Ok);
    REQUIRE(Server->LocalAddress().Port && Server->Listen(Local) == EResult::AlreadyOpen);
    const auto Pair = Join(*Server, *Client);
    const auto Id = Pair.OnClient;
    FConnectionId Other = Id;
    REQUIRE(Client->Connect(Server->LocalAddress(), Other) == EResult::BackPressure && Other == Id);
    FBytes Packet(257);
    for (std::size_t I = 0; I < Packet.size(); ++I) Packet[I] = static_cast<std::byte>(I & 255u);
    const FBytes Tail(3, std::byte{7});
    REQUIRE(Client->Send(Pair.OnServer, Tail) == EResult::UnknownConnection);
    REQUIRE(Client->Send(Id, {}) == EResult::InvalidArgument);
    REQUIRE(Client->Send(Id, FBytes(258)) == EResult::TooLarge);
    FConnectionStats Sent, Received;
    REQUIRE(Client->ConnectionStats(Id, Sent) && Sent.AvailablePayloadBytes == Packet.size());
    REQUIRE(Client->Send(Id, Packet) == EResult::Ok);
    REQUIRE(Client->ConnectionStats(Id, Sent) && Sent.AvailablePayloadBytes == Tail.size());
    REQUIRE(Client->Send(Id, FBytes(4)) == EResult::BackPressure);
    REQUIRE(Client->Send(Id, Tail) == EResult::Ok);
    REQUIRE(Client->Send(Id, Tail) == EResult::BackPressure);
    REQUIRE(Client->ConnectionStats(Id, Sent) && Sent.QueuedMessages == 2 && Sent.QueuedBytes == 268);
    REQUIRE(!Sent.AvailablePayloadBytes);
    Until([&]
    {
        const auto Last = Sent.BytesSent;
        REQUIRE(Client->Pump() == EResult::Ok && Server->Pump() == EResult::Ok);
        REQUIRE(Client->ConnectionStats(Id, Sent) && Sent.BytesSent - Last <= 3);
        REQUIRE(Server->ConnectionStats(Pair.OnServer, Received));
        REQUIRE(Received.BufferedReceiveBytes <= 261);
        return Sent.MessagesSent == 2 && Received.ReceiveBackPressure > 0;
    });
    REQUIRE(!Sent.QueuedBytes && Sent.SendBackPressure == 2 && Sent.BytesSent == 268);
    REQUIRE(Sent.AvailablePayloadBytes == Packet.size());
    REQUIRE(Server->Stats().InboxBytes == 257 && Server->Stats().InboxEvents == 1);
    REQUIRE(Server->Stats().InboxBackPressure);
    const auto First = Next(*Server);
    REQUIRE(First.Type == EEvent::Message && First.Connection == Pair.OnServer && First.Payload == Packet);
    const auto Second = Next(*Server);
    REQUIRE(Second.Type == EEvent::Message && Second.Payload == Tail);
    REQUIRE(Server->Stats().InboxBytes == 0);
    REQUIRE(Client->Send(Id, Tail) == EResult::Ok);
    REQUIRE(Client->Disconnect(Id) == EResult::Ok);
    REQUIRE(!Client->ConnectionStats(Id, Sent) && !Sent.AvailablePayloadBytes);
    REQUIRE(Client->Disconnect(Id) == EResult::UnknownConnection);
    const auto End = Next(*Client);
    REQUIRE(End.Type == EEvent::Disconnected && End.Reason == EDisconnectReason::Local);
    REQUIRE(End.UnsentMessages == 1 && Client->Stats().UnsentMessages == 1);
    REQUIRE(Next(*Server).Type == EEvent::Disconnected);
    const auto NewPair = Join(*Server, *Client);
    REQUIRE(NewPair.OnServer != Pair.OnServer && NewPair.OnClient != Id);
    REQUIRE(Client->Send(Id, Tail) == EResult::UnknownConnection);
    REQUIRE(Server->Send(Pair.OnServer, Packet) == EResult::UnknownConnection);
}

void Replacement(INetwork& Factory)
{
    FNetworkConfig C;
    C.BytesPerConnectionPerPump = 2;
    C.MaxQueuedMessages = 3;
    C.MaxQueuedBytes = 18;
    auto Server = Factory.CreateEndpoint();
    auto Client = Factory.CreateEndpoint(C);
    REQUIRE(Server && Client && Server->Listen(Local) == EResult::Ok);
    const auto Id = Join(*Server, *Client).OnClient;
    const FBytes A(2, std::byte{1}), B(2, std::byte{2}), D(2, std::byte{3});
    REQUIRE(Client->Send(Id, A, {7}) == EResult::Ok);
    REQUIRE(Client->Send(Id, B) == EResult::Ok);
    REQUIRE(Client->Send(Id, D, {7}) == EResult::Ok);
    REQUIRE(Client->Send(Id, A, {8, std::chrono::steady_clock::now()}) == EResult::Expired);
    REQUIRE(Client->Send(Id, A, {0, std::chrono::steady_clock::now()}) == EResult::InvalidArgument);
    REQUIRE(Client->Send(Id, A, {8, std::chrono::steady_clock::now() + 10ms}) == EResult::Ok);
    REQUIRE(Client->Send(Id, FBytes(3), {7}) == EResult::BackPressure);
    std::this_thread::sleep_for(15ms);
    FConnectionStats Stats;
    Until([&]
    {
        REQUIRE(Client->Pump() == EResult::Ok);
        REQUIRE(Client->ConnectionStats(Id, Stats));
        return Stats.BytesSent == 8;
    });
    REQUIRE(Stats.Replaced == 1 && Stats.Expired == 1 && Stats.MessagesSent == 1);
    // The first two bytes of D have left. A newer sample may no longer erase it.
    REQUIRE(Client->Send(Id, A, {7}) == EResult::Ok);
    Until([&]
    {
        REQUIRE(Client->Pump() == EResult::Ok);
        REQUIRE(Client->ConnectionStats(Id, Stats));
        return Stats.QueuedMessages == 0;
    });
    REQUIRE(Next(*Server).Payload == B);
    REQUIRE(Next(*Server).Payload == D);
    REQUIRE(Next(*Server).Payload == A);
    REQUIRE(Stats.MessagesSent == 3 && Stats.Replaced == 1);
}

void Datagrams(INetwork& Factory)
{
    FNetworkConfig C;
    C.MaxDatagramBytes = 4;
    auto A = Factory.CreateEndpoint(C);
    auto B = Factory.CreateEndpoint();
    REQUIRE(A && B && A->Listen(Local) == EResult::Ok);
    REQUIRE(A->BindDatagram(Local) == EResult::Ok && A->BindDatagram(Local) == EResult::AlreadyOpen);
    REQUIRE(B->SendTo(A->DatagramAddress(), {}) == EResult::NotOpen);
    REQUIRE(B->BindDatagram(Local) == EResult::Ok);
    const auto Pair = Join(*A, *B);
    const FBytes Packet(4, std::byte{45});
    REQUIRE(A->SendTo(B->DatagramAddress(), FBytes(5)) == EResult::TooLarge);
    REQUIRE(B->SendTo(A->DatagramAddress(), FBytes(5)) == EResult::Ok);
    const auto Truncated = Next(*A);
    REQUIRE(Truncated.Type == EEvent::DatagramError && !Truncated.Connection && Truncated.Payload.empty());
    REQUIRE(Truncated.Error == HAL::ESocketError::Truncated && Truncated.Remote == B->DatagramAddress());
    REQUIRE(B->SendTo(A->DatagramAddress(), {}) == EResult::Ok);
    const auto Empty = Next(*A);
    REQUIRE(Empty.Type == EEvent::Datagram && Empty.Payload.empty());
    REQUIRE(B->Send(Pair.OnClient, Packet) == EResult::Ok && B->Pump() == EResult::Ok);
    REQUIRE(B->SendTo(A->DatagramAddress(), Packet) == EResult::Ok);
    bool Tcp = false, Udp = false;
    for (int I = 0; I < 2; ++I)
    {
        const auto Event = Next(*A);
        REQUIRE(Event.Payload == Packet);
        Tcp |= Event.Type == EEvent::Message && Event.Connection == Pair.OnServer;
        Udp |= Event.Type == EEvent::Datagram && !Event.Connection && Event.Remote == B->DatagramAddress();
    }
    REQUIRE(Tcp && Udp && A->Stats().DatagramsReceived == 2 && A->Stats().DatagramErrors == 1);
    REQUIRE(B->Stats().DatagramsSent == 3);
}

void Fairness(INetwork& Factory)
{
    FNetworkConfig C;
    C.MaxConnections = 4;
    C.ConnectionsPerPump = 2;
    C.MaxInboxEvents = 1;
    C.MaxQueuedBytes = 131072;
    C.MaxQueuedMessages = 1;
    C.DatagramsPerPump = 1;
    auto Server = Factory.CreateEndpoint(C);
    REQUIRE(Server && Server->Listen(Local) == EResult::Ok && Server->BindDatagram(Local) == EResult::Ok);
    std::array<std::unique_ptr<INetworkEndpoint>, 4> Clients;
    std::array<FPair, 4> Pairs;
    for (std::size_t I = 0; I < Clients.size(); ++I)
    {
        Clients[I] = Factory.CreateEndpoint();
        REQUIRE(Clients[I]);
        Pairs[I] = Join(*Server, *Clients[I]);
    }
    REQUIRE(Clients[0]->BindDatagram(Local) == EResult::Ok);

    // A full output queue for peer zero must not consume peer three's credit.
    const FBytes Marker(1, std::byte{123});
    REQUIRE(Server->Send(Pairs[0].OnServer, FBytes(131068)) == EResult::Ok);
    REQUIRE(Server->Send(Pairs[0].OnServer, Marker) == EResult::BackPressure);
    REQUIRE(Server->Send(Pairs[3].OnServer, Marker) == EResult::Ok);
    FConnectionStats Full;
    REQUIRE(Server->ConnectionStats(Pairs[3].OnServer, Full));
    REQUIRE(Full.QueuedBytes == 5 && Full.AvailablePayloadBytes == 0);
    FNetworkEvent Fast;
    Until([&]
    {
        REQUIRE(Server->Pump() == EResult::Ok && Clients[3]->Pump() == EResult::Ok);
        return Clients[3]->PollEvent(Fast);
    });
    REQUIRE(Fast.Type == EEvent::Message && Fast.Payload == Marker);

    // Four backlogged inputs, two visits, one event. UDP competes for that
    // same event. Every TCP peer must progress before any one drains its burst.
    constexpr std::size_t Burst = 32;
    for (std::size_t J = 0; J < Burst; ++J)
    {
        for (std::size_t I = 0; I < Clients.size(); ++I)
            REQUIRE(Clients[I]->Send(Pairs[I].OnClient, FBytes{std::byte(I), std::byte(J)}) == EResult::Ok);
        REQUIRE(Clients[0]->SendTo(Server->DatagramAddress(), Marker) == EResult::Ok);
    }
    for (auto& Client : Clients)
        for (std::size_t N = 0; N < Burst; ++N) REQUIRE(Client->Pump() == EResult::Ok);
    std::array<std::size_t, 4> Delivered{};
    std::size_t Udp = 0;
    for (std::size_t J = 0; J < Burst; ++J)
    {
        const auto Event = Next(*Server);
        REQUIRE(!Server->Stats().InboxEvents);
        if (Event.Type == EEvent::Datagram) { ++Udp; continue; }
        REQUIRE(Event.Type == EEvent::Message && Event.Payload.size() == 2);
        const auto I = std::to_integer<std::size_t>(Event.Payload[0]);
        REQUIRE(I < Clients.size() && Event.Connection == Pairs[I].OnServer);
        REQUIRE(Event.Payload[1] == std::byte(Delivered[I]));
        ++Delivered[I];
    }
    REQUIRE(Udp > 0);
    for (const auto Count : Delivered) REQUIRE(Count > 0);
    std::printf("budget 2/4, inbox 1: TCP %zu %zu %zu %zu, UDP %zu\n",
                Delivered[0], Delivered[1], Delivered[2], Delivered[3], Udp);

    // Saturate the last normal slot, then require a terminal for every peer.
    Until([&]
    {
        REQUIRE(Server->Pump() == EResult::Ok);
        return Server->Stats().InboxEvents == 1;
    });
    for (const auto& Pair : Pairs) REQUIRE(Server->Disconnect(Pair.OnServer) == EResult::Ok);
    REQUIRE(Server->Stats().Connections == 0 && Server->Stats().InboxEvents == 5);
    FNetworkEvent Event;
    REQUIRE(Server->PollEvent(Event) && Event.Type != EEvent::Disconnected);
    for (const auto& Pair : Pairs)
    {
        REQUIRE(Server->PollEvent(Event));
        REQUIRE(Event.Type == EEvent::Disconnected && Event.Connection == Pair.OnServer);
    }
    REQUIRE(!Server->PollEvent(Event));
}

void Timers(INetwork& Factory)
{
    FNetworkConfig C;
    C.HeartbeatInterval = 1ms;
    C.IdleTimeout = 0ms;
    C.BytesPerConnectionPerPump = 2;
    auto Server = Factory.CreateEndpoint();
    auto Client = Factory.CreateEndpoint(C);
    REQUIRE(Server && Client && Server->Listen(Local) == EResult::Ok);
    const auto Pair = Join(*Server, *Client);
    std::this_thread::sleep_for(3ms);
    REQUIRE(Client->Pump() == EResult::Ok);
    const FBytes Data(3, std::byte{44});
    REQUIRE(Client->Send(Pair.OnClient, Data) == EResult::Ok);
    FNetworkEvent Event;
    Until([&]
    {
        REQUIRE(Client->Pump() == EResult::Ok && Server->Pump() == EResult::Ok);
        return Server->PollEvent(Event);
    });
    FConnectionStats Stats;
    REQUIRE(Event.Type == EEvent::Message && Event.Payload == Data);
    REQUIRE(Server->ConnectionStats(Pair.OnServer, Stats));
    REQUIRE(Stats.BytesReceived >= 11 && Stats.MessagesReceived == 1 && Stats.HeartbeatsReceived > 0);

    C.HeartbeatInterval = 0ms;
    C.IdleTimeout = 20ms;
    Server = Factory.CreateEndpoint(C);
    Client = Factory.CreateEndpoint();
    REQUIRE(Server && Client && Server->Listen(Local) == EResult::Ok);
    const auto Idle = Join(*Server, *Client);
    const auto Timeout = Next(*Server);
    REQUIRE(Timeout.Connection == Idle.OnServer && Timeout.Type == EEvent::Disconnected);
    REQUIRE(Timeout.Reason == EDisconnectReason::Timeout && Server->Stats().Timeouts == 1);
    REQUIRE(!Server->ConnectionStats(Idle.OnServer, Stats));
}

void WireBoundaries(INetwork& Factory)
{
    using EError = HAL::ESocketError;
    FNetworkConfig C;
    C.MaxMessageBytes = 2;
    auto Server = Factory.CreateEndpoint(C);
    REQUIRE(Server && Server->Listen(Local) == EResult::Ok);
    const std::array<FBytes, 3> Incomplete{
        FBytes{std::byte{0}, std::byte{0}},
        FBytes{std::byte{0}, std::byte{0}, std::byte{0}, std::byte{2}, std::byte{7}},
        FBytes{std::byte{0}, std::byte{0}, std::byte{0}, std::byte{3}}};
    for (const auto& Tail : Incomplete)
    {
        HAL::FSocket Sender;
        REQUIRE(Sender.Open(Local.Family, HAL::ESocketType::TCP) == EError::None);
        const auto Start = Sender.Connect(Server->LocalAddress());
        REQUIRE(Start == EError::None || Start == EError::WouldBlock);
        Until([&]
        {
            const auto Result = Sender.FinishConnect();
            REQUIRE(Result == EError::None || Result == EError::WouldBlock);
            return Result == EError::None;
        });
        const auto Accepted = Next(*Server);
        REQUIRE(Accepted.Type == EEvent::Connected);
        FBytes Wire{std::byte{}, std::byte{}, std::byte{}, std::byte{1}, std::byte{42}};
        Wire.insert(Wire.end(), Tail.begin(), Tail.end());
        std::size_t Offset = 0;
        Until([&]
        {
            const auto Result = Sender.Send(std::span(Wire).subspan(Offset));
            REQUIRE(Result.Error == EError::None || Result.Error == EError::WouldBlock);
            Offset += Result.Bytes;
            return Offset == Wire.size();
        });
        REQUIRE(Sender.ShutdownWrite() == EError::None);
        const auto Complete = Next(*Server);
        REQUIRE(Complete.Type == EEvent::Message && Complete.Payload == FBytes{std::byte{42}});
        const auto End = Next(*Server);
        REQUIRE(End.Type == EEvent::Disconnected && End.Reason == EDisconnectReason::InvalidFrame);
        REQUIRE(End.Connection == Accepted.Connection && !Server->Stats().Connections);
    }
}

void InvalidLimits(INetwork& Factory)
{
    FNetworkConfig C;
    C.MaxInboxBytes = C.MaxMessageBytes - 1;
    REQUIRE(!Factory.CreateEndpoint(C));
    C = {};
    C.BytesPerConnectionPerPump = 0;
    REQUIRE(!Factory.CreateEndpoint(C));
    C = {};
    C.MaxInboxEvents = static_cast<std::size_t>(-1);
    REQUIRE(!Factory.CreateEndpoint(C));
    C = {};
    C.IdleTimeout = -1ms;
    REQUIRE(!Factory.CreateEndpoint(C));
}

void ByteFairness(INetwork& Factory)
{
    // An 8-byte frame competes with two 1-byte frames for an 8-byte inbox.
    // Credit based only on the final producer would always choose the same
    // two short frames at the expense of the frame in the middle.
    FNetworkConfig Config;
    Config.MaxInboxBytes = Config.MaxDatagramBytes = Config.MaxMessageBytes = 8;
    Config.MessagesPerConnectionPerPump = 1;
    Config.DatagramsPerPump = 1;
    auto Server = Factory.CreateEndpoint(Config);
    REQUIRE(Server && Server->Listen(Local) == EResult::Ok && Server->BindDatagram(Local) == EResult::Ok);
    std::array<std::unique_ptr<INetworkEndpoint>, 3> Clients;
    std::array<FPair, 3> Sessions;
    for (std::size_t I = 0; I < Clients.size(); ++I)
    {
        Clients[I] = Factory.CreateEndpoint();
        REQUIRE(Clients[I]);
        Sessions[I] = Join(*Server, *Clients[I]);
    }
    for (std::size_t I = 0; I < Clients.size(); ++I)
    {
        const FBytes Payload(I == 1 ? 8 : 1, std::byte(I));
        for (int N = 0; N < 32; ++N)
            REQUIRE(Clients[I]->Send(Sessions[I].OnClient, Payload) == EResult::Ok);
        FConnectionStats State;
        Until([&]
        {
            REQUIRE(Clients[I]->Pump() == EResult::Ok);
            REQUIRE(Clients[I]->ConnectionStats(Sessions[I].OnClient, State));
            return State.QueuedMessages == 0;
        });
    }

    REQUIRE(Clients[0]->BindDatagram(Local) == EResult::Ok);
    for (int WithUdp = 0; WithUdp <= 1; ++WithUdp)
    {
        std::array<int, 3> Counts{};
        for (int Round = 0; Round < 10; ++Round)
        {
            if (WithUdp) REQUIRE(Clients[0]->SendTo(Server->DatagramAddress(), FBytes(1)) == EResult::Ok);
            REQUIRE(Server->Pump() == EResult::Ok && Server->Stats().InboxBytes <= Config.MaxInboxBytes);
            FNetworkEvent Event;
            while (Server->PollEvent(Event))
            {
                if (Event.Type == EEvent::Datagram) continue;
                REQUIRE(Event.Type == EEvent::Message);
                const auto I = std::to_integer<std::size_t>(Event.Payload.front());
                REQUIRE(I < Clients.size() && Event.Connection == Sessions[I].OnServer);
                ++Counts[I];
            }
        }
        std::printf("byte pressure, UDP %d: TCP %d %d %d\n", WithUdp, Counts[0], Counts[1], Counts[2]);
        REQUIRE(Counts[0] && Counts[1] && Counts[2]);
    }
}

void StalledReader(INetwork& Factory)
{
    // Leave the slow receiver completely unpumped until the OS would block.
    // Autotuning varies by host; cap the experiment at 8 MiB even if it fits.
    constexpr std::size_t FrameBytes = 65536;
    FNetworkConfig Config;
    Config.MaxQueuedBytes = 4 * FrameBytes;
    Config.MaxQueuedMessages = 4;
    Config.ConnectionsPerPump = 1;
    Config.HeartbeatInterval = 0ms;
    auto Server = Factory.CreateEndpoint(Config);
    auto Slow = Factory.CreateEndpoint(Config);
    auto Fast = Factory.CreateEndpoint(Config);
    REQUIRE(Server && Slow && Fast && Server->Listen(Local) == EResult::Ok);
    const auto SlowId = Join(*Server, *Slow).OnServer;
    const auto FastId = Join(*Server, *Fast).OnServer;
    FBytes Payload(FrameBytes - 4, std::byte{0x55});
    FConnectionStats Stats;
    std::size_t Produced = 0;
    Until([&]
    {
        while (Produced < 128)
        {
            Payload.front() = std::byte(Produced);
            const auto Result = Server->Send(SlowId, Payload);
            if (Result == EResult::BackPressure) break;
            REQUIRE(Result == EResult::Ok);
            ++Produced;
        }
        REQUIRE(Server->Pump() == EResult::Ok);
        REQUIRE(Server->ConnectionStats(SlowId, Stats));
        REQUIRE(Stats.QueuedBytes <= Config.MaxQueuedBytes && Stats.QueuedMessages <= 4);
        return Stats.WouldBlockSends >= 3 || Produced == 128;
    });
    REQUIRE(Stats.SendBackPressure > 0 && Stats.PeakQueuedBytes == Config.MaxQueuedBytes);
    const FBytes Ping{std::byte{0x74}};
    REQUIRE(Server->Send(FastId, Ping) == EResult::Ok);
    FNetworkEvent Event;
    Until([&]
    {
        REQUIRE(Server->Pump() == EResult::Ok && Fast->Pump() == EResult::Ok);
        return Fast->PollEvent(Event);
    });
    REQUIRE(Event.Type == EEvent::Message && Event.Payload == Ping);

    std::size_t Received = 0;
    Until([&]
    {
        REQUIRE(Server->Pump() == EResult::Ok && Slow->Pump() == EResult::Ok);
        while (Slow->PollEvent(Event))
        {
            Payload.front() = std::byte(Received);
            REQUIRE(Event.Type == EEvent::Message && Event.Payload == Payload);
            ++Received;
        }
        return Received == Produced;
    });
    REQUIRE(Server->ConnectionStats(SlowId, Stats));
    REQUIRE(Stats.MessagesSent == Received && !Stats.QueuedBytes && !Stats.QueuedMessages);
    std::printf("stalled receiver: %zu x 64 KiB, peak %zu, would-block %zu, partial %zu\n",
                Received, Stats.PeakQueuedBytes, static_cast<std::size_t>(Stats.WouldBlockSends),
                static_cast<std::size_t>(Stats.PartialSends));
}

void Burst(INetwork& Factory)
{
    auto Server = Factory.CreateEndpoint();
    auto Client = Factory.CreateEndpoint();
    REQUIRE(Server && Client && Server->Listen(Local) == EResult::Ok);
    const auto Id = Join(*Server, *Client).OnClient;
    for (std::size_t I = 0; I < 256; ++I)
        REQUIRE(Client->Send(Id, FBytes(32, std::byte(I))) == EResult::Ok);
    std::size_t Count = 0;
    Until([&]
    {
        REQUIRE(Client->Pump() == EResult::Ok && Server->Pump() == EResult::Ok);
        FNetworkEvent Event;
        while (Server->PollEvent(Event))
        {
            REQUIRE(Event.Type == EEvent::Message && Event.Payload == FBytes(32, std::byte(Count)));
            ++Count;
        }
        return Count == 256;
    });
    FConnectionStats Stats;
    REQUIRE(Client->ConnectionStats(Id, Stats));
    REQUIRE(Stats.MessagesSent == 256 && Stats.BytesSent == 256 * 36 && !Stats.QueuedBytes);
    if (!Stats.WouldBlockSends && !Stats.PartialSends)
        REQUIRE(Stats.SendCalls == MAHO_EXPECT_SENDS);
    std::printf("burst: 256 x 32 bytes, %zu send calls\n", static_cast<std::size_t>(Stats.SendCalls));
}

void Run(FModuleManager& Modules, FServiceRegistry& Registry)
{
    REQUIRE(Modules.InstallBatch(Plugins, std::filesystem::current_path()));
    auto Service = Registry.Acquire<INetwork>();
    REQUIRE(Service && !GetService<INetwork>());
    InvalidLimits(*Service);
    Framing(*Service);
    Replacement(*Service);
    Datagrams(*Service);
    Fairness(*Service);
    ByteFairness(*Service);
    StalledReader(*Service);
    Burst(*Service);
    Timers(*Service);
    WireBoundaries(*Service);
    auto Endpoint = Service->CreateEndpoint();
    REQUIRE(Endpoint && Endpoint->Listen(Local) == EResult::Ok);
    REQUIRE(Modules.BeginUninstall("Network").IsPending());
    REQUIRE(!Registry.Acquire<INetwork>() && !Service->CreateEndpoint());
    REQUIRE(Endpoint->Pump() == EResult::Stopping);
    Endpoint.reset();
    Service.Reset();
    REQUIRE(Modules.Wait() && Registry.Count() == 0);
}
} // namespace

int main()
{
    FServiceRegistry Registry;
    FModuleManager Modules(Registry);
    bool Passed = false;
    try { Run(Modules, Registry); Passed = true; }
    catch (const std::exception& Error) { std::fprintf(stderr, "Network: %s\n", Error.what()); }
    catch (...) { std::fprintf(stderr, "Network: unexpected test failure\n"); }
    if (Modules.GetOperationStatus() == EModuleOperationStatus::Pending && !Modules.Wait()) Passed = false;
    if (Modules.GetOperationStatus() == EModuleOperationStatus::Blocked || !Modules.UninstallAll())
        std::_Exit(EXIT_FAILURE);
    return Registry.Count() == 0 && Passed ? 0 : 1;
}
