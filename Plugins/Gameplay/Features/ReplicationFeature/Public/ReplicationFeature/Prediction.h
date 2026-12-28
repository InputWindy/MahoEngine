// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <Replication/Commands.h>
#include <Replication/History.h>

#include <memory>

namespace Maho::Gameplay
{
// One driver per continuous owner, object and simulation. The command lane may
// carry other objects and actions. Input numbers belong to this prediction only.
// State and Input are detached values. Step(State&, const Input&) is pure.
// Calls are serial, without reentry. Allocation or a throwing step can throw
// before commit. Submit(input number) must be noexcept and accept exactly once.
template<class State, class Input>
class TPredictionDriver final
{
    using FId = std::uint64_t;
    struct FSample { FId Number; Input Value; };
    struct FBinding { FId Command; bool Rejected; };
    using FHistory = TPredictionHistory<State, FSample>;

public:
    // After losing local history, keep the highest number already sent to
    // avoid reusing it while a prior command is awaiting a decision or state.
    explicit TPredictionDriver(State Initial, std::size_t MaxPending, FId Through = 0, FId Revision = 0,
        FId LastSent = 0)
        : Limit(MaxPending), Base(std::move(Initial)), Watermark(Through), Version(Revision),
          LostThrough(LastSent), History(std::make_unique<FHistory>(Base, Limit, (std::max)(Through, LastSent))) {}

    [[nodiscard]] const State& Predicted() const noexcept { return History->Predicted(); }
    [[nodiscard]] FId Last() const noexcept { return History->Last(); }
    [[nodiscard]] FId Through() const noexcept { return Watermark; }
    [[nodiscard]] FId Revision() const noexcept { return Version; }
    [[nodiscard]] std::size_t Pending() const noexcept { return History->Pending(); }

    // Reserve and simulate before touching the outbox. After Submit accepts,
    // only a pointer swap and scalar assignment remain.
    template<class TStep, class TSubmit>
    [[nodiscard]] EPredictionResult Predict(FId Command, const Input& Value, TStep&& Step, TSubmit&& Submit)
    {
        static_assert(std::is_nothrow_invocable_r_v<bool, TSubmit&, FId>);
        if (Command <= LastCommand) return EPredictionResult::Stale;
        if (Pending() >= Limit || Last() == UINT64_MAX) return EPredictionResult::Capacity;
        const auto Number = Last() + 1;
        auto Candidate = std::make_unique<FHistory>(*History);
        const auto Result = Candidate->Predict(Number, {Number, Value},
            [&](State& S, const FSample& Sample) { return Step(S, Sample.Value); });
        if (Result != EPredictionResult::Success) return Result;
        Lane.push_back({Command, false});
        if (!Submit(Number))
        {
            Lane.pop_back();
            return EPredictionResult::Failed;
        }
        LastCommand = Command;
        History.swap(Candidate);
        return EPredictionResult::Success;
    }

    // A rejection can remove speculation immediately. An acceptance alone
    // never advances the authoritative watermark. Late receipts for inputs
    // already included in a correction have nothing left to modify.
    template<class TStep>
    [[nodiscard]] EPredictionResult Decisions(const FCommandDecisions& D, TStep&& Step)
    {
        if (!D.First || D.Last < D.First || D.Last - D.First >= 64) return EPredictionResult::Failed;
        if (std::ranges::none_of(Lane, [&](const auto& B) { return !B.Rejected && Rejected(B, D); }))
            return EPredictionResult::Success;
        return Replay(Base, Watermark, D, Step);
    }

    // A newer authoritative image can correct a position without consuming
    // any input. A gap means the requested history is lost. Rebase explicitly
    // on that image so later inputs can continue from its number.
    template<class TStep>
    [[nodiscard]] EPredictionResult Correct(FId Revision, FId Through, State Authoritative, TStep&& Step)
    {
        if (Revision <= Version || Through < Watermark) return EPredictionResult::Stale;
        const bool BeyondHistory = Through > Last();
        const bool Gap = BeyondHistory || (Through > Watermark && Through <= LostThrough);
        if (BeyondHistory)
        {
            History = std::make_unique<FHistory>(Authoritative, Limit, Through);
            Lane.clear();
        }
        else
        {
            const auto Result = Replay(Authoritative, Through, {}, Step);
            if (Result != EPredictionResult::Success) return Result;
        }
        using std::swap;
        swap(Base, Authoritative);
        Watermark = Through;
        Version = Revision;
        return Gap ? EPredictionResult::Gap : EPredictionResult::Success;
    }

private:
    static bool Rejected(const FBinding& B, const FCommandDecisions& D) noexcept
    {
        return B.Rejected || (B.Command >= D.First && B.Command <= D.Last && !D.Accepted(B.Command));
    }

    template<class TStep>
    EPredictionResult Replay(const State& Source, FId Through, const FCommandDecisions& D, TStep& Step)
    {
        const auto Floor = History->Confirmed();
        auto Skip = static_cast<std::size_t>(std::max(Floor, Through) - Floor);
        // A contiguous prefix of rejected inputs can be forgotten even if
        // the authority has not produced another state sample.
        while (Skip < Lane.size() && Rejected(Lane[Skip], D)) ++Skip;
        const auto Result = History->Correct(History->Revision() + 1, Floor + Skip, Source,
            [&](State& S, const FSample& Item)
            {
                const auto Index = static_cast<std::size_t>(Item.Number - Floor - 1);
                return Rejected(Lane[Index], D) || Step(S, Item.Value);
            });
        if (Result != EPredictionResult::Success) return Result;
        while (Skip) { Lane.pop_front(); --Skip; }
        if (D.First) for (auto& B : Lane) B.Rejected = Rejected(B, D);
        return Result;
    }

    const std::size_t Limit;
    State Base;
    FId Watermark, Version, LostThrough, LastCommand = 0;
    std::unique_ptr<FHistory> History;
    std::deque<FBinding> Lane;
};
} // namespace Maho::Gameplay
