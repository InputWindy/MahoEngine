// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <array>
#include <cmath>
#include <cstddef>
#include <optional>

namespace Maho
{
// Seconds on two monotonic clocks. Only compare differences within a
// timeline. Reset on discontinuities (e.g. suspend or new remote clock).
struct FClockExchange
{
    double Send, RemoteReceive, RemoteSend, Receive;
};

struct FNetworkTime
{
    double Remote = 0;
    double SampleRTT = 0;
    double Uncertainty = 0;
    double Jitter = 0; // smoothed absolute difference of adjacent RTTs
};

// Passive estimator, no socket or tick dependency. At equal clock rates,
// remoteSend-receive <= offset <= remoteReceive-send. Keep recent low
// delay samples. This is an estimate for presentation, never simulation authority.
class FNetworkClock
{
public:
    [[nodiscard]] bool Observe(FClockExchange X) noexcept
    {
        const double RTT = (X.Receive - X.Send) - (X.RemoteSend - X.RemoteReceive);
        const double Offset = (X.RemoteReceive - X.Send) * 0.5 + (X.RemoteSend - X.Receive) * 0.5;
        if (!std::isfinite(RTT) || !std::isfinite(Offset) || RTT < 0 ||
            X.RemoteSend < X.RemoteReceive || X.Receive < X.Send ||
            (Count && (X.Send <= Last.Send || X.Receive < Last.Receive))) return false;
        if (Count) Jitter += (std::abs(RTT - LastRTT) - Jitter) / 16;
        Last = X;
        LastRTT = RTT;
        Samples[Cursor] = {X.Receive, Offset, RTT, X.Receive - X.Send};
        Cursor = (Cursor + 1) % Samples.size();
        if (Count < Samples.size()) ++Count;
        return true;
    }

    // MaxAge and allowed relative clock drift are caller policy. Reject stale
    // estimates instead of extrapolating indefinitely past a connection loss.
    [[nodiscard]] std::optional<FNetworkTime> Estimate(double Now, double MaxAge, double Drift) const noexcept
    {
        if (!Count || !std::isfinite(Now) || !std::isfinite(MaxAge) || !std::isfinite(Drift) ||
            MaxAge < 0 || Drift < 0 || Now < Last.Receive) return {};
        std::optional<FNetworkTime> Best;
        for (std::size_t I = 0; I < Count; ++I)
        {
            const auto& S = Samples[I];
            const double Age = Now - S.Local;
            // The remote clock also runs during its processing interval.
            const double Error = S.RTT * 0.5 + (Age + S.Elapsed) * Drift;
            if (Age <= MaxAge && std::isfinite(Error) && std::isfinite(Now + S.Offset) &&
                (!Best || Error < Best->Uncertainty))
                Best = FNetworkTime{Now + S.Offset, S.RTT, Error, Jitter};
        }
        return Best;
    }
private:
    struct FSample { double Local, Offset, RTT, Elapsed; };
    std::array<FSample, 16> Samples{};
    FClockExchange Last{};
    double LastRTT = 0, Jitter = 0;
    std::size_t Count = 0, Cursor = 0;
};
} // namespace Maho
