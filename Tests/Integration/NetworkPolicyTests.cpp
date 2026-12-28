// Copyright (c) 2026 Maho Engine contributors.
#include <Network/Clock.h>
#include <Replication/Commands.h>
#include <Replication/History.h>
#include <ReplicationComponent/ReplicationComponent.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <random>

#if __has_include(<ECS/IECS.h>) || __has_include(<RHI/IRHI.h>)
#error Command and timeline consumers do not need an ECS or renderer.
#endif

namespace
{
using namespace Maho;
using namespace Maho::Gameplay;
using C = ECommandResult;
using P = EPredictionResult;
using FData = std::vector<std::byte>;
constexpr FReplicationScope Scope{91, 8, 14, 3};
constexpr FReplicationKey Key{42, 9, 6};
#define CHECK(...) do { if (!(__VA_ARGS__)) { std::fprintf(stderr, "Policy %d: %s\n", __LINE__, #__VA_ARGS__); \
    std::exit(1); } } while(false)

void Time()
{
    FNetworkClock Clock;
    CHECK(!Clock.Estimate(0, 1, 0));
    CHECK(!Clock.Observe({1, 9, 20, 2}));
    CHECK(Clock.Observe({1, 11.125, 11.25, 1.375}));
    auto T = Clock.Estimate(1.5, 1, 0);
    CHECK(T && T->Remote == 11.5 && T->Uncertainty == .125 && T->SampleRTT == .25);
    CHECK(!Clock.Observe({1, 11, 11, 2}));
    CHECK(!Clock.Observe({2, 11, 12, std::numeric_limits<double>::infinity()}));
    CHECK(Clock.Observe({2, 12.5, 12.5, 3}));
    T = Clock.Estimate(3, 2, .0001);
    CHECK(T && T->Jitter > 0 && T->SampleRTT == .25 && T->Uncertainty > .125);
    CHECK(!Clock.Estimate(3.5, .25, 0));
    for (int I = 0; I < 40; ++I) CHECK(Clock.Observe({4. + I, 14.5 + I, 14.75 + I, 5.25 + I}));
    CHECK(Clock.Estimate(45, 3, 0)->SampleRTT == 1);
    FNetworkClock Skew;
    const double Rate = 1025. / 1024;
    CHECK(Skew.Observe({0, 0, Rate, Rate}));
    T = Skew.Estimate(Rate, 1, Rate - 1);
    CHECK(T && std::abs(T->Remote - Rate * Rate) <= T->Uncertainty);

    TInterpolationHistory<double> Samples(3);
    const auto Lerp = [](double A, double B, double F) { return std::lerp(A, B, F); };
    const auto S = UINT64_MAX - 100;
    CHECK(Samples.Insert(S, 4) && Samples.Insert(S + 2, 12));
    CHECK(!Samples.Sample(S, .5, 1, Lerp));
    CHECK(Samples.Sample(S, .5, 2, Lerp) == 6);
    CHECK(!Samples.Sample(S + 2, .5, 2, Lerp));
    CHECK(Samples.Insert(S + 1, 5) && !Samples.Insert(S + 1, 7));
    CHECK(Samples.Sample(S, .5, 1, Lerp) == 4.5);
    CHECK(Samples.Insert(S + 3, 18) && !Samples.Insert(S, 3) && Samples.Size() == 3);
    CHECK(!Samples.Sample(S + 4, 0, 1, Lerp));
    Samples.Clear();
    CHECK(!Samples.Sample(S + 1, 0, 1, Lerp));

    TPredictionHistory<int, int> H(10, 3);
    const auto Add = [](int& State, int Input) { State += Input; return State <= 100; };
    CHECK(H.Predict(2, 1, Add) == P::Gap && H.Predict(1, 99, Add) == P::Failed);
    CHECK(H.Predicted() == 10 && !H.Pending());
    CHECK(H.Predict(1, 5, Add) == P::Success && H.Predict(2, 4, Add) == P::Success);
    CHECK(H.Predict(3, 3, Add) == P::Success && H.Predict(4, 3, Add) == P::Capacity);
    CHECK(H.Correct(1, 1, 96, Add) == P::Failed && H.Predicted() == 22 && H.Pending() == 3);
    CHECK(H.Correct(1, 1, 10, Add) == P::Success && H.Predicted() == 17 && H.Pending() == 2);
    CHECK(H.Correct(1, 1, 12, Add) == P::Stale && H.Correct(2, 4, 12, Add) == P::Gap);
    CHECK(H.Correct(3, 1, 12, Add) == P::Success && H.Predicted() == 19);
    CHECK(H.Correct(4, 3, 23, Add) == P::Success && H.Predicted() == 23 && !H.Pending());
}

void Decisions()
{
    FReplicationComponent Owner{42, 9, Scope.Observer, 3};
    CHECK(Owner.MayControl(14, Key, 3) && !Owner.MayControl(14, Key, 4));
    CHECK(!Owner.MayControl(13, Key, 3) && !Owner.MayControl(14, {42, 10, 6}, 3));
    const FCommandLimits Limits{3, 32, 300};
    FCommandOutbox Out(Scope, Limits);
    FCommandInbox In(Scope, Limits);
    FCommandDecisions Result;
    CHECK(Out.Submit(1, Key, 3, FData(33)) == C::Capacity);
    for (unsigned I = 0; I != 3; ++I) CHECK(Out.Submit(I, Key, 3, {}) == C::Success);
    CHECK(Out.Submit(4, Key, 3, {}) == C::WindowFull && Out.BufferedBytes() == 240);
    CHECK(In.Receive(Out.Packet(2)) == C::Success && In.Receive(Out.Packet(2)) == C::Duplicate);
    FData Edited(Out.Packet(2).begin(), Out.Packet(2).end());
    Edited[51] ^= std::byte{1};
    CHECK(In.Receive(Edited) == C::Conflict && !In.Next().Sequence);
    CHECK(!In.Decide(3, true) && In.Receipt().empty());
    FCommandInbox New({91, 9, 14, 3});
    CHECK(New.Receive(Out.Packet()) == C::WrongScope);
    for (std::size_t N = 0; N != Out.Packet().size(); ++N)
        CHECK(In.Receive(Out.Packet().first(N)) == C::Invalid);
    CHECK(In.Receive(Out.Packet()) == C::Success && In.Decide(1, true));
    CHECK(In.Receive(Out.Packet()) == C::Stale);
    FData First(In.Receipt().begin(), In.Receipt().end());
    CHECK(In.Receive(Out.Packet(1)) == C::Success && In.Decide(2, false) && In.Decide(3, true));
    CHECK(!In.Pending() && !In.BufferedBytes());
    FCommandOutbox Empty(Scope);
    CHECK(Empty.Confirm(In.Receipt(), Result) == C::Invalid);
    CHECK(Out.Confirm(In.Receipt(), Result) == C::Success && Result.First == 1 && Result.Last == 3);
    CHECK(Result.Accepted(1) && !Result.Accepted(2) && Result.Accepted(3) && !Result.Accepted(0));
    CHECK(Out.Confirm(In.Receipt(), Result) == C::Duplicate && Out.Confirm(First, Result) == C::Stale);
    CHECK(!Out.Pending() && !Out.BufferedBytes());
    CHECK(!Result.First && !Result.Last);
    FData Conflict(In.Receipt().begin(), In.Receipt().end());
    Conflict.back() ^= std::byte{2};
    CHECK(Out.Confirm(Conflict, Result) == C::Conflict && !Result.First);

    FCommandOutbox Wide(Scope);
    FCommandInbox Tight(Scope, {4, 32, 300});
    for (auto N : {0u, 32u, 32u, 28u}) CHECK(Wide.Submit(0, Key, 3, FData(N)) == C::Success);
    CHECK(Tight.Receive(Wide.Packet()) == C::Success);
    CHECK(Tight.Receive(Wide.Packet(2)) == C::Success);
    CHECK(Tight.Receive(Wide.Packet(3)) == C::Capacity);
    CHECK(Tight.Decide(1, true) && Tight.Receive(Wide.Packet(1)) == C::Success);
    CHECK(Tight.Decide(2, true) && Tight.Receive(Wide.Packet(3)) == C::Success);
    CHECK(Tight.Decide(3, true) && Tight.Decide(4, true));
}

// Simulated exchanges are clock-free, repeatable and never depend on a socket.
// Lose 35% in each direction, duplicate, permute and replay an old prefix.
void Stress()
{
    constexpr std::uint64_t Count = 100000;
    FCommandOutbox Out(Scope);
    FCommandInbox In(Scope);
    FCommandDecisions Seen;
    std::mt19937 Rng(1969);
    std::uint64_t Sent = 0, Decided = 0, Rounds = 0, Copies = 0;
    std::array<std::size_t, 64> Order{};
    const auto Start = std::chrono::steady_clock::now();
    while (Out.Confirmed() < Count)
    {
        CHECK(++Rounds < 50000);
        while (Sent < Count && Out.Pending() < Order.size())
        {
            const std::byte Payload[]{std::byte((Sent + 1) % 251)};
            CHECK(Out.Submit(Sent / 2, Key, 3, Payload) == C::Success);
            ++Sent;
        }
        for (std::size_t I = 0; I < Out.Pending(); ++I) Order[I] = I;
        std::shuffle(Order.begin(), Order.begin() + Out.Pending(), Rng);
        for (std::size_t I = 0; I < Out.Pending(); ++I)
        {
            if (Rng() % 100 < 35) continue;
            const auto R = In.Receive(Out.Packet(Order[I]));
            CHECK(R == C::Duplicate || R == C::Success || R == C::Stale);
            ++Copies;
        }
        CHECK(In.Pending() <= 64 && In.BufferedBytes() <= 64 * 81);
        for (;;)
        {
            const auto V = In.Next();
            if (!V.Sequence) break;
            CHECK(V.Sequence == ++Decided && V.Payload.size() == 1 && V.Payload[0] == std::byte(Decided % 251));
            CHECK(In.Decide(V.Sequence, Decided % 7 != 0));
        }
        if (!In.Receipt().empty() && Rng() % 100 >= 35)
        {
            const auto R = Out.Confirm(In.Receipt(), Seen);
            CHECK(R == C::Success || R == C::Duplicate);
            if (R == C::Success)
                for (auto I = Seen.First; I <= Seen.Last; ++I) CHECK(Seen.Accepted(I) == (I % 7 != 0));
        }
    }
    const auto Elapsed = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - Start);
    CHECK(Decided == Count && Out.Confirmed() == Count && !In.Pending() && !Out.Pending());
    std::printf("commands=%llu delivered_copies=%llu rounds=%llu elapsed_ms=%.3f\n",
        (unsigned long long)Decided, (unsigned long long)Copies, (unsigned long long)Rounds, Elapsed.count());
}
} // namespace

int main() { Time(); Decisions(); Stress(); }
