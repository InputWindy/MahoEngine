// Copyright (c) 2026 Maho Engine contributors.
#include <MahoPlugins.h>
#include <Replication/IReplication.h>
#include <Replication/ReplicationRetry.h>
#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <random>
#include <string_view>
#include <vector>

namespace
{
using namespace Maho;
using namespace Maho::Gameplay;
using R = EReplicationResult;
using FTime = std::chrono::steady_clock;
using FData = std::vector<std::byte>;
constexpr unsigned Observers = 32, Steps = 512, Objects = 384;
constexpr std::size_t Allowance = 1191; // reserve 9 bytes for datagram routing
#define REQUIRE(...) do { if (!(__VA_ARGS__)) { std::fprintf(stderr, "Load %d: %s\n", __LINE__, #__VA_ARGS__); \
    std::exit(1); } } while(false)

// Fixed seed. Time is simulated, never tied to host wall time. Each observer
// has distinct visibility and fields. Only the first experiences a long outage.
struct FEvent
{
    std::uint64_t Due;
    bool Confirmation;
    FData Data;
};
struct FObserver
{
    IReplicationStream* Tx;
    IReplicationStream* Rx;
    std::vector<FReplicationRecord> Rows;
    std::vector<FEvent> Transit;
    FReplicationRetryCursor Cursor;
    unsigned Applied = 0, Retries = 0, Gaps = 0;
    std::size_t Peak = 0;
};

enum class EReplay { Default, HeadOnly, LookAhead };

void Run(IReplicationService& Service, EReplay Replay = EReplay::Default, unsigned Seed = 32567)
{
    std::array<FObserver, Observers> Clients{};
    std::mt19937 Random(Seed);
    for (unsigned I = 0; I < Observers; ++I)
    {
        auto& P = Clients[I];
        const FReplicationScope S{1, 9, I + 1};
        const FReplicationLimits L{Objects, Objects * 32, Allowance, 8};
        P.Tx = Service.CreateStream(S, L);
        P.Rx = Service.CreateStream(S, L);
        REQUIRE(P.Tx && P.Rx);
        for (unsigned J = 0; J < Objects; ++J)
            P.Rows.push_back({{J + 1, 1, 1}, FData(32, std::byte(I + 1))});
    }
    std::array<double, Steps> Durations{};
    std::size_t Packets = 0, Wire = 0, Replies = 0, Lag = 0;
    unsigned Recovered = 0;
    for (unsigned Tick = 1; Tick <= Steps + 160; ++Tick)
    {
        const auto Start = FTime::now();
        const auto Step = (std::min)(Steps, Tick);
        const bool Clear = Tick > Steps;
        bool Everyone = Clear;
        for (unsigned I = 0; I < Observers; ++I)
        {
            auto& P = Clients[I];
            const auto Grant = Allowance - (I % 4) * 120;
            const bool Blackout = !I && Tick >= 100 && Tick <= 240;
            const auto Loss = Clear || I == 1 ? 0u : 10u + I % 4 * 10u;
            const auto Delay = Clear || I == 1 ? 1u : 2u + I % 11;
            if (!Clear)
            {
                for (unsigned J = 0; J < 3; ++J)
                {
                    auto& Row = P.Rows[(Step * 7 + J + I) % Objects];
                    Row.Payload[1] = std::byte(Step);
                    Row.Payload[2] = std::byte(Step >> 8);
                }
            }
            const auto Visible = std::span(P.Rows).first(Objects - (Step / 43 + I) % 17);
            // Paired runs use independent draws per observer, tick and
            // direction. Changing a send must not shift another peer's loss.
            std::minstd_rand Forward, Reverse;
            if (Replay != EReplay::Default)
            {
                Forward.seed(Random());
                Reverse.seed(Random());
            }
            auto Enqueue = [&](bool Ack, std::span<const std::byte> Bytes)
            {
                REQUIRE(!Bytes.empty() && Bytes.size() <= Grant);
                ++Packets;
                Replies += Ack;
                Wire += Bytes.size();
                const auto Draw = [&]() -> unsigned
                {
                    return Replay == EReplay::Default ? Random() : (Ack ? Reverse : Forward)();
                };
                if (Blackout || Draw() % 100 < Loss) return;
                P.Transit.push_back({Tick + Draw() % Delay, Ack, FData(Bytes.begin(), Bytes.end())});
            };
            // Deliver in reverse insertion order for ties. Process only
            // events that were present before this iteration.
            bool Reset = false;
            for (auto J = P.Transit.size(); J; --J)
            {
                if (P.Transit[J - 1].Due > Tick) continue;
                auto Event = std::move(P.Transit[J - 1]);
                P.Transit.erase(P.Transit.begin() + (J - 1));
                if (Blackout) continue;
                if (Event.Confirmation)
                {
                    const auto R1 = P.Tx->Acknowledge(Event.Data);
                    REQUIRE(R1 == R::Success || R1 == R::Duplicate || R1 == R::Stale);
                    continue;
                }
                const auto R2 = P.Rx->Stage(Event.Data);
                if (R2 == R::Success)
                {
                    const auto Staged = P.Rx->Staged();
                    REQUIRE(Staged.Step >= P.Rx->Current().Step);
                    for (const auto& Row : Staged.Records)
                        REQUIRE(Row.Payload.size() == 32 && Row.Payload[0] == std::byte(I + 1));
                    REQUIRE(P.Rx->Commit() == R::Success);
                    ++P.Applied;
                }
                else if (R2 == R::NeedFull) Reset = true;
                else if (R2 == R::BasePending) ++P.Gaps;
                else REQUIRE(R2 == R::Stale || R2 == R::Duplicate);
                if (!P.Rx->Ack().empty()) Enqueue(true, P.Rx->Ack());
            }
            const auto Produced = P.Tx->Build(Step, Visible, Grant, Reset);
            if (Produced == R::Success) Enqueue(false, P.Tx->Packet());
            else
            {
                REQUIRE(Produced == R::WindowFull || Produced == R::Unchanged);
                if (P.Tx->Outstanding())
                {
                    if (Replay == EReplay::HeadOnly) Enqueue(false, P.Tx->Retry());
                    else
                    {
                        const auto Choice = P.Cursor.Select(*P.Tx, Grant);
                        Enqueue(false, Choice.Packet);
                        P.Cursor.Accepted(Choice.Head); // Loss happens after local admission.
                    }
                    ++P.Retries;
                }
            }
            REQUIRE(P.Tx->Outstanding() <= 8 && P.Transit.size() <= 128);
            P.Peak = (std::max)(P.Peak, P.Tx->Outstanding());
            if (Tick == 240 && !I) REQUIRE(P.Rx->Current().Step < 100);
            if (Tick == 240 && I == 1) REQUIRE(P.Rx->Current().Step == Tick - 1);
            if (!Clear) Lag += Step - P.Rx->Current().Step;
            Everyone &= P.Tx->Outstanding() == 0 && P.Rx->Current().Complete && P.Rx->Current().Step == Steps;
        }
        if (!Clear) Durations[Tick - 1] = std::chrono::duration<double, std::micro>(FTime::now() - Start).count();
        if (Everyone) { Recovered = Tick - Steps; break; }
    }
    REQUIRE(Recovered && Clients[0].Peak == 8);
    unsigned Applied = 0, Retries = 0, Gaps = 0;
    for (unsigned I = 0; I < Observers; ++I)
    {
        auto& P = Clients[I];
        const auto Current = P.Rx->Current();
        REQUIRE(P.Tx->Current().Complete && P.Tx->Current().Sequence == Current.Sequence);
        REQUIRE(Current.Records.size() == Objects - (Steps / 43 + I) % 17);
        for (std::size_t J = 0; J < Current.Records.size(); ++J)
        {
            REQUIRE(Current.Records[J].Key == P.Rows[J].Key);
            REQUIRE(std::ranges::equal(Current.Records[J].Payload, P.Rows[J].Payload));
        }
        Applied += P.Applied;
        Retries += P.Retries;
        Gaps += P.Gaps;
        Service.DestroyStream(P.Tx);
        Service.DestroyStream(P.Rx);
    }
    std::sort(Durations.begin(), Durations.end());
    if (Replay != EReplay::Default)
        std::printf("seed=%u ahead=%u lag=%.3f forward=%zu reverse=%zu ", Seed,
            unsigned(Replay == EReplay::LookAhead), double(Lag) / (Steps * Observers), Packets - Replies, Replies);
    std::printf("observers=%u objects=%u ticks=%u packets=%zu bytes=%zu applied=%u retries=%u gaps=%u "
        "drain=%u tick_us p50=%.2f p95=%.2f p99=%.2f\n", Observers, Objects, Steps, Packets, Wire,
        Applied, Retries, Gaps, Recovered, Durations[Steps/2], Durations[Steps*95/100], Durations[Steps*99/100]);
}

// An observer keeps a fixed neighbourhood and passes one new object per step.
// Each withdrawal retires the previous retry, but its ACK still names a valid
// baseline. With only one swap of credit the adjacent delta must suffice.
void RunMoving(IReplicationService& Service, unsigned AckDelay, std::size_t Budget, unsigned Rolling, bool Impaired)
{
    constexpr unsigned Fixed = 100, Ticks = 240, Window = 8, Bytes = 32;
    constexpr auto SwapBytes = 2 * KReplicationOperationBytes + Bytes;
    const auto Count = Fixed + Rolling;
    const auto FullBytes = KReplicationHeaderBytes + Count * (KReplicationOperationBytes + Bytes);
    const FReplicationScope Scope{Impaired ? 3u : 2u, AckDelay, Budget};
    const FReplicationLimits Limits{Count, Count * Bytes, FullBytes, Window};
    auto* Tx = Service.CreateStream(Scope, Limits);
    auto* Rx = Service.CreateStream(Scope, Limits);
    REQUIRE(Tx && Rx);

    std::vector<FReplicationRecord> Rows;
    for (unsigned I = 1; I <= Count; ++I)
        Rows.push_back({{I, 1, 1}, FData(Bytes, std::byte(I)), I <= Fixed ? 0u : 100u});
    REQUIRE(Tx->Build(0, Rows) == R::Success && Tx->Packet().size() == FullBytes);
    REQUIRE(Rx->Stage(Tx->Packet()) == R::Success && Rx->Commit() == R::Success);
    REQUIRE(Tx->Acknowledge(Rx->Ack()) == R::Success);

    struct FDelivery { unsigned Due, Step; FData Body; };
    std::vector<FDelivery> Images, Acks;
    std::array<double, Ticks> BuildTimes{};
    std::size_t Wire = 0, RetryBytes = 0;
    unsigned Confirmed = 0, LateImages = 0, LateAcks = 0;
    for (unsigned Tick = 1; Tick <= Ticks + (std::max)(Window, AckDelay); ++Tick)
    {
        std::erase_if(Acks, [&](const FDelivery& Ack)
        {
            if (Ack.Due > Tick) return false;
            const auto Before = Tx->Current().Step;
            if (Ack.Step < Before || (std::min)(Ticks, Tick - 1) - Ack.Step >= Window)
            {
                REQUIRE(Tx->Acknowledge(Ack.Body) == R::Stale && Tx->Current().Step == Before);
                ++LateAcks;
            }
            else
            {
                REQUIRE(Tx->Acknowledge(Ack.Body) == R::Success && Tx->Current().Step == Ack.Step);
                ++Confirmed;
            }
            return true;
        });

        // The impaired path periodically loses one image and one ACK, and
        // delivers older images and ACKs out of order. A lost final image
        // must be repairable without replaying any withdrawn object.
        if (Tick <= Ticks)
        {
            for (auto I = Fixed; I < Count; ++I)
            {
                Rows[I].Key.Object = I + 1 + Tick;
                std::ranges::fill(Rows[I].Payload, std::byte(Rows[I].Key.Object & 255));
            }
            const auto Start = FTime::now();
            REQUIRE(Tx->Build(Tick, Rows, Budget) == R::Success);
            BuildTimes[Tick - 1] = std::chrono::duration<double, std::micro>(FTime::now() - Start).count();
            const auto Packet = Tx->Packet();
            const auto Gap = Tick - Tx->Current().Step;
            REQUIRE(Gap && (Gap <= Window || AckDelay > Window));
            REQUIRE(Tx->Staged().Complete && !Tx->Staged().Full);
            const auto Changes = (std::min<std::uint64_t>)(Gap, Rolling);
            const bool Adjacent = Gap > Window || KReplicationHeaderBytes + Changes * SwapBytes > Budget;
            REQUIRE(Tx->Staged().Base == (Adjacent ? Tx->Staged().Sequence - 1 : Tx->Current().Sequence));
            const auto Replaced = Adjacent ? 1u : Changes;
            REQUIRE(Packet.size() == KReplicationHeaderBytes + Replaced * SwapBytes);
            REQUIRE(Packet.size() <= Budget && Tx->Outstanding() == 1 && std::ranges::equal(Tx->Retry(), Packet));
            Wire += Packet.size();
            if (!Impaired || (Tick % 16 != 2 && Tick != Ticks))
            {
                unsigned Lag = 0;
                if (Impaired && Tick % 16 == 1) Lag = 1;
                if (Impaired && Tick % 16 == 5) Lag = 2;
                Images.push_back({Tick + Lag, Tick, FData(Packet.begin(), Packet.end())});
            }
        }
        else if (Impaired && Tick == Ticks + 1)
        {
            REQUIRE(Tx->Build(Ticks, Rows, Budget) == R::Unchanged);
            const auto Retry = Tx->Retry();
            REQUIRE(!Retry.empty() && std::ranges::equal(Retry, Tx->Packet()));
            RetryBytes = Retry.size();
            Images.push_back({Tick, Ticks, FData(Retry.begin(), Retry.end())});
        }

        std::erase_if(Images, [&](const FDelivery& Image)
        {
            if (Image.Due > Tick) return false;
            const auto Before = Rx->Current().Step;
            if (Image.Step < Before)
            {
                REQUIRE(Rx->Stage(Image.Body) == R::Stale && Rx->Current().Step == Before);
                ++LateImages;
                return true;
            }
            REQUIRE(Rx->Stage(Image.Body) == R::Success && Rx->Commit() == R::Success);
            const auto View = Rx->Current();
            REQUIRE(View.Step == Image.Step && View.Complete && !View.Full && View.Records.size() == Count);
            for (unsigned I = 0; I < Count; ++I)
            {
                const unsigned Id = I + 1 + (I < Fixed ? 0 : Image.Step);
                const auto& Row = View.Records[I];
                REQUIRE(Row.Key == FReplicationKey{Id, 1, 1} && Row.Payload.size() == Bytes);
                REQUIRE(std::ranges::all_of(Row.Payload, [Id](std::byte V) { return V == std::byte(Id & 255); }));
            }
            if (!Impaired || Image.Step % 16 != 9)
            {
                const auto Ack = Rx->Ack();
                const unsigned Extra = Impaired && Image.Step % 16 == 13 ? 2 : 0;
                Acks.push_back({Tick + AckDelay + Extra, Image.Step, FData(Ack.begin(), Ack.end())});
            }
            return true;
        });
        REQUIRE(Tx->Current().Step <= Rx->Current().Step);
    }
    REQUIRE(Images.empty() && Acks.empty() && !Tx->Outstanding() && Tx->Retry().empty());
    REQUIRE(Tx->Current().Step == Ticks && Rx->Current().Sequence == Tx->Current().Sequence);
    if (Impaired)
    {
        // Each group of 16 loses one image and one ACK. One further image
        // and ACK arrive too late. The terminal loss is fully repaired.
        REQUIRE(LateImages == Ticks / 16 && LateAcks == Ticks / 16);
        REQUIRE(Confirmed == Ticks - 4 * (Ticks / 16) && RetryBytes);
    }
    else
    {
        REQUIRE(Confirmed == (AckDelay > Window ? Window : Ticks));
        REQUIRE(LateAcks == Ticks - Confirmed && Wire == Ticks * (KReplicationHeaderBytes + SwapBytes));
    }
    Service.DestroyStream(Tx);
    Service.DestroyStream(Rx);

    std::sort(BuildTimes.begin(), BuildTimes.end());
    std::printf("moving=%u ticks=%u ack_delay=%u budget=%zu delta_bytes=%zu retry_bytes=%zu "
        "confirmed=%u late_images=%u late_acks=%u build_us p50=%.2f p95=%.2f p99=%.2f\n",
        Rolling, Ticks, AckDelay, Budget, Wire, RetryBytes, Confirmed, LateImages, LateAcks,
        BuildTimes[Ticks/2], BuildTimes[Ticks*95/100], BuildTimes[Ticks*99/100]);
}
}

int main(int Argc, char** Argv)
{
    FServiceRegistry Registry;
    FModuleManager Manager(Registry);
    REQUIRE(Manager.InstallBatch(Plugins, std::filesystem::current_path()));
    {
        auto Service = Registry.Acquire<IReplicationService>();
        REQUIRE(Service);
        Run(*Service);
        if (Argc == 2 && std::string_view{Argv[1]} == "--compare-retry")
        {
            for (unsigned Seed = 32567; Seed < 32567 + 64; ++Seed)
            {
                Run(*Service, EReplay::HeadOnly, Seed);
                Run(*Service, EReplay::LookAhead, Seed);
            }
        }
        for (unsigned Delay : {1u, 2u, 5u, 8u, 9u})
            for (std::size_t Budget : {1172u, 5332u})
                RunMoving(*Service, Delay, Budget, 1, false);
        RunMoving(*Service, 5, 152, 12, false);
        RunMoving(*Service, 2, 1172, 12, true);
    }
    REQUIRE(Manager.UninstallAll());
}
