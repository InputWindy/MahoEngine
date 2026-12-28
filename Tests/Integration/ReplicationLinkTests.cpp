// Copyright (c) 2026 Maho Engine contributors.
#include <EntryPoint.h>
#include <Network/IGameTransport.h>
#include <ReplicationNetwork/EndpointLink.h>

#include <chrono>
#include <cstdio>
#include <thread>
#include <utility>

namespace
{
using namespace Maho;
using namespace Maho::Gameplay;
using namespace std::chrono_literals;
using N = ENetworkResult;
using E = ENetworkEvent;
using R = EReplicationResult;
using FGame = TGameplayFramework<ESpaceDimType::Space2D>;
using FBytes = std::vector<std::byte>;
constexpr FReplicationScope Scope{48, 1, 2};
constexpr auto Local = HAL::FEndpoint::Loopback(HAL::EIPFamily::IPv4);
#define CHECK(...) do { if (!(__VA_ARGS__)) { std::fprintf(stderr,"Link %d: %s\n", __LINE__, #__VA_ARGS__); \
    return false; } } while(false)

struct FPeers
{
    FGame A, B;
    FReplicationFeature* Source = A.AddFeature<FReplicationFeature>(48);
    FReplicationFeature* Dest = B.AddFeature<FReplicationFeature>(48);
    TServiceLease<INetwork> Network = GetService<INetwork>();
    std::unique_ptr<INetworkEndpoint> Tx, Rx;
    std::optional<FReplicationLink> Publish, Subscribe;
    FConnectionId Server{}, Client{};
    std::vector<FReplicationRecord> Scene;
    std::vector<FReplicationRecord> Installed;

    bool Pump()
    {
        return Tx->Pump() == N::Ok && Rx->Pump() == N::Ok;
    }
    bool Wait(INetworkEndpoint& Net, FNetworkEvent& Event)
    {
        const auto End = std::chrono::steady_clock::now() + 2s;
        do
        {
            if (!Pump()) return false;
            if (Net.PollEvent(Event)) return true;
            std::this_thread::yield();
        } while (std::chrono::steady_clock::now() < End);
        return false;
    }
    bool Start(bool Mixed, std::size_t History = 4,
        FCommandLimits Receiver = {}, FCommandLimits Sender = {},
        std::size_t PumpBytes = FNetworkConfig{}.BytesPerConnectionPerPump,
        std::size_t Slots = 1)
    {
        CHECK(Source && Dest && Network && A.Initialize() && B.Initialize());
        FReplicationLimits Limits;
        Limits.MaxInFlight = 4;
        CHECK(Source->Open({Scope, EReplicationRole::Publisher, Limits, Receiver}));
        Limits.MaxInFlight = History;
        CHECK(Dest->Open({Scope, EReplicationRole::Subscriber, Limits, Sender}));
        FNetworkConfig C;
        C.MaxQueuedMessages = Slots;
        C.BytesPerConnectionPerPump = PumpBytes;
        Tx = Network->CreateEndpoint(C);
        Rx = Network->CreateEndpoint(C);
        CHECK(Tx && Rx && Tx->Listen(Local) == N::Ok);
        CHECK(Rx->Connect(Tx->LocalAddress(), Client) == N::Ok);
        FNetworkEvent Open;
        CHECK(Wait(*Tx, Open) && Open.Type == E::Connected);
        Server = Open.Connection;
        CHECK(Wait(*Rx, Open) && Open.Type == E::Connected && Open.Connection == Client);
        if (Mixed)
        {
            CHECK(Tx->BindDatagram(Local) == N::Ok && Rx->BindDatagram(Local) == N::Ok);
            Publish.emplace(*Source, Scope, FEndpointRoute{Server, FDatagramPath{Rx->DatagramAddress(), 240, 1}});
            Subscribe.emplace(*Dest, Scope, FEndpointRoute{Client, FDatagramPath{Tx->DatagramAddress(), 240, 1}});
        }
        else
        {
            Publish.emplace(*Source, Scope, FEndpointRoute{Server});
            Subscribe.emplace(*Dest, Scope, FEndpointRoute{Client});
        }
        for (std::uint64_t I = 1; I <= 20; ++I)
            Scene.push_back({{I, 1, 2}, FBytes(48, std::byte(I))});
        return true;
    }

    FReplicationDelivery Send(std::size_t Budget = 148)
    {
        return Publish->Publish(*Tx, A, Budget,
            [&](const IECSRegistry&, FReplicationScope) { return std::span(Scene); });
    }
    struct FSwap
    {
        std::vector<FReplicationRecord>* Out;
        std::vector<FReplicationRecord> New;
        void operator()(IECSRegistry&) noexcept { Out->swap(New); }
    };
    FReplicationDelivery Apply(const FNetworkEvent& Event)
    {
        return Subscribe->Receive(Event, B, [&](const IECSRegistry&, FReplicationScope,
            FReplicationView, FReplicationView V)
        {
            FSwap Plan{&Installed, {}};
            for (auto& Row : V.Records) Plan.New.push_back({Row.Key, FBytes(Row.Payload.begin(), Row.Payload.end())});
            return std::optional<FSwap>(std::move(Plan));
        });
    }
    bool Ack()
    {
        CHECK(Subscribe->Flush(*Rx, 1) == N::Ok);
        FNetworkEvent Event;
        CHECK(Wait(*Tx, Event) && Publish->Receive(Event).Accepted());
        return true;
    }
    bool Decide(unsigned Step)
    {
        FNetworkEvent Event;
        CHECK(Dest->Commands(Scope)->Submit(Step, {1, 1, 2}, 1, {}) == ECommandResult::Success);
        CHECK(Subscribe->Flush(*Rx, 1) == N::Ok && Wait(*Tx, Event));
        CHECK(Publish->Receive(Event).Accepted());
        return Source->DecideNext(A, Scope, [](auto&, auto, auto) noexcept { return true; });
    }
};

bool SingleSlot()
{
    FPeers P;
    CHECK(P.Start(false));
    for (std::size_t I = 0; I < P.Scene.size(); ++I)
    {
        CHECK(P.Send().Accepted());
        const auto Sequence = P.Source->State(Scope)->Staged().Sequence;
        CHECK(P.Send().Transport == N::BackPressure);
        CHECK(P.Source->State(Scope)->Staged().Sequence == Sequence);
        FNetworkEvent Event;
        CHECK(P.Wait(*P.Rx, Event) && P.Apply(Event).Accepted());
        CHECK(P.Installed.size() == I + 1 && P.Ack());
    }
    CHECK(P.Installed == P.Scene);
    // With fresh ACKs every pump the first message slot must still rotate.
    auto* Out = P.Dest->Commands(Scope);
    for (int I = 0; I < 12; ++I)
        CHECK(Out->Submit(1, {1, 1, 2}, 1, {}) == ECommandResult::Success);
    for (int I = 0; I < 40; ++I)
    {
        CHECK(P.A.Tick({}) == EGameplayTickResult::Success);
        CHECK(P.Send().Accepted());
        FNetworkEvent Event;
        CHECK(P.Wait(*P.Rx, Event) && P.Apply(Event).Accepted());
        const auto F = P.Subscribe->Flush(*P.Rx, 8);
        CHECK(F == N::Ok || F == N::BackPressure);
        CHECK(P.Wait(*P.Tx, Event) && P.Publish->Receive(Event).Accepted());
    }
    CHECK(P.Source->Received(Scope)->Pending() == 12);
    return true;
}

bool CommandPressure()
{
    using C = ECommandResult;
    for (const auto Expected : {C::WindowFull, C::Capacity})
    {
        // Both commands fit individually. Only the subscriber has room for
        // both at once. Exercise the count and encoded-byte limits separately.
        FPeers P;
        const FCommandLimits Sender{2, 0, 2 * KCommandHeaderBytes};
        auto Receiver = Sender;
        if (Expected == C::WindowFull) Receiver.MaxPending = 1;
        else Receiver.MaxBufferedBytes = KCommandHeaderBytes;
        CHECK(P.Start(false, 4, Receiver, Sender));
        auto* Out = P.Dest->Commands(Scope);
        const auto* In = P.Source->Received(Scope);
        CHECK(Out && In);
        FNetworkEvent First, Held;
        CHECK(Out->Submit(10, {1, 1, 2}, 1, {}) == C::Success);
        CHECK(Out->Submit(20, {1, 1, 2}, 1, {}) == C::Success);
        CHECK(P.Subscribe->Flush(*P.Rx, 1) == N::Ok && P.Wait(*P.Tx, First));
        CHECK(P.Publish->Receive(First).Accepted());
        CHECK(P.Subscribe->Flush(*P.Rx, 1) == N::Ok && P.Wait(*P.Tx, Held));
        const auto Blocked = P.Publish->Receive(Held);
        CHECK(Blocked.Transport == N::Ok && Blocked.Command == Expected && !Blocked.Accepted());
        CHECK(In->Pending() == 1 && In->Next().Sequence == 1 && Out->Pending() == 2);

        std::uint64_t Steps = 0;
        auto Decide = [&](IECSRegistry&, FReplicationScope, const FCommandView& Command) noexcept
        {
            Steps += Command.Step;
            return Command.Sequence == 1;
        };
        FNetworkEvent Receipt;
        CHECK(P.Source->DecideNext(P.A, Scope, Decide) && !In->Pending() && Steps == 10);
        CHECK(P.Publish->Flush(*P.Tx, 1) == N::Ok && P.Wait(*P.Rx, Receipt));
        CHECK(P.Apply(Receipt).Decisions.Accepted(1) && Out->Confirmed() == 1 && Out->Pending() == 1);
        // The transport has already delivered #2. Flushing the subscriber
        // again cannot repair a dropped event on this live ordered route.
        CHECK(P.Subscribe->Flush(*P.Rx, 1) == N::Ok);
        FConnectionStats Stats;
        CHECK(P.Rx->ConnectionStats(P.Client, Stats) && !Stats.QueuedMessages && Stats.MessagesSent == 2);
        CHECK(P.Publish->Receive(Held).Command == C::Success && In->Next().Sequence == 2);
        CHECK(P.Publish->Receive(Held).Command == C::Duplicate && In->Pending() == 1);
        CHECK(P.Source->DecideNext(P.A, Scope, Decide) && !In->Pending() && Steps == 30);
        CHECK(P.Publish->Receive(Held).Command == C::Stale && !P.Source->DecideNext(P.A, Scope, Decide));
        CHECK(P.Publish->Flush(*P.Tx, 1) == N::Ok && P.Wait(*P.Rx, Receipt));
        const auto Done = P.Apply(Receipt);
        CHECK(Done.Accepted() && Done.Decisions.First == 2 && Done.Decisions.Last == 2 &&
            !Done.Decisions.Accepted(2) && Out->Confirmed() == 2 && !Out->Pending() && Steps == 30);
    }
    return true;
}

bool SubscriberBatch(std::size_t Slots)
{
    FPeers P;
    CHECK(P.Start(false, 4, {}, {}, 4096, Slots));
    P.Scene.resize(1);
    FNetworkEvent Event;
    CHECK(P.Send().Accepted() && P.Wait(*P.Rx, Event) && P.Apply(Event).Accepted() && P.Ack());
    P.Scene.front().Payload.front() = std::byte{47};
    CHECK(P.Send().Accepted() && P.Wait(*P.Rx, Event) && P.Apply(Event).Accepted());
    auto* Out = P.Dest->Commands(Scope);
    for (unsigned I = 1; I <= 3; ++I)
        CHECK(Out->Submit(I, {1, 1, 2}, 1, {}) == ECommandResult::Success);
    // The last admission was an ACK. Deliver one command before the next
    // ACK, then use remaining credit for commands in sequence.
    const EReplicationMessage Expected[] = {EReplicationMessage::Command,
        EReplicationMessage::Applied, EReplicationMessage::Command, EReplicationMessage::Command};
    for (std::size_t Next = 0; Next < std::size(Expected);)
    {
        const auto Result = P.Subscribe->Flush(*P.Rx, 8);
        FConnectionStats Stats;
        CHECK(P.Rx->ConnectionStats(P.Client, Stats));
        const auto Remaining = std::size(Expected) - Next;
        CHECK(Stats.QueuedMessages == (std::min)(Slots, Remaining));
        CHECK(Result == (Slots < Remaining ? N::BackPressure : N::Ok));
        for (std::size_t I = 0; I < Stats.QueuedMessages; ++I)
        {
            CHECK(P.Wait(*P.Tx, Event) && P.Publish->Receive(Event).Accepted());
            const auto Message = FEndpointRoute{P.Server}.Inspect(Event);
            CHECK(Message && Message->Tag == std::byte(Expected[Next]));
            ++Next;
        }
    }
    CHECK(P.Source->Received(Scope)->Pending() == 3 && !P.Source->State(Scope)->Outstanding());
    return true;
}

bool Mixed()
{
    FPeers P;
    CHECK(P.Start(true));
    FNetworkEvent First, Second;
    CHECK(P.Send().Accepted() && P.Wait(*P.Rx, First) && First.Type == E::Datagram);
    CHECK(P.Send().Accepted() && P.Wait(*P.Rx, Second) && Second.Type == E::Datagram);
    const auto From = First.Remote;
    First.Remote.Port ^= 1;
    CHECK(!P.Apply(First).Accepted() && P.Installed.empty());
    First.Remote = From;
    // Hold the first datagram. The second names the missing first baseline.
    CHECK(P.Apply(Second).State == R::BasePending && P.Installed.empty());
    P.Subscribe->RequestRebuild();
    CHECK(P.Ack() && P.Publish->NeedsPublication());
    CHECK(P.Send().Accepted());
    FNetworkEvent Received;
    CHECK(P.Wait(*P.Rx, Received) && P.Apply(Received).Accepted());
    CHECK(P.Apply(First).State == R::Stale && P.Apply(Second).State == R::Stale);
    CHECK(P.Ack());
    for (std::size_t I = 0; I < 32 && P.Installed != P.Scene; ++I)
    {
        CHECK(P.Send().Accepted());
        CHECK(P.Wait(*P.Rx, Received) && Received.Payload.size() <= 240);
        CHECK(P.Apply(Received).Accepted() && P.Ack());
    }
    CHECK(P.Installed == P.Scene);
    // Drop the last changed datagram, then its application ACK. There are
    // no more simulation changes to incidentally force progress.
    P.Scene[4].Payload[0] = std::byte{33};
    CHECK(P.Send().Accepted() && P.Wait(*P.Rx, Received));
    CHECK(P.Send().State == R::Unchanged && P.Wait(*P.Rx, Received));
    CHECK(P.Apply(Received).Accepted() && P.Installed == P.Scene);
    CHECK(P.Send().State == R::Unchanged && P.Wait(*P.Rx, Received));
    CHECK(P.Apply(Received).State == R::Duplicate && P.Ack());
    CHECK(!P.Source->State(Scope)->Outstanding());
    // Delayed data from a retired path cannot cross a rebind to the same address.
    P.Scene[2].Payload[0] = std::byte{61};
    CHECK(P.Send().Accepted() && P.Wait(*P.Rx, Received));
    P.Subscribe.emplace(*P.Dest, Scope, FEndpointRoute{P.Client, FDatagramPath{P.Tx->DatagramAddress(), 240, 2}});
    P.Publish.emplace(*P.Source, Scope, FEndpointRoute{P.Server, FDatagramPath{P.Rx->DatagramAddress(), 240, 2}});
    CHECK(!P.Apply(Received).Accepted() && P.Installed[2].Payload[0] != std::byte{61});
    P.Scene.clear();
    CHECK(P.Send().Accepted() && P.Wait(*P.Rx, Received));
    CHECK(P.Apply(Received).Accepted() && P.Installed.empty() && P.Ack());
    // Commands and their receipts never enter the datagram path.
    auto* Out = P.Dest->Commands(Scope);
    CHECK(Out->Submit(8, {2, 1, 2}, 1, {}) == ECommandResult::Success);
    CHECK(P.Subscribe->Flush(*P.Rx, 1) == N::Ok);
    CHECK(P.Wait(*P.Tx, Received) && Received.Type == E::Message && P.Publish->Receive(Received).Accepted());
    CHECK(P.Source->DecideNext(P.A, Scope, [](auto&, auto, auto) noexcept { return true; }));
    CHECK(P.Publish->Flush(*P.Tx, 1) == N::Ok);
    CHECK(P.Wait(*P.Rx, Received) && Received.Type == E::Message && P.Apply(Received).Decisions.Accepted(1));
    return true;
}

bool PublisherContention()
{
    FPeers P;
    CHECK(P.Start(false));
    unsigned Images = 0, Decisions = 0;
    auto* Out = P.Dest->Commands(Scope);
    const auto Project = [&](const IECSRegistry&, FReplicationScope) { return std::span(P.Scene); };
    for (unsigned I = 1; I <= 40; ++I)
    {
        CHECK(Out->Submit(I, {1, 1, 2}, 1, {}) == ECommandResult::Success);
        FNetworkEvent Event;
        while (P.Source->Received(Scope)->Pending() == 0)
        {
            const auto R1 = P.Subscribe->Flush(*P.Rx, 1);
            CHECK(R1 == N::Ok && P.Wait(*P.Tx, Event) && P.Publish->Receive(Event).Accepted());
        }
        CHECK(P.Source->DecideNext(P.A, Scope, [](auto&, auto, auto) noexcept { return true; }));
        CHECK(P.A.Tick({}) == EGameplayTickResult::Success);
        const auto Progress = P.Publish->AdvancePublisher(*P.Tx, P.A, 4096, Project);
        CHECK(Progress.Image.Accepted() || Progress.Image.Transport == N::BackPressure);
        CHECK(Progress.Decisions == N::Ok || Progress.Decisions == N::BackPressure);
        CHECK(P.Wait(*P.Rx, Event));
        const auto R2 = P.Apply(Event);
        CHECK(R2.Accepted());
        if (R2.Decisions.First) ++Decisions;
        else ++Images;
    }
    CHECK(Images == 20 && Decisions == 20 && P.Installed == P.Scene);
    return true;
}

// With one queue slot, only the admissions matter. A partial TCP write
// and retries before Pump must leave the next free slot to the same side.
bool PublisherPartialWrites(std::size_t PumpBytes, unsigned Attempts)
{
    FPeers P;
    CHECK(P.Start(false, 4, {}, {}, PumpBytes));
    P.Scene.resize(1); // 80 header + 20 operation + 48 payload + 1 tag + 4 framing
    auto* Out = P.Dest->Commands(Scope);
    const auto Project = [&](const IECSRegistry&, FReplicationScope) { return std::span(P.Scene); };
    // First receipt wins the initial slot. Both kinds now have work and the
    // image gets the next slot. Its write takes one, two or three pumps.
    CHECK(P.Decide(1));
    const auto First = P.Publish->AdvancePublisher(*P.Tx, P.A, 148, Project);
    CHECK(First.Decisions == N::Ok && First.Image.Transport == N::BackPressure);
    FNetworkEvent Event;
    CHECK(P.Wait(*P.Rx, Event) && P.Apply(Event).Decisions.Accepted(1));
    CHECK(P.Decide(2));
    unsigned Images = 0;
    for (unsigned Round = 0; Round < 128; ++Round)
    {
        CHECK(P.A.Tick({}) == EGameplayTickResult::Success);
        P.Scene.front().Payload.front() = std::byte(Round);
        for (unsigned Try = 0; Try < Attempts; ++Try)
        {
            const auto Progress = P.Publish->AdvancePublisher(*P.Tx, P.A, 148, Project);
            CHECK(Progress.Image.Accepted() || Progress.Image.Transport == N::BackPressure);
            CHECK(Progress.Decisions == N::Ok || Progress.Decisions == N::BackPressure);
        }
        CHECK(P.Pump());
        FConnectionStats Stats;
        CHECK(P.Tx->ConnectionStats(P.Server, Stats));
        if (Stats.QueuedMessages) continue;
        // Only wait once the frame is completely written. An extra Pump
        // during a partial write would skip the pressure under test.
        CHECK(P.Wait(*P.Rx, Event));
        const auto Result = P.Apply(Event);
        CHECK(Result.Accepted());
        if (Result.Decisions.First)
        {
            CHECK(Result.Decisions.Accepted(2) && Images == 1);
        }
        else
        {
            CHECK(P.Ack());
            ++Images;
        }
    }
    CHECK(Images > 1 && Out->Confirmed() == 2 && !Out->Pending());
    return true;
}

// Real game route with a deterministic session. Recover less per pump than
// even a receipt costs. The competing image uses the entire 4096-byte buffer.
struct FMeteredSession final : IGameSession
{
    std::size_t Credit = 4096;
    bool Shared = true;
    unsigned Images = 0, Decisions = 0;
    N Listen(const HAL::FEndpoint&) noexcept override { return N::InvalidArgument; }
    N Connect(const HAL::FEndpoint&, FPeerId&) noexcept override { return N::InvalidArgument; }
    N Accept(FPeerId) noexcept override { return N::InvalidArgument; }
    N Disconnect(FPeerId) noexcept override { return N::InvalidArgument; }
    bool PollEvent(FPeerEvent&) noexcept override { return false; }
    bool Stats(FPeerId, FPeerStats&) const noexcept override { return false; }
    N Pump() noexcept override
    {
        Credit = (std::min<std::size_t>)(4096, Credit + 45);
        return N::Ok;
    }
    FDeliveryWindow Window(FPeerId, EDelivery D) const noexcept override
    {
        if (!Shared && D == EDelivery::Independent) return {N::Ok, 0, N::BackPressure};
        return {N::Ok, Credit ? Credit - 1 : 0, Credit == 4096 ? N::TooLarge : N::BackPressure, Shared};
    }
    N Send(FPeerId Peer, FMessageView Message) noexcept override
    {
        const auto W = Window(Peer, Message.Delivery);
        if (Message.Body.size() > W.AvailableBytes) return W.NoSpace;
        Credit -= Message.Body.size() + 1;
        if (Message.Tag == std::byte(EReplicationMessage::Decision)) ++Decisions;
        else ++Images;
        return N::Ok;
    }
};

bool PublisherByteCredit(EDelivery Mode, bool Shared, std::size_t Required, std::size_t Budget)
{
    FPeers P;
    CHECK(P.Start(false));
    P.Scene.resize(1);
    P.Scene.front().Payload.resize(Required - KReplicationHeaderBytes - KReplicationOperationBytes);
    FMeteredSession Net;
    Net.Shared = Shared;
    TReplicationLink<FGameRoute> Link(*P.Source, Scope, FGameRoute{{1}, Mode});
    const auto Project = [&](const IECSRegistry&, FReplicationScope) { return std::span(P.Scene); };
    auto* Out = P.Dest->Commands(Scope);
    for (unsigned Step = 1; Step <= 256; ++Step)
    {
        if (Out->Pending() < 64) CHECK(P.Decide(Step));
        const auto Before = Net.Images;
        const auto Status = Link.AdvancePublisher(Net, P.A, Budget, Project);
        CHECK(Status.Decisions == N::Ok || Status.Decisions == N::BackPressure);
        if (Status.Decisions == N::Ok)
        {
            FCommandDecisions Decided;
            CHECK(Out->Confirm(P.Source->Received(Scope)->Receipt(), Decided) == ECommandResult::Success);
        }
        if (Net.Images != Before)
        {
            // Acknowledge each admitted image and keep all 4095 bytes dirty.
            const auto Packet = P.Source->State(Scope)->Packet();
            CHECK(Packet.size() == Required);
            CHECK(P.Dest->Apply(P.B, Scope, Packet, [](auto&&...)
                { return std::optional{[](IECSRegistry&) noexcept {}}; }) == R::Success);
            CHECK(P.Ack());
            P.Scene.front().Payload.front() ^= std::byte{1};
        }
        if (!Shared) CHECK(Out->Confirmed() == Step);
        if (Step == 3 && Shared)
        {
            if (Required <= Budget && Required <= 4095)
                CHECK(Status.Image.Accepted() && Net.Images == 1 && Net.Decisions == 1);
            else
                CHECK(Status.Image.State == R::Budget && !Net.Images && Out->Confirmed() == Step);
        }
        CHECK(Net.Pump() == N::Ok);
    }
    CHECK(Net.Decisions > 1 && Out->Confirmed() >= 128);
    if (Shared && Required <= Budget && Required <= 4095) CHECK(Net.Images >= 3);
    else CHECK(!Net.Images);
    return true;
}

bool AlwaysReversed()
{
    FPeers P;
    CHECK(P.Start(true));
    unsigned Gaps = 0, Retries = 0;
    // Every pair arrives in reverse order. A reset per gap would deliver
    // just row one forever. Deliver the control feedback after each packet.
    for (unsigned Round = 0; Round != 96; ++Round)
    {
        FNetworkEvent Packets[2];
        for (auto& Packet : Packets)
        {
            const auto R1 = P.Send();
            CHECK(R1.Accepted());
            Retries += R1.Retried;
            CHECK(P.Wait(*P.Rx, Packet));
        }
        for (auto I : {1, 0})
        {
            const auto R2 = P.Apply(Packets[I]);
            CHECK(R2.Accepted() || R2.State == R::BasePending);
            if (R2.State == R::BasePending) ++Gaps;
            if (P.Dest->State(Scope)->Current().Sequence) CHECK(P.Ack());
        }
        if (P.Installed == P.Scene && !P.Source->State(Scope)->Outstanding()) break;
    }
    CHECK(Gaps && Retries && P.Installed == P.Scene && !P.Source->State(Scope)->Outstanding());
    return true;
}

bool ExpiredHistory()
{
    FPeers P;
    CHECK(P.Start(true, 1));
    P.Scene.resize(1);
    FNetworkEvent Packet;
    CHECK(P.Send().Accepted() && P.Wait(*P.Rx, Packet) && P.Apply(Packet).Accepted() && P.Ack());
    for (unsigned I = 2; I <= 4; ++I)
    {
        P.Scene.front().Payload.front() = std::byte(I);
        CHECK(P.Send().Accepted() && P.Wait(*P.Rx, Packet));
        CHECK(P.Apply(Packet).State == (I == 4 ? R::NeedFull : R::Success));
    }
    CHECK(P.Ack() && P.Publish->NeedsPublication());
    CHECK(P.Send().Accepted() && P.Wait(*P.Rx, Packet) && P.Apply(Packet).Accepted());
    CHECK(P.Installed == P.Scene && P.Ack());
    return true;
}

// A message route can withhold credit without emulating sockets or the SDK.
struct FPressureRoute
{
    using FEndpoint = INetworkEndpoint;
    using FEvent = FNetworkEvent;
    FEndpointRoute Path;
    std::size_t& Credit;
    bool Alternating;
    bool* SharedSlot = nullptr;
    const std::size_t* ActualCredit = nullptr;
    unsigned Calls = 0;
    bool IsValid() const noexcept { return Path.IsValid(); }
    bool IsMixed() const noexcept { return true; }
    FDeliveryWindow Window(const FEndpoint&, EDelivery) const noexcept
    { return {N::Ok, Credit, N::BackPressure, SharedSlot != nullptr}; }
    N Send(FEndpoint& Net, FMessageView Message) noexcept
    {
        if (ActualCredit && Message.Body.size() > *ActualCredit) return N::BackPressure;
        if (SharedSlot && !std::exchange(*SharedSlot, false)) return N::BackPressure;
        if (Alternating && ++Calls % 2 == 0) return N::BackPressure;
        return Path.Send(Net, Message);
    }
};

bool PublisherMixedCredit()
{
    FPeers P;
    CHECK(P.Start(true));
    P.Scene.resize(1);
    std::size_t Credit = 148;
    bool Slot = false;
    TReplicationLink<FPressureRoute> Link(*P.Source, Scope,
        {FEndpointRoute{P.Server, FDatagramPath{P.Rx->DatagramAddress(), 240, 1}}, Credit, false, &Slot});
    const auto Advance = [&](bool Grant)
    {
        Slot = Grant;
        return Link.AdvancePublisher(*P.Tx, P.A, 148,
            [&](const IECSRegistry&, FReplicationScope) { return std::span(P.Scene); });
    };
    // The advertised window is a snapshot. Sends can still lose credit.
    // No decision yet and no successful send, so the decision keeps priority.
    CHECK(Advance(false).Image.Transport == N::BackPressure);
    CHECK(P.Decide(1));
    FNetworkEvent Event;
    CHECK(Advance(true).Image.Transport == N::BackPressure);
    CHECK(P.Wait(*P.Rx, Event) && P.Apply(Event).Decisions.Accepted(1));
    CHECK(P.Decide(2));
    const auto Blocked = Advance(false);
    CHECK(Blocked.Decisions == N::BackPressure && Blocked.Image.Transport == N::BackPressure);
    // A successful retry consumes the slot even though the world is unchanged.
    const auto Retry = Advance(true);
    CHECK(Retry.Decisions == N::BackPressure && Retry.Image.State == R::Unchanged && Retry.Image.Retried);
    CHECK(P.Wait(*P.Rx, Event) && Event.Type == E::Datagram);
    FNetworkEvent Receipt;
    CHECK(Advance(true).Image.Transport == N::BackPressure);
    CHECK(P.Wait(*P.Rx, Receipt) && P.Apply(Receipt).Decisions.Accepted(2));
    CHECK(P.Apply(Event).Accepted() && P.Ack());

    // Unchanged without a pending retry consumes nothing.
    CHECK(P.Decide(3));
    Credit = KCommandReceiptBytes;
    const auto Idle = Advance(false);
    CHECK(Idle.Decisions == N::BackPressure && Idle.Image.State == R::Unchanged && !Idle.Image.Retried);
    CHECK(Advance(true).Decisions == N::Ok);
    CHECK(P.Wait(*P.Rx, Receipt) && P.Apply(Receipt).Decisions.Accepted(3));
    CHECK(P.Decide(4));
    Credit = 148;
    P.Scene.front().Payload.front() = std::byte{42};
    CHECK(Advance(true).Decisions == N::BackPressure);
    CHECK(P.Wait(*P.Rx, Event) && P.Apply(Event).Accepted() && P.Ack() && P.Installed == P.Scene);
    CHECK(Advance(true).Decisions == N::Ok);
    CHECK(P.Wait(*P.Rx, Receipt) && P.Apply(Receipt).Decisions.Accepted(4));
    return true;
}

bool RetryCredit()
{
    FPeers P;
    CHECK(P.Start(true));
    P.Scene.resize(1);
    std::size_t Credit = 148;
    TReplicationLink<FPressureRoute> Link(*P.Source, Scope,
        {FEndpointRoute{P.Server, FDatagramPath{P.Rx->DatagramAddress(), 240, 1}}, Credit, false});
    auto Project = [&](const IECSRegistry&, FReplicationScope) { return std::span(P.Scene); };
    FNetworkEvent Packet;
    CHECK(Link.Publish(*P.Tx, P.A, 148, Project).Accepted() && P.Wait(*P.Rx, Packet));
    // First packet lost. The tail is stable but credit is temporarily too
    // small for its retransmission. Preserve the original sequence.
    Credit = KReplicationHeaderBytes;
    const auto Wait = Link.Publish(*P.Tx, P.A, 148, Project);
    CHECK(Wait.State == R::Budget && Wait.Transport == N::BackPressure && !Wait.Retried);
    Credit = 148;
    const auto Retry = Link.Publish(*P.Tx, P.A, 148, Project);
    FNetworkEvent Next;
    CHECK(Retry.Retried && P.Wait(*P.Rx, Next) && Next.Payload == Packet.Payload);
    CHECK(P.Apply(Next).Accepted() && P.Ack() && P.Installed == P.Scene);
    return true;
}

enum class ERetryCredit { Enough, ShortWindow, ShortSend };
bool RetryPair(ERetryCredit Scenario)
{
    FPeers P;
    CHECK(P.Start(true));
    P.Scene.resize(2);
    P.Scene.front().Payload.pop_back(); // Head costs 147, successor costs 148.
    std::size_t Credit = 148;
    bool Slot = true;
    std::size_t Actual = 148;
    TReplicationLink<FPressureRoute> Link(*P.Source, Scope,
        {FEndpointRoute{P.Server, FDatagramPath{P.Rx->DatagramAddress(), 240, 1}}, Credit, false, &Slot, &Actual});
    const auto Send = [&](bool Grant)
    {
        Slot = Grant;
        return Link.Publish(*P.Tx, P.A, 148,
            [&](const IECSRegistry&, FReplicationScope) { return std::span(P.Scene); });
    };
    FNetworkEvent Head, Next, Packet;
    CHECK(Send(true).State == R::Success && P.Wait(*P.Rx, Head));
    CHECK(Send(true).State == R::Success && P.Wait(*P.Rx, Next));
    CHECK(Head.Payload.size() + 1 == Next.Payload.size());

    // Lose both originals and withhold ACKs. A rejected send must neither
    // spend the successor attempt nor grant another one for the same head.
    for (unsigned I = 0; I < 4; ++I)
    {
        if (I == 1 && Scenario == ERetryCredit::ShortWindow) Credit = 147;
        if (I == 1 && Scenario == ERetryCredit::ShortSend) Actual = 147;
        const auto Blocked = Send(false);
        CHECK(Blocked.Transport == N::BackPressure && !Blocked.Retried);
        const auto Retry = Send(true);
        CHECK(Retry.State == R::Unchanged && Retry.Retried && P.Wait(*P.Rx, Packet));
        CHECK(Packet.Payload == (I == 1 && Scenario == ERetryCredit::Enough ? Next : Head).Payload);
    }
    CHECK(P.Apply(Packet).State == R::Success && P.Ack());
    Actual = Credit = 148;
    CHECK(Send(true).Retried && P.Wait(*P.Rx, Packet) && Packet.Payload == Next.Payload);
    CHECK(P.Apply(Packet).State == R::Success && P.Ack());
    CHECK(P.Installed == P.Scene && !P.Source->State(Scope)->Outstanding());
    return true;
}

bool AlternatingLoss()
{
    FPeers P;
    CHECK(P.Start(true));
    bool Full = false;
    for (unsigned I = 0; I < 128; ++I)
    {
        const auto Sent = P.Send();
        FNetworkEvent Packet;
        CHECK(Sent.Accepted() && P.Wait(*P.Rx, Packet));
        if (Sent.State == R::WindowFull) Full = true;
        if (I % 2 == 0) continue; // Always lose the first of each pair.
        const auto Result = P.Apply(Packet);
        CHECK(Result.Accepted() || Result.State == R::BasePending);
        if (P.Dest->State(Scope)->Current().Sequence) CHECK(P.Ack());
        if (P.Installed == P.Scene && !P.Source->State(Scope)->Outstanding()) break;
    }
    CHECK(Full && P.Installed == P.Scene && !P.Source->State(Scope)->Outstanding());
    return true;
}

bool LocalPressure()
{
    FPeers P;
    CHECK(P.Start(true));
    std::size_t Credit = 148;
    TReplicationLink<FPressureRoute> Link(*P.Source, Scope,
        {FEndpointRoute{P.Server, FDatagramPath{P.Rx->DatagramAddress(), 240, 1}}, Credit, true});
    unsigned Blocked = 0;
    for (unsigned I = 0; I < 120 && P.Installed != P.Scene; ++I)
    {
        const auto Status = Link.Publish(*P.Tx, P.A, 148,
            [&](const IECSRegistry&, FReplicationScope) { return std::span(P.Scene); });
        if (Status.Transport == N::BackPressure) { ++Blocked; continue; }
        CHECK(Status.Accepted());
        FNetworkEvent Packet;
        CHECK(P.Wait(*P.Rx, Packet));
        const auto Result = P.Apply(Packet);
        CHECK(Result.Accepted() || Result.State == R::BasePending);
        CHECK(P.Ack());
    }
    CHECK(Blocked >= 10 && P.Installed == P.Scene);
    return true;
}

class FTest final : public FEngineBase
{
    int OnRun() override
    {
        for (const auto Bytes : {70u, 80u, 160u})
            for (const auto Attempts : {1u, 2u, 3u})
                if (!PublisherPartialWrites(Bytes, Attempts)) return 1;
        return SingleSlot() && CommandPressure() && SubscriberBatch(1) && SubscriberBatch(8)
            && PublisherByteCredit(EDelivery::Ordered, true, 4095, 4095)
            && PublisherByteCredit(EDelivery::Independent, true, 4095, 4095)
            && PublisherByteCredit(EDelivery::Independent, false, 4095, 4095)
            && PublisherByteCredit(EDelivery::Ordered, true, 4096, 4096)
            && PublisherByteCredit(EDelivery::Ordered, true, 4095, 4094)
            && PublisherContention() && Mixed() && AlwaysReversed()
            && ExpiredHistory() && RetryCredit() && RetryPair(ERetryCredit::Enough)
            && RetryPair(ERetryCredit::ShortWindow) && RetryPair(ERetryCredit::ShortSend)
            && AlternatingLoss() && LocalPressure() && PublisherMixedCredit() ? 0 : 1;
    }
};
}
MAHO_IMPLEMENT_ENGINE(FTest)
