// Copyright (c) 2026 Maho Engine contributors.
#include <Core/HAL/Paths.h>
#include <Core/HAL/Process.h>
#include <EntryPoint.h>
#include <Network/IGameTransport.h>
#include <ReplicationNetwork/ReplicationLink.h>

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cstdio>
#include <optional>
#include <string>
#include <thread>

namespace
{
using namespace Maho;
using namespace Maho::Gameplay;
using namespace std::chrono_literals;
using FClock = std::chrono::steady_clock;
using FGame = TGameplayFramework<ESpaceDimType::Space3D>;
using FLink = TReplicationLink<FGameRoute>;
using N = ENetworkResult;
using E = EPeerEvent;
using R = EReplicationResult;

constexpr FReplicationScope Scope{123, 777, 88, 2};
constexpr FReplicationKey Actor{163, 17, 2};
constexpr std::uint64_t Grant = 3;
constexpr std::uint64_t CommandsPerTick = 32;
constexpr std::uint64_t Count = 2048;
constexpr std::byte AppliedAll{0xf0}, Release{0xf1}; // ordered test controls outside replication
constexpr auto IPv4 = HAL::EIPFamily::IPv4;
#define CHECK(...) do { if (!(__VA_ARGS__)) { \
    std::fprintf(stderr, "GameTransport process line %d: %s\n", __LINE__, #__VA_ARGS__); \
    return false; } } while (false)

struct FScore
{
    std::uint64_t Through = 0;
    std::uint64_t Points = 0;
    bool operator==(const FScore&) const = default;
};

constexpr std::byte Action(std::uint64_t I) noexcept { return std::byte(1 + I % 11); }

// Independent reference for every simulation barrier. Rejected commands
// advance the input prefix but cannot change the order-sensitive score.
FScore Expected(std::uint64_t Through)
{
    FScore Score{Through, 0};
    for (std::uint64_t I = 1; I <= Through; ++I)
        if (I % 7 != 0) Score.Points = (Score.Points * 33 + 1 + I % 11) % 1000003;
    return Score;
}

std::vector<std::byte> Encode(FScore Score)
{
    std::vector<std::byte> Bytes(16);
    for (unsigned I = 0; I != 8; ++I)
    {
        Bytes[I] = std::byte((Score.Through >> (I * 8)) & 255u);
        Bytes[I + 8] = std::byte((Score.Points >> (I * 8)) & 255u);
    }
    return Bytes;
}

struct FInstall
{
    FEntity Entity;
    FScore Value;
    void operator()(IECSRegistry& World) noexcept { *World.GetComponent<FScore>(Entity) = Value; }
};

struct FSide
{
    FGame World;
    FReplicationFeature* Feature = nullptr;
    FEntity Entity{};
    FPeerId Peer{};
    std::optional<FLink> Link;
    unsigned Connections = 0;

    bool Start(EReplicationRole Role)
    {
        Feature = World.AddFeature<FReplicationFeature>(Scope.World, 1);
        CHECK(Feature && World.Initialize() && Feature->Open({Scope, Role}));
        Entity = World.GetRegistry().CreateEntity(FReplicationComponent{
            Actor.Object, Actor.Generation, Scope.Observer, Grant}, FScore{});
        return Entity.IsValid();
    }

    bool Connected(IGameSession& Net, FPeerId Id, EDelivery Mode)
    {
        FPeerStats Stats;
        CHECK(!Link && Id == Peer && Net.Stats(Id, Stats) && Stats.Connected && Stats.Encrypted);
        CHECK(++Connections <= 2);
        Link.emplace(*Feature, Scope, FGameRoute{Id, Mode});
        return true;
    }

    const FScore& Value() const { return *World.GetRegistry().GetComponentConst<FScore>(Entity); }
    bool Tick() { return World.Tick({}) == EGameplayTickResult::Success; }
};

bool RunSubscriber(IGameSession& Net, EDelivery Mode, std::uint16_t Port)
{
    FSide Side;
    CHECK(Side.Start(EReplicationRole::Subscriber));
    const auto Address = HAL::FEndpoint::Loopback(IPv4, Port);
    auto* Out = Side.Feature->Commands(Scope);
    CHECK(Out && Net.Connect(Address, Side.Peer) == N::Ok && Side.Peer);
    const auto Final = Encode(Expected(Count));
    const bool Mixed = Mode == EDelivery::Independent;
    bool Reported = false;
    unsigned Images = 0, Dropped = 0, Installed = 0;
    std::uint64_t Decisions = 0;
    const auto Prepare = [&](const IECSRegistry& Registry, FReplicationScope S, FReplicationView,
        FReplicationView V) -> std::optional<FInstall>
    {
        const auto* Current = Registry.GetComponentConst<FScore>(Side.Entity);
        if (!Current || S != Scope || !V.Complete || V.Records.size() != 1 || V.Records[0].Key != Actor ||
            V.Records[0].Payload.size() != 16 ||
            !V.Step || V.Step > Count / CommandsPerTick || V.Step * CommandsPerTick <= Current->Through) return {};
        FScore Value;
        const auto Bytes = V.Records[0].Payload;
        for (unsigned I = 0; I < 8; ++I)
        {
            Value.Through |= std::to_integer<std::uint64_t>(Bytes[I]) << (I * 8);
            Value.Points |= std::to_integer<std::uint64_t>(Bytes[I + 8]) << (I * 8);
        }
        if (Value != Expected(V.Step * CommandsPerTick)) return {};
        return FInstall{Side.Entity, Value};
    };
    const auto Until = FClock::now() + 25s;
    while (FClock::now() < Until)
    {
        CHECK(Net.Pump() == N::Ok);
        FPeerEvent Event;
        while (Net.PollEvent(Event))
        {
            CHECK(Event.Peer == Side.Peer);
            if (Event.Type == E::Connected)
            {
                CHECK(Side.Connected(Net, Event.Peer, Mode));
                continue;
            }
            if (Event.Type == E::Disconnected)
            {
                // Keep the world and its outbox, but never reuse a route.
                CHECK(Side.Connections == 1 && Out->Confirmed() == 0 && Out->Pending() == CommandsPerTick);
                Side.Link.reset();
                CHECK(Net.Connect(Address, Side.Peer) == N::Ok && Side.Peer && Side.Peer != Event.Peer);
                continue;
            }
            CHECK(Event.Type == E::Message && Side.Link && Side.Connections == 2);
            if (Event.Tag == Release)
            {
                CHECK(Reported && Event.Delivery == EDelivery::Ordered && Event.Body == Final);
                CHECK((Mixed && Dropped > 0) || (!Mixed && !Dropped && Installed == Count / CommandsPerTick));
                std::printf("game subscriber images=%u dropped=%u applied=%u\n", Images, Dropped, Installed);
                return true;
            }
            const bool Image = Event.Tag == std::byte(EReplicationMessage::Image);
            CHECK(Event.Delivery == (Image ? Mode : EDelivery::Ordered));
            // Deliberately lose the very first image before application. No
            // new input can incidentally unblock this stable initial snapshot.
            if (Image && (++Images % 11 == 1) && Mixed)
            {
                ++Dropped;
                continue;
            }
            const auto Result = Side.Link->Receive(Event, Side.World, Prepare);
            CHECK(Result.Accepted());
            if (Image && Result.State == R::Success)
            {
                ++Installed;
                CHECK(Side.Tick());
            }
            if (Result.Decisions.First)
            {
                CHECK(Result.Decisions.First == Decisions + 1 && Result.Decisions.Last <= Count);
                for (auto I = Result.Decisions.First; I <= Result.Decisions.Last; ++I)
                    CHECK(Result.Decisions.Accepted(I) == (I % 7 != 0));
                Decisions = Result.Decisions.Last;
            }
        }

        if (Side.Link && !Reported)
        {
            // The first batch is replayed after reconnect. Hold the rest
            // until both the original decisions and the first image arrive.
            const auto Limit = Side.Value().Through && Out->Confirmed() >= CommandsPerTick ? Count : CommandsPerTick;
            while (Out->Pending() < 64 && Out->Confirmed() + Out->Pending() < Limit)
            {
                const auto Sequence = Out->Confirmed() + Out->Pending() + 1;
                const std::byte Input[]{Action(Sequence)};
                CHECK(Out->Submit(Sequence, Actor, Sequence % 7 ? Grant : Grant - 1, Input) == ECommandResult::Success);
            }
            const auto Status = Side.Link->Flush(Net, 64);
            CHECK(Status == N::Ok || Status == N::BackPressure);
            if (Status == N::Ok && Out->Confirmed() == Count && Side.Value().Through == Count)
            {
                CHECK(Decisions == Count && !Out->Pending() && Side.Value() == Expected(Count));
                // This ordered control follows the application ACK. Stay
                // alive until the publisher has actually consumed both.
                const auto Sent = Net.Send(Side.Peer, {EDelivery::Ordered, AppliedAll, Final});
                CHECK(Sent == N::Ok || Sent == N::BackPressure);
                Reported = Sent == N::Ok;
            }
        }
        std::this_thread::sleep_for(1ms);
    }
    std::fprintf(stderr, "Subscriber timeout: connections=%u confirmed=%llu images=%u applied=%u\n",
        Side.Connections, (unsigned long long)Out->Confirmed(), Images, Installed);
    return false;
}

bool Listen(IGameSession& Net, std::uint16_t& Port)
{
    // The game transport requires a concrete port. Another listener can win
    // the interval between closing the UDP probe and opening the real socket.
    for (unsigned Attempt = 0; Attempt < 8; ++Attempt)
    {
        HAL::FSocket Probe;
        HAL::FEndpoint Endpoint;
        CHECK(Probe.Open(IPv4, HAL::ESocketType::UDP) == HAL::ESocketError::None);
        CHECK(Probe.Bind(HAL::FEndpoint::Loopback(IPv4)) == HAL::ESocketError::None);
        CHECK(Probe.LocalEndpoint(Endpoint) == HAL::ESocketError::None && Endpoint.Port);
        Probe.Close();
        if (Net.Listen(Endpoint) == N::Ok)
        {
            Port = Endpoint.Port;
            return true;
        }
    }
    return false;
}

bool RunPublisher(IGameSession& Net, EDelivery Mode)
{
    FSide Side;
    std::uint16_t Port{};
    CHECK(Side.Start(EReplicationRole::Publisher) && Listen(Net, Port));
    const bool Mixed = Mode == EDelivery::Independent;
    const auto Final = Encode(Expected(Count));
    std::error_code Error;
    const auto Exe = HAL::GetExecutablePath(Error);
    CHECK(!Error && !Exe.empty());
    const auto Number = std::to_string(Port);
    const std::string_view Args[]{"--subscriber", Number, "--ordered"};
    const auto Start = FClock::now();
    auto Child = HAL::FProcess::Start(Exe, std::span{Args}.first(Mixed ? 2 : 3), Error);
    CHECK(!Error && Child.IsValid());

    const auto Project = [&](const IECSRegistry& Registry, FReplicationScope)
    {
        return std::vector<FReplicationRecord>{{Actor, Encode(*Registry.GetComponentConst<FScore>(Side.Entity))}};
    };
    const auto Decide = [&](IECSRegistry& Registry, FReplicationScope S, FCommandView V) noexcept
    {
        auto& Score = *Registry.GetComponent<FScore>(Side.Entity);
        const auto& Owner = *Registry.GetComponentConst<FReplicationComponent>(Side.Entity);
        if (V.Sequence != Score.Through + 1 || V.Step != V.Sequence || V.Target.Domain != Actor.Domain ||
            V.Payload.size() != 1 || V.Payload[0] != Action(V.Sequence)) return false;
        ++Score.Through;
        if (!Owner.MayControl(S.Observer, V.Target, V.AuthorityEpoch)) return false;
        Score.Points = (Score.Points * 33 + std::to_integer<unsigned>(V.Payload[0])) % 1000003;
        return true;
    };

    auto* Inbox = Side.Feature->Received(Scope);
    const auto* State = Side.Feature->State(Scope);
    CHECK(Inbox && State);
    FPeerId Retired{};
    unsigned Replayed = 0, Images = 0, Retries = 0;
    bool Reported = false, Released = false;
    auto RetryAt = Start;
    while (FClock::now() - Start < 30s)
    {
        const auto Exit = Child.WaitFor(0ms, Error);
        if (Exit)
        {
            CHECK(!Error && *Exit == 0 && Released && Side.Connections == 2 && Replayed == CommandsPerTick);
            CHECK(Side.Value() == Expected(Count) && Inbox->Decided() == Count && !Inbox->Pending());
            CHECK(!State->Outstanding() && State->Current().Step == Count / CommandsPerTick);
            CHECK(Mixed ? Retries > 0 : (Retries == 0 && Images == Count / CommandsPerTick));
            const auto Cost = std::chrono::duration<double, std::milli>(FClock::now() - Start).count();
            std::printf("game transport mode=%s processes=2 connections=2 commands=%llu rejected=%llu "
                "replayed=%u images=%u retries=%u points=%llu elapsed_ms=%.3f\n",
                Mixed ? "independent" : "ordered", (unsigned long long)Count, (unsigned long long)(Count / 7),
                Replayed, Images, Retries, (unsigned long long)Side.Value().Points, Cost);
            return true;
        }
        CHECK(Error == std::errc::timed_out && Net.Pump() == N::Ok);
        FPeerEvent Event;
        while (Net.PollEvent(Event))
        {
            if (Event.Type == E::Incoming)
            {
                CHECK(!Side.Link && !Side.Peer && Event.Peer && Event.Peer != Retired);
                CHECK(Net.Accept(Event.Peer) == N::Ok);
                Side.Peer = Event.Peer;
                continue;
            }
            if (Event.Peer == Retired && Event.Type == E::Disconnected) continue;
            CHECK(Event.Peer == Side.Peer);
            if (Event.Type == E::Connected)
            {
                CHECK(Side.Connected(Net, Event.Peer, Mode));
                continue;
            }
            if (Event.Type == E::Disconnected)
            {
                CHECK(Released);
                Side.Link.reset();
                continue;
            }
            CHECK(Event.Type == E::Message && Event.Delivery == EDelivery::Ordered && Side.Link);
            if (Event.Tag == AppliedAll)
            {
                CHECK(!Reported && Event.Body == Final && Inbox->Decided() == Count && !State->Outstanding());
                const auto Applied = State->Current();
                CHECK(Applied.Step == Count / CommandsPerTick && Applied.Records.size() == 1 &&
                    std::ranges::equal(Applied.Records.front().Payload, Final));
                Reported = true;
                continue;
            }
            const auto Result = Side.Link->Receive(Event);
            CHECK(Result.Accepted());
            if (Result.Command == ECommandResult::Stale) ++Replayed;
        }

        if (Reported && !Released)
        {
            const auto Status = Net.Send(Side.Peer, {EDelivery::Ordered, Release, Final});
            CHECK(Status == N::Ok || Status == N::BackPressure);
            Released = Status == N::Ok;
        }
        if (!Side.Link || Reported || (Side.Connections == 2 && Replayed < CommandsPerTick))
        {
            std::this_thread::sleep_for(1ms);
            continue;
        }
        // Keep every ordered barrier observable even under pressure. Do not
        // advance past a sample which has not yet entered the transport.
        const auto LastStep = State->Outstanding() ? State->Staged().Step : State->Current().Step;
        const bool Ready = Side.Connections == 1 || (!Side.Link->NeedsPublication() &&
            LastStep == Side.World.GetTickProgress().CompletedTick);
        const bool Changed = Ready && Inbox->Pending() >= CommandsPerTick;
        if (Changed)
        {
            for (std::uint64_t I = 0; I < CommandsPerTick; ++I) CHECK(Side.Feature->DecideNext(Side.World, Scope, Decide));
            CHECK(Side.Tick() && Side.Value() == Expected(Inbox->Decided()));
        }
        if (Side.Connections == 1)
        {
            if (Changed)
            {
                // Drop this connection between application and receipt. The
                // new peer must replay the same commands without reapplying.
                CHECK(Inbox->Decided() == CommandsPerTick && Net.Disconnect(Side.Peer) == N::Ok);
                Retired = Side.Peer;
                Side.Peer = {};
                Side.Link.reset();
            }
            else { std::this_thread::sleep_for(1ms); }
            continue;
        }
        if (Side.Link->NeedsPublication() || LastStep < Side.World.GetTickProgress().CompletedTick ||
            (Mixed && State->Outstanding() && FClock::now() >= RetryAt))
        {
            const auto Progress = Side.Link->AdvancePublisher(Net, Side.World, 512, Project);
            const auto& Image = Progress.Image;
            CHECK(Progress.Decisions == N::Ok || Progress.Decisions == N::BackPressure);
            CHECK(Image.Accepted() || (Image.State == R::WindowFull && Image.Transport == N::Ok) ||
                Image.Transport == N::BackPressure);
            if (Image.Transport == N::Ok)
            {
                if (Image.State == R::Success) ++Images;
                if (Image.Retried) ++Retries;
            }
            RetryAt = FClock::now() + 8ms;
        }
        else
        {
            const auto Status = Side.Link->Flush(Net, 1);
            CHECK(Status == N::Ok || Status == N::BackPressure);
        }
        std::this_thread::sleep_for(1ms);
    }
    std::fprintf(stderr, "Publisher timeout: connections=%u decided=%llu replays=%u images=%u retries=%u\n",
        Side.Connections, (unsigned long long)Inbox->Decided(), Replayed, Images, Retries);
    return false;
}

class FSession final : public FEngineBase
{
    std::uint16_t Port = 0;
    EDelivery Mode = EDelivery::Independent;
    bool OnParseCommandLine(int Argc, const char* const* Argv) override
    {
        if (Argc > 1 && std::string_view(Argv[Argc - 1]) == "--ordered")
        {
            Mode = EDelivery::Ordered;
            --Argc;
        }
        if (Argc == 1) return true;
        if (Argc != 3 || std::string_view(Argv[1]) != "--subscriber") return false;
        const std::string_view Text(Argv[2]);
        const auto [End, Error] = std::from_chars(Text.data(), Text.data() + Text.size(), Port);
        return Error == std::errc{} && End == Text.data() + Text.size() && Port;
    }
    int OnRun() override
    {
        auto Service = GetService<IGameTransport>();
        if (!Service) return 2;
        FGameTransportConfig Config;
        Config.IdleTimeoutMs = 4000; // a lost close cannot consume the entire reconnect deadline
        auto Session = Service->Open(Config);
        if (!Session) return 3;
        return (Port ? RunSubscriber(*Session, Mode, Port) : RunPublisher(*Session, Mode)) ? 0 : 1;
    }
};
} // namespace
MAHO_IMPLEMENT_ENGINE(FSession)
