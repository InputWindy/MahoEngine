// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <ComputeCPU/Batch.h>
#include <ComputeGraph/Timeline.h>
#include <GameplayFramework/GameplayFramework.h>
#include <cstdint>
#include <functional>
#include <limits>
#include <memory>
#include <stdexcept>
#include <utility>

namespace Maho::ComputeWorld
{
// A driver-owned binding between one fixed-step world and one pure transition.
// InputAt returns the same immutable command for retries of a logical step.
// The graph and input source must remain valid through the last world detach.
template<class T, class TInput>
class TGameplayTimeline final : public IGameplayFeature
{
public:
    using FSample = Compute::TSample<T>;
    using FSource = std::function<TInput(std::uint64_t)>;

    TGameplayTimeline(const Compute::FGraph& InPlan, Compute::TResourceRef<T> InPrevious,
        Compute::TResourceRef<TInput> InCommand, Compute::TResourceRef<T> InNext,
        FSample Initial, FSource Source)
        : Plan(InPlan), Previous(InPrevious), Command(InCommand), Next(InNext), InputAt(std::move(Source))
    {
        if (!InputAt || !Line.Reset(std::move(Initial)))
            throw std::invalid_argument("Missing step source or initial sample");
    }

    std::string_view GetName() const noexcept override { return "WorldTimeline"; }
    bool RequiresFixedStep() const noexcept override { return true; }

    bool OnAttach(const FGameplayContext&) override
    {
        // Gameplay resets its own step counter on every initialization.
        Base = Line.Current().Step;
        return Plan.IsCompiled() && !Line.Pending();
    }

    void OnFixedTick(const FGameplayTickContext& Context) override
    {
        // Gameplay joins the previous substep before issuing this callback.
        if (!Context.Clock || !Context.Tasks || !Confirm(Context.Clock->CompletedFixedSteps))
        {
            Context.Fail();
            return;
        }
        const auto& Current = Line.Current();
        if (Current.Step == Max || Current.Version == Max) { Context.Fail(); return; }
        const auto Target = Current.Step + 1;
        const Compute::TSample<TInput> Signal{std::make_shared<const TInput>(InputAt(Target)), Target, Target};
        auto Run = Line.Begin(Plan, Previous);
        if (!Run.BindSample(Command, Signal, {Target, 0}) || !Run.Require(Next)
            || !Compute::ScheduleCPU(Run, *Context.Tasks)
            || !Line.Stage(std::move(Run), Next, Current.Version + 1, Attempt))
            Context.Fail();
    }

    // Only a successful frame barrier may hand the sample to external readers.
    template<class TPolicy>
    bool Publish(TGameplayFramework<TPolicy>& Game, FSample& Out)
    {
        bool Accepted = false;
        return Game.WithCompletedTick([&](auto&, const FGameplayTickProgress& Progress)
        {
            if (Progress.Tick != Progress.CompletedTick || !Confirm(Game.GetClock().CompletedFixedSteps)) return;
            Out = Line.Current();
            Accepted = true;
        }) && Accepted;
    }

    // Failed gameplay ticks latch. Resolve their successful fixed-step prefix
    // privately, before Shutdown wipes the clock. Never publish a failed tick.
    template<class TPolicy>
    bool PrepareRestart(const TGameplayFramework<TPolicy>& Game)
    {
        if (!Game.IsAtRest() || Game.GetLastTickResult() == EGameplayTickResult::Success) return false;
        const auto Completed = Game.GetClock().CompletedFixedSteps;
        if (Completed > Max - Base) return false;
        if (Line.Current().Step == Base + Completed && Line.Pending() && !Line.Cancel(Attempt)) return false;
        if (!Confirm(Completed)) return false;
        const auto Checkpoint = Line.Current();
        return Line.Reset(Checkpoint);
    }

    void OnDetach(const FGameplayContext&) noexcept override { Line.Cancel(); }

private:
    static constexpr auto Max = std::numeric_limits<std::uint64_t>::max();
    bool Confirm(std::uint64_t Completed)
    {
        if (Completed > Max - Base) return false;
        const auto Step = Base + Completed;
        return Line.Pending() ? Line.Confirm(Attempt, Step) : Line.Current().Step == Step;
    }
    const Compute::FGraph& Plan;
    const Compute::TResourceRef<T> Previous;
    const Compute::TResourceRef<TInput> Command;
    const Compute::TResourceRef<T> Next;
    const FSource InputAt;
    Compute::TTimeline<T> Line;
    typename Compute::TTimeline<T>::FTicket Attempt;
    std::uint64_t Base{};
};
}
