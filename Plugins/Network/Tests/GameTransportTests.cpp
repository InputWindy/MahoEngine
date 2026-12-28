// Copyright (c) 2026 Maho Engine contributors.
#include <MahoPlugins.h>
#include <Network/IGameTransport.h>
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <thread>

namespace
{
using namespace Maho;
using namespace std::chrono_literals;
using R = ENetworkResult;
using E = EPeerEvent;
using D = EDelivery;
using FClock = std::chrono::steady_clock;
constexpr auto V4 = HAL::EIPFamily::IPv4;
constexpr auto Tag = std::byte{42};
#define CHECK(...) do { if (!(__VA_ARGS__)) { std::fprintf(stderr, "GameTransport %d: %s\n", __LINE__, #__VA_ARGS__); \
    return false; } } while (false)

bool Wait(IGameSession& Session, FPeerEvent& Out)
{
    const auto End = FClock::now() + 8s;
    do
    {
        CHECK(Session.Pump() == R::Ok);
        if (Session.PollEvent(Out)) return true;
        std::this_thread::sleep_for(1ms);
    } while (FClock::now() < End);
    return false;
}

bool Listen(IGameSession& Session, HAL::FEndpoint& Local)
{
    for (unsigned I = 0; I < 8; ++I)
    {
        HAL::FSocket Probe;
        CHECK(Probe.Open(V4, HAL::ESocketType::UDP) == HAL::ESocketError::None);
        CHECK(Probe.Bind(HAL::FEndpoint::Loopback(V4)) == HAL::ESocketError::None);
        CHECK(Probe.LocalEndpoint(Local) == HAL::ESocketError::None);
        Probe.Close();
        if (Session.Listen(Local) == R::Ok) return true;
    }
    return false;
}

bool Connect(IGameSession& Session, HAL::FEndpoint Local, FPeerId& Client, FPeerId& Server)
{
    CHECK(Session.Connect(Local, Client) == R::Ok && Client);
    CHECK(Session.Window(Client, D::Ordered).Result == R::Connecting);
    FPeerEvent Event;
    CHECK(Wait(Session, Event) && Event.Type == E::Incoming && Event.Peer != Client);
    Server = Event.Peer;
    CHECK(Session.Accept(Server) == R::Ok && Session.Accept(Server) == R::InvalidArgument);
    FPeerId Other;
    CHECK(Session.Connect(Local, Other) == R::ResourceExhausted && !Other);
    bool A = false, B = false;
    for (int I = 0; I < 2; ++I)
    {
        CHECK(Wait(Session, Event) && Event.Type == E::Connected);
        A |= Event.Peer == Client;
        B |= Event.Peer == Server;
        FPeerStats Stats;
        CHECK(Session.Stats(Event.Peer, Stats) && Stats.Connected && Stats.Encrypted && !Stats.Authenticated);
    }
    return A && B;
}

bool CheckMessages(IGameSession& S, FPeerId Client, FPeerId Server)
{
    constexpr std::size_t Size = 64 * 1024;
    FPeerEvent Event;
    const auto Window = S.Window(Client, D::Independent);
    CHECK(Window.Result == R::Ok && Window.AvailableBytes == 16499 && Window.SharesOrderedCredit);
    std::vector<std::byte> Data(Size + 1, std::byte{86});
    CHECK(S.Send(Client, {D::Ordered, Tag, {}}) == R::InvalidArgument);
    CHECK(S.Send(Client, {D::Ordered, Tag, Data}) == R::TooLarge);
    CHECK(S.Send(Client, {D::Independent, Tag, std::span(Data).first(Window.AvailableBytes + 1)}) == R::TooLarge);
    CHECK(S.Window(Client, D::Ordered).AvailableBytes == Size);

    // Fill the sender while withholding all application receives. Verify the
    // admitted prefix byte-for-byte even when fragmented across UDP packets.
    Data.resize(Size);
    unsigned Sent = 0;
    for (; Sent < 32; ++Sent)
    {
        Data[0] = std::byte(Sent);
        const auto Result = S.Send(Client, {D::Ordered, Tag, Data});
        if (Result == R::BackPressure) break;
        CHECK(Result == R::Ok);
    }
    CHECK(Sent && Sent < 32);
    for (unsigned I = 0; I < Sent; ++I)
    {
        CHECK(Wait(S, Event) && Event.Peer == Server && Event.Type == E::Message);
        Data[0] = std::byte(I);
        CHECK(Event.Delivery == D::Ordered && Event.Tag == Tag && Event.Body == Data);
    }
    // The library may discard independent traffic. The observable delivery
    // mode of every received sample must still be Independent.
    Data.resize(Window.AvailableBytes);
    const auto Deadline = FClock::now() + 5s;
    auto Next = FClock::now();
    bool Received = false;
    while (!Received && FClock::now() < Deadline)
    {
        if (FClock::now() >= Next)
        {
            const auto Result = S.Send(Server, {D::Independent, Tag, Data});
            CHECK(Result == R::Ok || Result == R::BackPressure);
            Next = FClock::now() + 150ms;
        }
        CHECK(S.Pump() == R::Ok);
        if (S.PollEvent(Event))
        {
            CHECK(Event.Type == E::Message && Event.Peer == Client && Event.Tag == Tag);
            CHECK(Event.Delivery == D::Independent && Event.Body == Data);
            Received = true;
        }
        std::this_thread::sleep_for(1ms);
    }
    CHECK(Received);
    std::printf("ordered_bytes=%zu admitted=%u pressure=1 independent_bytes=%zu encrypted=1\n",
        Size, Sent, Data.size());
    return true;
}

bool Run(FModuleManager& Modules, FServiceRegistry& Registry, bool Full)
{
    CHECK(Modules.InstallBatch(Plugins, std::filesystem::current_path()));
    auto Service = Registry.Acquire<IGameTransport>();
    CHECK(Service);
    FGameTransportConfig C;
    C.MaxPeers = 8192;
    CHECK(!Service->Open(C));
    C.MaxPeers = 2;
    // A 4094-byte body plus tag fits, but the undecoded reliable header
    // already exceeds the buffer. Never accept a permanently wedged stream.
    C.MaxMessageBytes = 4094;
    C.ReceiveBufferBytes = 4096;
    CHECK(!Service->Open(C));
    C.MaxMessageBytes = 65536;
    C.ReceiveBufferBytes = C.MaxMessageBytes + 1317;
    C.SendBufferBytes = 65536;
    CHECK(!Service->Open(C));
    C.SendBufferBytes = 2 * 65536;
    auto Session = Service->Open(C);
    CHECK(Session && !Service->Open(C));
    HAL::FEndpoint Local;
    CHECK(Session->Listen(HAL::FEndpoint::Loopback(V4)) == R::InvalidArgument);
    CHECK(Listen(*Session, Local) && Session->Listen(Local) == R::AlreadyOpen);
    FPeerId Client, Server;
    CHECK(Connect(*Session, Local, Client, Server));
    CHECK(!FGameRoute(Client, static_cast<D>(55)).IsValid());
    if (Full)
    {
        CHECK(CheckMessages(*Session, Client, Server));
        CHECK(Session->Disconnect(Client) == R::Ok);
        CHECK(Session->Disconnect(Client) == R::UnknownConnection);
        FPeerEvent Event;
        CHECK(Wait(*Session, Event) && Event.Type == E::Disconnected && Event.Peer == Client &&
              Event.Reason == EPeerClose::Local);
        CHECK(Wait(*Session, Event) && Event.Type == E::Disconnected && Event.Peer == Server);
        FPeerId NewClient, NewServer;
        CHECK(Connect(*Session, Local, NewClient, NewServer));
        CHECK(NewClient != Client && NewServer != Server);
        CHECK(Session->Window(Client, D::Ordered).Result == R::UnknownConnection);
        CHECK(Session->Disconnect(Server) == R::UnknownConnection);
        // Releasing the session must not shut down shared code or the
        // private descriptor tables before the module itself goes away.
        Session.reset();
        Session = Service->Open(C);
        CHECK(Session && Listen(*Session, Local) && Connect(*Session, Local, Client, Server));
    }
    // Stop with two open connections. Release the session and service lease
    // separately. The service thread must stop before code can be unloaded.
    CHECK(Modules.BeginUninstall("GameTransport").IsPending());
    CHECK(!Registry.Acquire<IGameTransport>() && !Service->Open(C));
    CHECK(Session->Pump() == R::Stopping && Modules.WaitFor(0ms).IsPending());
    Session.reset();
    CHECK(Modules.WaitFor(0ms).IsPending());
    Service.Reset();
    CHECK(Modules.WaitFor(3s) && !Registry.Count());
    return true;
}
}

int main()
{
    FServiceRegistry Registry;
    FModuleManager Manager(Registry);
    for (int I = 0; I < 5; ++I)
    {
        if (!Run(Manager, Registry, I == 0))
        {
            if (Manager.GetOperationStatus() == EModuleOperationStatus::Pending) (void)Manager.WaitFor(5s);
            if (!Manager.UninstallAll()) std::_Exit(1);
            return 1;
        }
    }
}
