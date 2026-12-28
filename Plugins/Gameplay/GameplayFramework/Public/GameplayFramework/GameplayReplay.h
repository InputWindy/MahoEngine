// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <GameplayFramework/GameplayFramework.h>

namespace Maho
{
enum class EGameplayReplayError : std::uint8_t
{
    None, InvalidRecording, WrongScenario, UnsupportedFeature, Capacity,
    Initialize, Discontinuity, Input, Simulation, Diverged, Exception
};

struct FGameplayReplayResult
{
    EGameplayReplayError Error{};
    std::uint64_t Tick = 0;
    EGameplayTickResult Simulation = EGameplayTickResult::NotInitialized;
    EGameplayPhase Phase = EGameplayPhase::Idle;
    std::string Feature{};
    explicit operator bool() const noexcept { return Error == EGameplayReplayError::None; }
};

/// Driver-only. Store logical project data, never pointers, transient entity
/// handles, device resources or VM references. World owns Game and supplies
/// Initialize(seed), Apply(input) and Observe() const. Apply must validate
/// before mutation. Rebuild in isolation, including backend registrations.
/// Use a new scenario number when assets, rules or the feature list change.
/// Callbacks must not edit the log, drive Game or replace Live. Neither
/// another recording nor another thread may use the same world concurrently.
template <typename TSeed, typename TInput, typename TObservation>
struct TGameplayReplay
{
    struct FStep
    {
        std::uint64_t Tick = 0;
        std::uint64_t FrameNumber = 0;
        double DeltaTime = 0;
        double FocusX = 0, FocusY = 0, FocusZ = 0;
        TInput Input{};
        TObservation Expected{};
        std::uint64_t FixedSteps = 0;
        double Debt = 0;
        double ElapsedTime = 0;
    };

    std::uint64_t Scenario = 0;
    std::uint32_t Dimension = 0;
    double FixedDelta = 0;
    TSeed Seed{};
    TObservation Initial{};
    std::uint64_t Count = 0;
    std::vector<FStep> Steps;

    using EError = EGameplayReplayError;
    using FResult = FGameplayReplayResult;

    template <typename TWorld>
    [[nodiscard]] FResult Start(std::unique_ptr<TWorld>& Live, const TSeed& InSeed, std::uint64_t InScenario)
    try
    {
        static_assert(std::is_nothrow_move_assignable_v<TGameplayReplay>);
        if (Busy) { return {EError::Discontinuity}; }
        FGuard Guard(Busy);
        if (!InScenario) { return {EError::WrongScenario}; }
        if (Live && !Live->Game.IsAtRest()) { return {EError::Discontinuity}; }
        TGameplayReplay Fresh;
        Fresh.Scenario = InScenario;
        Fresh.Seed = InSeed;
        auto Next = std::make_unique<TWorld>();
        if (auto R = Fresh.Open(*Next); !R) { return R; }
        Fresh.Dimension = Space<TWorld>();
        Fresh.FixedDelta = Next->Game.GetClock().FixedDeltaTime;
        Fresh.Initial = std::as_const(*Next).Observe();
        if (Live && !Live->Game.IsAtRest()) { return {EError::Discontinuity}; }
        *this = std::move(Fresh);
        Busy = true;
        Live.swap(Next);
        return {EError::None, 0, EGameplayTickResult::Success};
    }
    catch (...) { return {EError::Exception}; }

    /// Each record is a complete synchronous tick. The caller may supply the
    /// world's normal task system. Caller-owned pointers are never persisted.
    /// If applying or observing a step fails, restore the last successful
    /// prefix into a fresh world before continuing.
    template <typename TWorld>
    [[nodiscard]] FResult Record(TWorld& World, const FGameplayFrameParams& Params, const TInput& Input,
                                 std::size_t MaxSteps = std::numeric_limits<std::size_t>::max())
    {
        if (Busy) { return {EError::Discontinuity}; }
        FGuard Guard(Busy);
        auto& Game = World.Game;
        const auto Index = Count + 1;
        if (!Scenario || Count != Steps.size() || Dimension != Space<TWorld>() ||
            FixedDelta != Game.GetClock().FixedDeltaTime) { return {EError::InvalidRecording, Index}; }
        if (Count >= MaxSteps || Count >= Steps.max_size()) { return {EError::Capacity, Index}; }
        if (Params.UserFrameData || !Params.bWaitTasksAtFrameEnd || !Params.FocusWorldPos.IsFinite()
            || !std::isfinite(Params.DeltaTime) || Params.DeltaTime < 0) { return {EError::Input, Index}; }
        if (!Game.IsAtRest() || Game.GetLastTickResult() != EGameplayTickResult::Success
            || Game.GetTickProgress().CompletedTick != Count)
        {
            return {EError::Discontinuity, Index};
        }
        try
        {
            if (auto R = CheckFeatures(World, Index); !R) { return R; }
            if (Count && (Steps.back().Tick != Count || !MatchesTime(World, Steps.back())))
            {
                return {EError::Discontinuity, Index};
            }
            if (!(std::as_const(World).Observe() == (Count ? Steps.back().Expected : Initial)))
            {
                return {EError::Discontinuity, Index};
            }
            const auto& P = Params.FocusWorldPos;
            Steps.push_back({Index, Params.FrameNumber, Params.DeltaTime, P.X, P.Y, P.Z, Input});
            auto& Step = Steps.back();
            if (auto R = Advance(World, Step, Params.Tasks); !R)
            {
                Steps.pop_back();
                return R;
            }
            Step.Expected = std::as_const(World).Observe();
            Step.FixedSteps = Game.GetClock().CompletedFixedSteps;
            Step.Debt = Game.GetClock().PendingFixedTime;
            Step.ElapsedTime = Game.GetClock().ElapsedTime;
            ++Count;
            return {EError::None, Count, EGameplayTickResult::Success, EGameplayPhase::Complete};
        }
        catch (...)
        {
            if (Steps.size() > Count) { Steps.pop_back(); }
            return {EError::Exception, Index};
        }
    }

    /// Deserialization and validation happen outside the running world.
    /// Optional ReplayTasks must be a dedicated idle instance owned by the driver.
    /// Only a fully verified reconstruction replaces Live.
    template <typename TWorld>
    [[nodiscard]] FResult Restore(std::unique_ptr<TWorld>& Live, std::uint64_t InScenario,
                                  FTaskSystem* ReplayTasks = nullptr) const
    {
        if (Busy) { return {EError::Discontinuity}; }
        FGuard Guard(Busy);
        if (!Scenario || Scenario != InScenario || Dimension != Space<TWorld>()) { return {EError::WrongScenario}; }
        if (Live && !Live->Game.IsAtRest()) { return {EError::Discontinuity}; }
        if (Count != Steps.size() || !(FixedDelta > 0) || !std::isfinite(FixedDelta)) { return {EError::InvalidRecording}; }
        std::uint64_t Index = 0;
        try
        {
            auto Next = std::make_unique<TWorld>();
            if (auto R = Open(*Next); !R) { return R; }
            if (FixedDelta != Next->Game.GetClock().FixedDeltaTime) { return {EError::WrongScenario}; }
            if (!(std::as_const(*Next).Observe() == Initial)) { return {EError::Diverged}; }
            for (const auto& Step : Steps)
            {
                ++Index;
                if (Step.Tick != Index || !std::isfinite(Step.DeltaTime) || Step.DeltaTime < 0
                    || !FVec3d{Step.FocusX, Step.FocusY, Step.FocusZ}.IsFinite())
                {
                    return {EError::InvalidRecording, Index};
                }
                if (ReplayTasks)
                {
                    const auto Frame = ReplayTasks->Frame() + 1;
                    if (!Frame || ReplayTasks->Advance(Frame).Frame != Frame) { return {EError::Simulation, Index}; }
                }
                if (auto R = Advance(*Next, Step, ReplayTasks); !R) { return R; }
                if (!MatchesTime(*Next, Step) || !(std::as_const(*Next).Observe() == Step.Expected))
                {
                    return {EError::Diverged, Index, EGameplayTickResult::Success, EGameplayPhase::Complete};
                }
            }
            if (Live && !Live->Game.IsAtRest()) { return {EError::Discontinuity, Index}; }
            Live.swap(Next);
            return {EError::None, Count, EGameplayTickResult::Success, Count ? EGameplayPhase::Complete : EGameplayPhase::Idle};
        }
        catch (...) { return {EError::Exception, Index}; }
    }

    /// Publish a separately decoded recording and its verified world together.
    template <typename TWorld>
    [[nodiscard]] FResult Adopt(TGameplayReplay&& Candidate, std::unique_ptr<TWorld>& Live, std::uint64_t InScenario)
    {
        static_assert(std::is_nothrow_move_assignable_v<TGameplayReplay>);
        if (Busy || this == &Candidate) { return {EError::Discontinuity}; }
        FGuard Guard(Busy);
        auto R = Candidate.Restore(Live, InScenario);
        if (R) { *this = std::move(Candidate); }
        return R;
    }

private:
    struct FGuard
    {
        bool& Flag;
        explicit FGuard(bool& Value) : Flag(Value) { Flag = true; }
        ~FGuard() { Flag = false; }
    };
    mutable bool Busy = false;

    template <typename TWorld>
    static constexpr std::uint32_t Space() noexcept
    {
        using TGame = std::remove_cvref_t<decltype(std::declval<TWorld&>().Game)>;
        return static_cast<std::uint32_t>(TGame::FTraits::Dimension);
    }

    template <typename TWorld>
    static bool MatchesTime(const TWorld& World, const FStep& Step)
    {
        const auto& Clock = World.Game.GetClock();
        return Step.FrameNumber == Clock.FrameNumber && Step.DeltaTime == Clock.DeltaTime
            && Step.ElapsedTime == Clock.ElapsedTime && Step.FixedSteps == Clock.CompletedFixedSteps
            && Step.Debt == Clock.PendingFixedTime;
    }

    template <typename TWorld>
    static FResult CheckFeatures(const TWorld& World, std::uint64_t Tick)
    {
        if (const auto* Blocker = World.Game.GetReplayBlocker())
        {
            return {EError::UnsupportedFeature, Tick, World.Game.GetLastTickResult(),
                    World.Game.GetTickProgress().Phase, std::string(Blocker->GetName())};
        }
        return {};
    }

    template <typename TWorld>
    FResult Open(TWorld& World) const
    {
        if (!World.Initialize(Seed) || World.Game.GetLastTickResult() != EGameplayTickResult::Success
            || World.Game.GetTickProgress().Tick) { return {EError::Initialize}; }
        return CheckFeatures(World, 0);
    }

    template <typename TWorld>
    static FResult Advance(TWorld& World, const FStep& Step, FTaskSystem* Tasks)
    {
        if (!World.Apply(Step.Input)) { return {EError::Input, Step.Tick}; }
        if (auto R = CheckFeatures(World, Step.Tick); !R) { return R; }
        auto& Game = World.Game;
        const auto Result = Game.Tick({Step.FrameNumber, Step.DeltaTime, {Step.FocusX, Step.FocusY, Step.FocusZ}, Tasks});
        if (Result != EGameplayTickResult::Success || Game.GetTickProgress().CompletedTick != Step.Tick)
        {
            return {EError::Simulation, Step.Tick, Result, Game.GetTickProgress().Phase, std::string(Game.GetFailedFeatureName())};
        }
        return {};
    }
};
} // namespace Maho
