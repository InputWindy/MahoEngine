// Copyright (c) 2026 Maho Engine contributors.
#include <Core/HAL/Paths.h>
#include <Core/HAL/Process.h>
#include <EntryPoint.h>
#include <ReplicationNetwork/EndpointLink.h>
#include <Replication/History.h>
#include <charconv>
#include <chrono>
#include <cstdio>
#include <string>
#include <thread>

namespace
{
using namespace Maho;
using namespace Maho::Gameplay;
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;
using NetResult = ENetworkResult;
using Event = ENetworkEvent;
using FGame = TGameplayFramework<ESpaceDimType::Space3D>;
constexpr FReplicationScope Scope{123, 777, 88, 2};
constexpr FReplicationKey Actor{163, 17, 2};
constexpr std::uint64_t Count = 4096;
constexpr std::uint64_t Total = Count - Count / 7;
#define CHECK(...) do { if (!(__VA_ARGS__)) { std::fprintf(stderr,"Process %d: %s\n", __LINE__, #__VA_ARGS__); \
    return false; } } while(false)

struct FCounter
{
    std::uint64_t Through = 0;
    std::uint64_t Points = 0;
};
using FPrediction = TPredictionHistory<std::uint64_t, unsigned>;

std::vector<std::byte> Encode(const FCounter& Value)
{
    std::vector<std::byte> Bytes(16);
    for (unsigned I = 0; I != 8; ++I)
    {
        Bytes[I] = std::byte(Value.Through >> (I * 8));
        Bytes[I + 8] = std::byte(Value.Points >> (I * 8));
    }
    return Bytes;
}

bool Step(std::uint64_t& Points, unsigned Input) noexcept { Points += Input; return true; }

struct FInstall
{
    FEntity Entity;
    FCounter Data;
    FPrediction* Live;
    FPrediction Next;
    void operator()(IECSRegistry& World) noexcept
    {
        *World.GetComponent<FCounter>(Entity) = Data;
        *Live = std::move(Next);
    }
};

struct FSide
{
    FGame World;
    FReplicationFeature* Feature = nullptr;
    FEntity Entity{};
    std::optional<FReplicationLink> Link;
    FConnectionId Id{};
    bool Start(EReplicationRole Role)
    {
        Feature = World.AddFeature<FReplicationFeature>(Scope.World, 1);
        CHECK(Feature && World.Initialize() && Feature->Open({Scope, Role}));
        Entity = World.GetRegistry().CreateEntity(FReplicationComponent{
            Actor.Object, Actor.Generation, Scope.Observer, 3}, FCounter{});
        return Entity.IsValid();
    }
    const FCounter& Value() const { return *World.GetRegistry().GetComponentConst<FCounter>(Entity); }
    bool Tick() { return World.Tick({}) == EGameplayTickResult::Success; }
};

bool RunSubscriber(INetworkEndpoint& Net, std::uint16_t Port)
{
    FSide Side;
    CHECK(Side.Start(EReplicationRole::Subscriber));
    const auto Address = HAL::FEndpoint::Loopback(HAL::EIPFamily::IPv4, Port);
    FPrediction History(0, 64);
    auto* Out = Side.Feature->Commands(Scope);
    unsigned Connections = 0;
    bool RejectedOnce = false;
    std::uint64_t Results = 0, Corrections = 0;
    auto Prepare = [&](const IECSRegistry& World, FReplicationScope, FReplicationView,
        FReplicationView V) -> std::optional<FInstall>
    {
        if (!RejectedOnce) { RejectedOnce = true; return {}; } // app not loaded yet
        if (!World.GetComponentConst<FCounter>(Side.Entity) || V.Records.size() != 1 ||
            V.Records[0].Key != Actor || V.Records[0].Payload.size() != 16) return {};
        const auto Bytes = V.Records[0].Payload;
        FCounter Value{};
        for (unsigned I = 0; I != 8; ++I)
        {
            Value.Through |= std::to_integer<std::uint64_t>(Bytes[I]) << (I * 8);
            Value.Points |= std::to_integer<std::uint64_t>(Bytes[I + 8]) << (I * 8);
        }
        auto Candidate = History;
        if (Value.Through > Count || Value.Points != Value.Through - Value.Through / 7 ||
            Candidate.Correct(V.Sequence, Value.Through, Value.Points, Step) != EPredictionResult::Success) return {};
        if (Candidate.Predicted() != History.Predicted()) ++Corrections;
        return FInstall{Side.Entity, Value, &History, std::move(Candidate)};
    };
    CHECK(Net.Connect(Address, Side.Id) == NetResult::Ok);
    const auto Until = Clock::now() + 20s;
    while (Clock::now() < Until)
    {
        CHECK(Net.Pump() == NetResult::Ok);
        FNetworkEvent E;
        while (Net.PollEvent(E))
        {
            CHECK(E.Connection == Side.Id);
            if (E.Type == Event::Connected)
            {
                ++Connections;
                Side.Link.emplace(*Side.Feature, Scope, FEndpointRoute{E.Connection});
            }
            else if (E.Type == Event::Disconnected)
            {
                CHECK(Connections == 1 && Out->Confirmed() == 0);
                Side.Link.reset();
                const auto Old = Side.Id;
                CHECK(Net.Connect(Address, Side.Id) == NetResult::Ok && Side.Id != Old);
            }
            else
            {
                CHECK(E.Type == Event::Message && Side.Link);
                const bool Before = RejectedOnce;
                const auto R = Side.Link->Receive(E, Side.World, Prepare);
                if (!Before && RejectedOnce)
                {
                    CHECK(R.State == EReplicationResult::Invalid && !Side.Feature->State(Scope)->Current().Sequence);
                    Side.Link->RequestRebuild();
                    continue;
                }
                CHECK(R.Accepted());
                if (R.Decisions.First)
                {
                    CHECK(R.Decisions.First == Results + 1);
                    for (auto I = R.Decisions.First; I <= R.Decisions.Last; ++I)
                        CHECK(R.Decisions.Accepted(I) == (I % 7 != 0));
                    Results = R.Decisions.Last;
                }
            }
        }
        if (!Side.Link) { std::this_thread::yield(); continue; }
        CHECK(Side.Tick());
        while (History.Last() < Count && History.Pending() < 64 && Out->Pending() < 64)
        {
            const auto Sequence = History.Last() + 1;
            const std::byte Input[]{std::byte{1}};
            CHECK(Out->Submit(Sequence, Actor, Sequence % 7 ? 3 : 2, Input) == ECommandResult::Success);
            CHECK(History.Predict(Sequence, 1, Step) == EPredictionResult::Success);
        }
        const auto F = Side.Link->Flush(Net, 8);
        CHECK(F == NetResult::Ok || F == NetResult::BackPressure);
        FConnectionStats Stats;
        if (Results == Count && Side.Value().Through == Count && F == NetResult::Ok &&
            Net.ConnectionStats(Side.Id, Stats) && Stats.QueuedMessages == 0)
        {
            CHECK(History.Predicted() == Total && History.Pending() == 0 && Corrections > 0);
            CHECK(Out->Pending() == 0 && Side.Value().Points == Total && Connections == 2);
            std::printf("subscriber corrections=%llu points=%llu\n",
                (unsigned long long)Corrections, (unsigned long long)History.Predicted());
            return true;
        }
        std::this_thread::yield();
    }
    std::fprintf(stderr,"Subscriber timeout at %llu\n", (unsigned long long)Results);
    return false;
}

bool RunPublisher(INetworkEndpoint& Net)
{
    FSide Side;
    CHECK(Side.Start(EReplicationRole::Publisher));
    CHECK(Net.Listen(HAL::FEndpoint::Loopback(HAL::EIPFamily::IPv4)) == NetResult::Ok);
    std::error_code Error;
    const auto Exe = HAL::GetExecutablePath(Error);
    CHECK(!Error && !Exe.empty());
    const auto Port = std::to_string(Net.LocalAddress().Port);
    const std::string_view Arguments[]{"--subscriber", Port};
    const auto Start = Clock::now();
    auto Child = HAL::FProcess::Start(Exe, Arguments, Error);
    CHECK(Child.IsValid());
    unsigned Connections = 0, Publications = 0;
    std::uint64_t Calls = 0, Repeated = 0, MissingReceipt = 0;
    auto Project = [&](const IECSRegistry& World, FReplicationScope)
    {
        return std::vector<FReplicationRecord>{{Actor, Encode(*World.GetComponentConst<FCounter>(Side.Entity))}};
    };
    auto Decide = [&](IECSRegistry& World, FReplicationScope Peer, FCommandView V) noexcept
    {
        auto& Score = *World.GetComponent<FCounter>(Side.Entity);
        if (V.Sequence != Score.Through + 1) return false;
        ++Score.Through;
        ++Calls;
        const auto& Owner = *World.GetComponentConst<FReplicationComponent>(Side.Entity);
        if (!Owner.MayControl(Peer.Observer, V.Target, V.AuthorityEpoch) || V.Step != V.Sequence ||
            V.Payload.size() != 1 || V.Payload[0] != std::byte{1} || V.Target.Domain != Actor.Domain) return false;
        ++Score.Points;
        return true;
    };
    while (Clock::now() - Start < 23s)
    {
        CHECK(Net.Pump() == NetResult::Ok);
        FNetworkEvent E;
        while (Net.PollEvent(E))
        {
            if (E.Type == Event::Connected)
            {
                CHECK(!Side.Link && E.Connection != Side.Id && ++Connections <= 2);
                Side.Id = E.Connection;
                Side.Link.emplace(*Side.Feature, Scope, FEndpointRoute{Side.Id});
            }
            else if (E.Type == Event::Disconnected)
            {
                CHECK(E.Connection == Side.Id);
                Side.Link.reset();
            }
            else
            {
                CHECK(E.Type == Event::Message && Side.Link);
                const auto R = Side.Link->Receive(E);
                CHECK(R.Accepted());
                Repeated += R.Command == ECommandResult::Stale || R.Command == ECommandResult::Duplicate;
            }
        }
        const auto* State = Side.Feature->State(Scope);
        // A process can exit before its final application ACK reaches this
        // pump. Consume the stream through EOF before inspecting its journal.
        if (!Side.Link && Connections == 2)
        {
            const auto Exit = Child.WaitFor(0ms, Error);
            if (!Exit && Error == std::errc::timed_out) { std::this_thread::yield(); continue; }
            CHECK(Exit && !Error);
            CHECK(*Exit == 0 && Connections == 2 && Calls == Count && MissingReceipt && Repeated == MissingReceipt);
            CHECK(Side.Value().Points == Total && State->Current().Sequence >= 2 && !State->Outstanding());
            const auto Cost = std::chrono::duration<double, std::milli>(Clock::now() - Start);
            std::printf("loopback processes=2 connections=%u decisions=%llu rejected=%llu duplicates=%llu "
                "images=%u elapsed_ms=%.3f\n", Connections, (unsigned long long)Calls,
                (unsigned long long)(Count - Total), (unsigned long long)Repeated, Publications, Cost.count());
            return true;
        }
        if (!Side.Link) { std::this_thread::yield(); continue; }
        // Otherwise the receipt can arrive before the subscriber's first
        // Flush after reconnect, legitimately retiring all pending inputs
        // without ever exercising duplicate suppression.
        if (Connections == 2 && Repeated < MissingReceipt) { std::this_thread::yield(); continue; }
        bool Changed = false;
        if (Connections == 1 || State->Current().Sequence)
        {
            while (Side.Feature->DecideNext(Side.World, Scope, Decide)) Changed = true;
            if (Changed) CHECK(Side.Tick());
        }
        // Lose a connection between a real decision and its receipt. The new
        // stream must not reuse its connection ID or replay any applied input.
        if (Connections == 1)
        {
            if (Calls)
            {
                MissingReceipt = Calls;
                CHECK(Net.Disconnect(Side.Id) == NetResult::Ok);
            }
            continue;
        }
        const auto F = Side.Link->Flush(Net, 1);
        CHECK(F == NetResult::Ok || F == NetResult::BackPressure);
        // Hold subsequent mutations until the unchanged rejected image has
        // been rebuilt, then pipeline updates while earlier ACKs are in flight.
        const auto Latest = State->Outstanding() ? State->Staged() : State->Current();
        if (Changed || Side.Link->NeedsPublication() || Latest.Step < Side.World.GetTickProgress().CompletedTick)
        {
            const auto R = Side.Link->Publish(Net, Side.World, 512, Project);
            CHECK(R.Accepted() || R.State == EReplicationResult::WindowFull || R.Transport == NetResult::BackPressure);
            if (R.Transport == NetResult::Ok && R.State == EReplicationResult::Success) ++Publications;
        }
        std::this_thread::yield();
    }
    std::fprintf(stderr,"Publisher timeout at %llu\n", (unsigned long long)Calls);
    return false;
}

class FSession final : public FEngineBase
{
    std::uint16_t Port = 0;
    bool OnParseCommandLine(int Argc, const char* const* Argv) override
    {
        if (Argc == 1) return true;
        if (Argc != 3 || std::string_view(Argv[1]) != "--subscriber") return false;
        const std::string_view Text(Argv[2]);
        const auto [End, Error] = std::from_chars(Text.data(), Text.data() + Text.size(), Port);
        return Error == std::errc{} && End == Text.data() + Text.size() && Port;
    }
    int OnRun() override
    {
        auto Service = GetService<INetwork>();
        if (!Service) return 2;
        FNetworkConfig Limits;
        Limits.MaxQueuedMessages = 4;
        Limits.BytesPerConnectionPerPump = 191;
        auto Endpoint = Service->CreateEndpoint(Limits);
        if (!Endpoint) return 3;
        return (Port ? RunSubscriber(*Endpoint, Port) : RunPublisher(*Endpoint)) ? 0 : 1;
    }
};
}
MAHO_IMPLEMENT_ENGINE(FSession)
