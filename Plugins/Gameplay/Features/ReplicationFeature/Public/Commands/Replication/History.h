// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <deque>
#include <iterator>
#include <map>
#include <optional>
#include <type_traits>
#include <utility>

namespace Maho::Gameplay
{
enum class EPredictionResult { Success, Capacity, Stale, Gap, Failed };

// Single driver. One history per scope + object generation + authority epoch.
// State and Input are independent values, with no shared mutable backend state.
// The domain supplies a deterministic, side-effect-free step. Include the dt,
// random inputs and dependencies in Input. No frame or dimension assumptions.
template<class State, class Input>
class TPredictionHistory
{
    static_assert(std::is_nothrow_swappable_v<State>);
    struct FEntry { std::uint64_t Sequence; Input Value; };

public:
    TPredictionHistory(State Initial, std::size_t MaxPending, std::uint64_t Sequence = 0,
        std::uint64_t Revision = 0)
        : Value(std::move(Initial)), Limit(MaxPending), Base(Sequence), Version(Revision) {}

    // Match each speculative input to its own decision, including rejections.
    // Construct the candidate first so a failed step never poisons later replay.
    template<class TStep>
    [[nodiscard]] EPredictionResult Predict(std::uint64_t Sequence, const Input& In, TStep&& Step)
    {
        if (Entries.size() >= Limit || Last() == UINT64_MAX) return EPredictionResult::Capacity;
        if (Sequence <= Last()) return EPredictionResult::Stale;
        if (Sequence != Last() + 1) return EPredictionResult::Gap;
        State Candidate(Value);
        if (!Step(Candidate, In)) return EPredictionResult::Failed;
        Entries.push_back({Sequence, In});
        using std::swap;
        swap(Candidate, Value);
        return EPredictionResult::Success;
    }

    // Through comes from the authoritative image itself, never a transport ACK
    // or a possibly newer action receipt. A correction can advance Revision
    // without consuming input (e.g. an external impulse or a blocked action).
    template<class TStep>
    [[nodiscard]] EPredictionResult Correct(std::uint64_t Revision, std::uint64_t Through,
        const State& Authoritative, TStep&& Step)
    {
        if (Revision <= Version || Through < Base) return EPredictionResult::Stale;
        if (Through > Last()) return EPredictionResult::Gap;
        State Candidate(Authoritative);
        for (const auto& E : Entries)
            if (E.Sequence > Through && !Step(Candidate, E.Value)) return EPredictionResult::Failed;
        using std::swap;
        swap(Candidate, Value);
        while (!Entries.empty() && Entries.front().Sequence <= Through) Entries.pop_front();
        Base = Through;
        Version = Revision;
        return EPredictionResult::Success;
    }

    [[nodiscard]] const State& Predicted() const noexcept { return Value; }
    [[nodiscard]] std::uint64_t Last() const noexcept { return Entries.empty() ? Base : Entries.back().Sequence; }
    [[nodiscard]] std::uint64_t Confirmed() const noexcept { return Base; }
    [[nodiscard]] std::size_t Pending() const noexcept { return Entries.size(); }
    [[nodiscard]] std::uint64_t Revision() const noexcept { return Version; }

private:
    State Value;
    std::size_t Limit;
    std::uint64_t Base, Version;
    std::deque<FEntry> Entries;
};

// One presentation timeline per continuous source. A teleport, origin change
// without conversion, generation change or clock reset invalidates the bracket.
// Select the render delay and the interpolation function in the domain.
template<class T>
class TInterpolationHistory
{
public:
    explicit TInterpolationHistory(std::size_t Capacity) : Limit(Capacity) {}

    [[nodiscard]] bool Insert(std::uint64_t Step, T Value)
    {
        if (!Limit || (Samples.size() == Limit && Step < Samples.begin()->first)) return false;
        if (!Samples.try_emplace(Step, std::move(Value)).second) return false;
        if (Samples.size() > Limit) Samples.erase(Samples.begin());
        return true;
    }

    // A gap larger than MaxGap and missing endpoints are observable. No
    // implicit extrapolation. Substep remains precise even at very large ticks.
    template<class TBlend>
    [[nodiscard]] std::optional<T> Sample(std::uint64_t Step, double Fraction,
        std::uint64_t MaxGap, TBlend&& Blend) const
    {
        if (!(Fraction >= 0 && Fraction < 1)) return {};
        const auto High = Samples.upper_bound(Step);
        if (High == Samples.begin()) return {};
        const auto Low = std::prev(High);
        if (Low->first == Step && Fraction == 0) return Low->second;
        if (High == Samples.end() || High->first - Low->first > MaxGap) return {};
        const double Alpha = (static_cast<double>(Step - Low->first) + Fraction) /
            static_cast<double>(High->first - Low->first);
        return Blend(Low->second, High->second, Alpha);
    }

    void Clear() noexcept { Samples.clear(); }
    [[nodiscard]] std::size_t Size() const noexcept { return Samples.size(); }
private:
    std::size_t Limit;
    std::map<std::uint64_t, T> Samples;
};
} // namespace Maho::Gameplay
