// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <Core/Diagnostics/Fatal.h>
#include <GameplayFramework/IGameplayFeature.h>
#include <ECS/IECSRegistryFactory.h>
#include <algorithm>
#include <cmath>
#include <limits>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace Maho
{

// Gameplay world choices are composed at compile time. The dimension is the
// single source of truth for all spatially typed features attached to a world.
struct FEmptyGameplayPolicy
{
    static constexpr ESpaceDimType Dimension = ESpaceDimType::Space2D;
    static constexpr bool bUseFixedStep = false;
    static constexpr double DefaultFixedDt = 1.0 / 60.0;
};

namespace GameplayPolicyMixins
{
template <ESpaceDimType Dim>
struct TSpace
{
    template <typename Base>
    struct Apply : Base
    {
        static constexpr ESpaceDimType Dimension = Dim;
    };
};

template <int Hertz>
struct TFixedStep
{
    template <typename Base>
    struct Apply : Base
    {
        static constexpr bool bUseFixedStep = true;
        static constexpr double DefaultFixedDt = 1.0 / Hertz;
    };
};
} // namespace GameplayPolicyMixins

template <typename... TMixins>
struct TComposeGameplayPolicy;

namespace Detail
{
template <typename Base, typename... TMixins>
struct TGameplayPolicyChain;

template <typename Base>
struct TGameplayPolicyChain<Base>
{
    using Type = Base;
};

template <typename Base, typename First, typename... Rest>
struct TGameplayPolicyChain<Base, First, Rest...>
{
    using Type = typename TGameplayPolicyChain<typename First::template Apply<Base>, Rest...>::Type;
};
} // namespace Detail

template <typename... TMixins>
struct TComposeGameplayPolicy : Detail::TGameplayPolicyChain<FEmptyGameplayPolicy, TMixins...>::Type
{
};

template <ESpaceDimType Dim>
struct TGameplayTraits
{
    static constexpr ESpaceDimType Dimension = Dim;
    static constexpr bool bUseFixedStep = false;
    static constexpr double DefaultFixedDt = 1.0 / 60.0;
};

template <ESpaceDimType Dim, typename TLegacyTraits>
struct TGameplayPolicyAdapter : TLegacyTraits
{
    static constexpr ESpaceDimType Dimension = Dim;
};


struct FGameplayFrameworkDesc
{
    std::string WorldName = "World";
};

enum class EGameplayTickResult : std::uint8_t
{
    Success,
    Pending,
    NotInitialized,
    InvalidTime,
    OriginShiftFailed,
    FixedStepFailed,
    FeatureFailed,
    TaskFailed
};

enum class EGameplayPhase : std::uint8_t { Idle, Origin, BeginFrame, FixedStep, Update, Complete };

/// Observation boundary on the driver. Tick is monotonic within one initialization,
/// even when the host reuses FrameNumber. A successful callback may already have
/// published data or performed I/O. CompletedTick advances only after the final join.
struct FGameplayTickProgress
{
    std::uint64_t Tick = 0;
    std::uint64_t CompletedTick = 0;
    std::uint64_t FrameNumber = 0;
    EGameplayPhase Phase = EGameplayPhase::Idle;
    std::size_t CompletedCallbacks = 0; // Successful synchronous prefix of this phase (or fixed step).
};

struct FGameplayFrameParams
{
    std::uint64_t FrameNumber = 1;
    double DeltaTime = 1.0 / 60.0;
    FVec3d FocusWorldPos{};
    FTaskSystem* Tasks = nullptr;
    void* UserFrameData = nullptr;
    // If false with Tasks, Tick returns Pending. Keep Tasks alive until the next join or Shutdown, and
    // must finish outstanding accesses before any structural edits, including lazy module creation.
    bool bWaitTasksAtFrameEnd = true;
};

/// Single-driver world. The registry outlives every feature. The service registry and
/// externally attached features must outlive the binding. Failed ticks latch until shutdown.
template <typename TPolicy>
class TGameplayFramework
{
public:
    using FTraits = TPolicy;
    static constexpr ESpaceDimType Dimension = FTraits::Dimension;
    using FSpace = TSpaceTraits<Dimension>;
    using FTransformT = typename FSpace::FTransform;
    static_assert(FTraits::DefaultFixedDt > 0.0
        && FTraits::DefaultFixedDt <= std::numeric_limits<double>::max());

    TGameplayFramework() = default;
    ~TGameplayFramework() { Shutdown(); }
    TGameplayFramework(const TGameplayFramework&) = delete;
    TGameplayFramework& operator=(const TGameplayFramework&) = delete;

    template <typename TFeature, typename... TArgs>
        requires std::derived_from<TFeature, IGameplayFeature>
    TFeature* AddFeature(TArgs&&... Args)
    {
        auto Owned = std::make_unique<TFeature>(std::forward<TArgs>(Args)...);
        auto* Raw = Owned.get();
        return Attach(Raw, std::move(Owned)) ? Raw : nullptr;
    }

    bool AttachExternalFeature(IGameplayFeature* Feature) { return Attach(Feature, nullptr); }

    bool DetachExternalFeature(IGameplayFeature* Feature) noexcept
    {
        if (!Feature || Busy || SubmoduleHost.IsInitializing()) { return false; }
        FGuard Guard(Busy);
        for (auto It = Features.begin(); It != Features.end(); ++It)
        {
            if (It->Feature != Feature || It->Owned) { continue; }
            if (It->Attached)
            {
                if (InvalidOrder(Feature)) { return false; }
                JoinPending();
                if (!Feature->CanDetachExternal()) { return false; }
                Feature->OnDetach(BuildContext());
            }
            Features.erase(It);
            return true;
        }
        return false;
    }

    [[nodiscard]] std::size_t GetFeatureCount() const noexcept { return Features.size(); }
    /// Valid during attach and detach, before IsInitialized() or after a failed tick.
    [[nodiscard]] bool IsAttached(const IGameplayFeature& Feature, const IECSRegistry* World) const noexcept
    {
        if (!World || Registry != World) { return false; }
        return std::any_of(Features.begin(), Features.end(), [&](const FEntry& E)
        {
            return E.Feature == &Feature && E.Attached != 0;
        });
    }
    /// First unsatisfied consumer in stable execution order, or null if valid.
    [[nodiscard]] const IGameplayFeature* ValidateOrder() const noexcept { return InvalidOrder(nullptr); }
    [[nodiscard]] const IGameplayFeature* GetReplayBlocker() const noexcept
    {
        for (const auto& Entry : Features)
        {
            if (!Entry.Feature->SupportsReplay()) { return Entry.Feature; }
        }
        return nullptr;
    }

    // ── World-Scoped Lazy Submodule Registration & Access (Zero `static` Global Singletons) ──────

    /// @brief Registers a lazy factory for a World-scoped submodule (`TInterface` deriving from
    ///        `IGameplaySubmodule`). Never constructs `TInterface` until first `Require<TInterface>()`.
    template <typename TInterface, typename TFactory>
        requires CGameplaySubmoduleFactory<TInterface, TFactory>
    bool RegisterLazySubmodule(TFactory&& Factory)
    {
        return SubmoduleHost.RegisterLazy<TInterface>(std::forward<TFactory>(Factory));
    }

    /// @brief Convenience overload registering a concrete `TImpl` for `TInterface` with captured args.
    template <typename TInterface, typename TImpl = TInterface, typename... TArgs>
        requires std::derived_from<TInterface, IGameplaySubmodule>
              && std::derived_from<TImpl, TInterface>
              && (std::copy_constructible<std::decay_t<TArgs>> && ...)
              && std::constructible_from<TImpl, std::decay_t<TArgs>&...>
    bool RegisterLazySubmoduleType(TArgs&&... Args)
    {
        return SubmoduleHost.RegisterLazyType<TInterface, TImpl>(std::forward<TArgs>(Args)...);
    }

    /// @brief Lazily materializes (on first access) and returns a registered World-scoped submodule.
    template <typename TInterface>
        requires std::derived_from<TInterface, IGameplaySubmodule>
    [[nodiscard]] TInterface* RequireSubmodule()
    {
        return SubmoduleHost.Require<TInterface>();
    }

    /// @brief Non-triggering lookup for an already materialized World-scoped submodule.
    template <typename TInterface>
        requires std::derived_from<TInterface, IGameplaySubmodule>
    [[nodiscard]] TInterface* TryGetSubmodule() noexcept
    {
        return SubmoduleHost.TryGet<TInterface>();
    }

    template <typename TInterface>
        requires std::derived_from<TInterface, IGameplaySubmodule>
    [[nodiscard]] const TInterface* TryGetSubmodule() const noexcept
    {
        return SubmoduleHost.TryGet<TInterface>();
    }

    [[nodiscard]] FGameplaySubmoduleHost&       GetSubmodules() noexcept { return SubmoduleHost; }
    [[nodiscard]] const FGameplaySubmoduleHost& GetSubmodules() const noexcept { return SubmoduleHost; }

    bool Initialize(const FGameplayFrameworkDesc& Desc = {},
        const FServiceRegistry& InServices = GetServiceRegistry())
    {
        if (Busy || SubmoduleHost.IsInitializing() || Registry) { return false; }
        FGuard Guard(Busy);
        try
        {
            if (ValidateOrder()) { return Rollback(); }
            WorldName = Desc.WorldName;
            Services = &InServices;
            RegistryFactory = Services->Acquire<IECSRegistryFactory>();
            Registry = RegistryFactory ? RegistryFactory->CreateRegistry(WorldName + ".ECS") : nullptr;
            if (!Registry) { return Rollback(); }
            Clock = {};
            Clock.FixedDeltaTime = FTraits::DefaultFixedDt;
            if (!Registry->SetSingleton(Clock)) { return Rollback(); }
            SubmoduleHost.BindContextBuilder([this]() noexcept { return BuildContext(); });
            for (auto& Entry : Features)
            {
                if (!AttachNow(Entry)) { return Rollback(); }
            }
            Result = EGameplayTickResult::Success;
            return true;
        }
        catch (...) { return Rollback(); }
    }

    void Shutdown() noexcept
    {
        if (Busy || SubmoduleHost.IsInitializing()) { return; }
        FGuard Guard(Busy);
        Rollback();
    }

    [[nodiscard]] bool IsInitialized() const noexcept { return Registry && Result != EGameplayTickResult::NotInitialized; }
    /// Driver-only. No callback on the stack and no deferred task access.
    [[nodiscard]] bool IsAtRest() const noexcept
    {
        return !Busy && !SubmoduleHost.IsInitializing() && !Pending && Result != EGameplayTickResult::Pending;
    }
    [[nodiscard]] IECSRegistry& GetRegistry() noexcept { return *Registry; }
    [[nodiscard]] const IECSRegistry& GetRegistry() const noexcept { return *Registry; }
    [[nodiscard]] const FSimulationClock& GetClock() const noexcept { return Clock; }
    [[nodiscard]] const FVec3d& GetOrigin() const noexcept { return Origin; }
    [[nodiscard]] EGameplayTickResult GetLastTickResult() const noexcept { return Result; }
    [[nodiscard]] const FGameplayTickProgress& GetTickProgress() const noexcept { return Progress; }
    // Synchronous domain handoff at a successful world barrier. A callback
    // may not advance, detach or destroy the world under another consumer.
    // This also admits the initial state at tick zero. Exceptions propagate.
    template<class TVisit>
    [[nodiscard]] bool WithCompletedTick(TVisit&& Visit)
    {
        if (!IsAtRest() || Result != EGameplayTickResult::Success || !Registry) return false;
        FGuard Guard(Busy);
        std::forward<TVisit>(Visit)(*Registry, std::as_const(Progress));
        return true;
    }
    [[nodiscard]] std::string_view GetFailedFeatureName() const noexcept { return FailedFeature; }

    /// Join a deferred tick without advancing time. Repeated calls are safe.
    [[nodiscard]] EGameplayTickResult FinishTick() noexcept
    {
        if (Busy || SubmoduleHost.IsInitializing()) { return EGameplayTickResult::FeatureFailed; }
        FGuard Guard(Busy);
        if (Result == EGameplayTickResult::Pending) { JoinPending(); }
        return Result;
    }

    EGameplayTickResult Tick(const FGameplayFrameParams& Params)
    {
        if (Busy || SubmoduleHost.IsInitializing()) { return EGameplayTickResult::FeatureFailed; }
        FGuard Guard(Busy);
        if (Result == EGameplayTickResult::Pending) { JoinPending(); }
        if (Result != EGameplayTickResult::Success) { return Result; }
        if (Progress.Tick == std::numeric_limits<std::uint64_t>::max())
        {
            return Result = EGameplayTickResult::InvalidTime;
        }
        ++Progress.Tick;
        Progress.FrameNumber = Params.FrameNumber;
        Progress.Phase = EGameplayPhase::Origin;
        Progress.CompletedCallbacks = 0;
        Pending = Params.Tasks;
        try
        {
            DriveFrame(Params);
        }
        catch (...) { Result = EGameplayTickResult::FeatureFailed; }
        if (Result == EGameplayTickResult::Success) { Result = EGameplayTickResult::Pending; }
        if (!Pending || Params.bWaitTasksAtFrameEnd || Result != EGameplayTickResult::Pending) { JoinPending(); }
        return Result;
    }

private:
    struct FGuard
    {
        bool& Flag;
        explicit FGuard(bool& Value) : Flag(Value) { Flag = true; }
        ~FGuard() { Flag = false; }
    };
    struct FEntry
    {
        IGameplayFeature* Feature;
        std::unique_ptr<IGameplayFeature> Owned;
        std::size_t Attached = 0;
    };

    const IGameplayFeature* InvalidOrder(const IGameplayFeature* Skip) const noexcept
    {
        // Validate only on composition changes. Strict precedence also excludes
        // cycles. No per-tick dependency graph, sorting or domain registrations.
        for (auto It = Features.begin(); It != Features.end(); ++It)
        {
            if (It->Feature == Skip) { continue; }
            for (const auto& Edge : It->Feature->GetOrderConstraints())
            {
                bool Found = false;
                for (auto Other = Features.begin(); Other != Features.end(); ++Other)
                {
                    if (Other->Feature == Skip || Other->Feature->GetName() != Edge.Name) { continue; }
                    if (Found || (Edge.Before ? Other <= It : Other >= It)) { return It->Feature; }
                    Found = true;
                }
                if (!Found) { return It->Feature; }
            }
            for (const auto& Req : It->Feature->GetPrerequisites())
            {
                if (!Req.Key) { return It->Feature; }
                const auto Provider = std::find_if(Features.begin(), Features.end(), [&](const FEntry& E)
                {
                    return E.Feature != Skip && E.Feature->GetExclusiveKey() == Req.Key;
                });
                if (Provider == Features.end() ? Req.Required : Provider >= It) { return It->Feature; }
            }
        }
        return nullptr;
    }

    bool AttachNow(FEntry& Entry)
    {
        if (!Entry.Feature->OnAttach(BuildContext())) { return false; }
        Entry.Attached = ++LastAttachment;
        return true;
    }

    bool Attach(IGameplayFeature* Raw, std::unique_ptr<IGameplayFeature> Owned)
    {
        if (!Raw || Busy || SubmoduleHost.IsInitializing()) { return false; }
        FGuard Guard(Busy);
        if (Registry && (!JoinPending() || Result != EGameplayTickResult::Success)) { return false; }
        const auto* Key = Raw->GetExclusiveKey();
        for (const auto& Entry : Features)
        {
            if (Entry.Feature == Raw || (Key && Entry.Feature->GetExclusiveKey() == Key)) { return false; }
        }
        FEntry Entry{Raw, std::move(Owned)};
        if (Features.size() == Features.capacity()) { Features.reserve(Features.size() * 2 + 1); }
        auto At = std::upper_bound(Features.begin(), Features.end(), Raw->GetOrder(),
            [](std::int32_t Order, const FEntry& E) { return Order < E.Feature->GetOrder(); });
        At = Features.insert(At, std::move(Entry));
        if (Registry)
        {
            try
            {
                if (ValidateOrder() || !AttachNow(*At)) { Features.erase(At); return false; }
            }
            catch (...) { Features.erase(At); return false; }
        }
        return true;
    }

    bool JoinPending() noexcept
    {
        auto* Tasks = Pending;
        try { if (Tasks) { Tasks->Wait(); } }
        catch (...)
        {
            // A failed wait is not evidence that workers released their captures.
            ReportFatal("Gameplay cannot verify task completion before releasing world state");
        }
        Pending = nullptr;
        const auto* Failed = Tasks ? TaskError.exchange(nullptr, std::memory_order_acquire) : nullptr;
        if (Result != EGameplayTickResult::Success && Result != EGameplayTickResult::Pending) { return false; }
        if (Failed) { return Reject(*Failed, EGameplayTickResult::TaskFailed); }
        if (Result == EGameplayTickResult::Pending)
        {
            Result = EGameplayTickResult::Success;
            Progress.CompletedTick = Progress.Tick;
            Progress.Phase = EGameplayPhase::Complete;
        }
        return true;
    }

    bool Rollback() noexcept
    {
        JoinPending();
        // Late registration can insert a feature earlier in execution order. Detach by
        // actual attachment order, while resources and earlier features are still valid.
        std::sort(Features.begin(), Features.end(),
            [](const FEntry& A, const FEntry& B) { return A.Attached > B.Attached; });
        const auto Context = BuildContext();
        for (auto& Entry : Features)
        {
            if (Entry.Attached) { Entry.Feature->OnDetach(Context); Entry.Attached = 0; }
        }
        Features.clear();
        SubmoduleHost.ShutdownMaterialized(Context);
        if (Registry && RegistryFactory && !RegistryFactory->DestroyRegistry(Registry))
        {
            ReportError("ECS failed to release a world registry");
        }
        Registry = nullptr;
        RegistryFactory.Reset();
        Services = nullptr;
        LastAttachment = 0;
        Progress = {};
        PendingError = ElapsedError = 0;
        TaskError.store(nullptr, std::memory_order_relaxed);
        Clock = {};
        Origin = {};
        FailedFeature.clear();
        Result = EGameplayTickResult::NotInitialized;
        return false;
    }

    FGameplayContext BuildContext() const noexcept
    {
        FGameplayContext Ctx{};
        Ctx.Dimension = Dimension;
        Ctx.Registry = Registry;
        Ctx.Services = Services;
        Ctx.Submodules = const_cast<FGameplaySubmoduleHost*>(&SubmoduleHost);
        Ctx.WorldName = WorldName;
        Ctx.FixedDeltaTime = Clock.FixedDeltaTime;
        Ctx.Origin = Origin;
        return Ctx;
    }

    bool Reject(const IGameplayFeature& Feature, EGameplayTickResult Error) noexcept
    {
        Result = Error;
        try { FailedFeature = Feature.GetName(); }
        catch (...) { FailedFeature.clear(); }
        return false;
    }

    bool Execute(void (IGameplayFeature::*Method)(const FGameplayTickContext&),
        FGameplayTickContext& Ctx, EGameplayTickResult Failure)
    {
        Progress.CompletedCallbacks = 0;
        for (auto& Entry : Features)
        {
            Ctx.Feature = Entry.Feature;
            try { (Entry.Feature->*Method)(Ctx); }
            catch (...) { return Reject(*Entry.Feature, Failure); }
            if (Ctx.HasFailed())
            {
                if (const auto* Source = TaskError.load(std::memory_order_acquire))
                {
                    return Reject(*Source, EGameplayTickResult::TaskFailed);
                }
                return Reject(*Entry.Feature, Failure);
            }
            ++Progress.CompletedCallbacks;
        }
        return true;
    }

    // Compensate both additions and repayments. Repeatedly subtracting 1/60
    // from 10 seconds otherwise leaves a debt just below the 600th step.
    void AccumulateFixedTime(double Delta) noexcept
    {
        const double Adjusted = Delta - PendingError;
        const double Next = Clock.PendingFixedTime + Adjusted;
        PendingError = (Next - Clock.PendingFixedTime) - Adjusted;
        Clock.PendingFixedTime = Next;
        if (Next <= 0) { Clock.PendingFixedTime = 0; PendingError = 0; }
    }

    void DriveFrame(const FGameplayFrameParams& Params)
    {
        const double Dt = std::isfinite(Params.DeltaTime) && Params.DeltaTime >= 0 ? Params.DeltaTime : 0;
        const double Adjusted = Dt > 0 ? Dt - ElapsedError : 0;
        const double NextElapsed = Clock.ElapsedTime + Adjusted;
        if (!std::isfinite(NextElapsed))
        {
            Result = EGameplayTickResult::InvalidTime;
            return;
        }
        FGameplayOriginUpdate Update{Origin};
        bool HasOrigin = false;
        bool Fixed = FTraits::bUseFixedStep;
        for (auto& Entry : Features)
        {
            Fixed |= Entry.Feature->RequiresFixedStep();
            bool Proposed = false;
            try { Proposed = Entry.Feature->ResolveOrigin(Params.FocusWorldPos, Update); }
            catch (...) { Reject(*Entry.Feature, EGameplayTickResult::OriginShiftFailed); return; }
            if (Proposed)
            {
                if (HasOrigin) { Reject(*Entry.Feature, EGameplayTickResult::OriginShiftFailed); return; }
                HasOrigin = true;
            }
        }
        FGameplayTickContext Ctx{};
        Ctx.TaskError = &TaskError;
        Ctx.OriginRebaseDelta = Update.Position - Origin;
        Ctx.bOriginRebased = Update.bChanged || Update.Position != Origin;
        Ctx.bRebaseOverflowed = Update.bOverflowed;
        if (Ctx.bOriginRebased)
        {
            for (auto& Entry : Features)
            {
                bool Shifted = false;
                try { Shifted = Entry.Feature->OnOriginShift(Ctx.OriginRebaseDelta); }
                catch (...) { Reject(*Entry.Feature, EGameplayTickResult::OriginShiftFailed); return; }
                if (!Shifted)
                {
                    Reject(*Entry.Feature, EGameplayTickResult::OriginShiftFailed);
                    return;
                }
                ++Progress.CompletedCallbacks;
            }
            Origin = Update.Position;
        }

        static_cast<FGameplayContext&>(Ctx) = BuildContext();
        Progress.Phase = EGameplayPhase::BeginFrame;
        Progress.CompletedCallbacks = 0;
        Clock.FrameNumber = Params.FrameNumber;
        Clock.DeltaTime = Dt;
        if (Dt > 0) { ElapsedError = (NextElapsed - Clock.ElapsedTime) - Adjusted; }
        Clock.ElapsedTime = NextElapsed;
        Clock.FixedStepCount = 0;
        if (Fixed && Dt > 0) { AccumulateFixedTime(Dt); }
        Ctx.Clock = &Clock;
        Ctx.Tasks = Params.Tasks;
        Ctx.UserFrameData = Params.UserFrameData;
        Ctx.StepDeltaTime = Dt;
        Registry->BeginFrame(Params.FrameNumber);
        if (!Registry->SetSingleton(Clock)) { Result = EGameplayTickResult::FeatureFailed; return; }
        if (!Execute(&IGameplayFeature::OnBeginFrame, Ctx, EGameplayTickResult::FeatureFailed)) { return; }

        if (Fixed)
        {
            // Join before mutating the shared clock. Tolerance scales with the
            // configured step so even very small time steps cannot run at rest.
            const double Threshold = Clock.FixedDeltaTime * (1.0 - 1e-12);
            if (Clock.PendingFixedTime >= Threshold)
            {
                if (!JoinPending()) { return; }
                Pending = Params.Tasks;
            }
            constexpr std::uint32_t MaxSteps = 8;
            while (Clock.PendingFixedTime >= Threshold && Clock.FixedStepCount < MaxSteps)
            {
                Progress.Phase = EGameplayPhase::FixedStep;
                Progress.CompletedCallbacks = 0;
                const double Remaining = Clock.PendingFixedTime - Clock.FixedDeltaTime;
                if (!std::isfinite(Remaining) || Remaining >= Clock.PendingFixedTime
                    || Clock.CompletedFixedSteps == std::numeric_limits<std::uint64_t>::max())
                {
                    Result = EGameplayTickResult::InvalidTime;
                    return;
                }
                Ctx.SubStepIndex = Clock.FixedStepCount;
                Ctx.StepDeltaTime = Clock.FixedDeltaTime;
                if (!Execute(&IGameplayFeature::OnFixedTick, Ctx, EGameplayTickResult::FixedStepFailed)) { return; }
                if (!JoinPending()) { return; }
                Pending = Params.Tasks;
                ++Clock.FixedStepCount;
                ++Clock.CompletedFixedSteps;
                AccumulateFixedTime(-Clock.FixedDeltaTime);
                if (!Registry->SetSingleton(Clock)) { Result = EGameplayTickResult::FixedStepFailed; return; }
            }
        }
        Ctx.SubStepIndex = 0;
        Ctx.StepDeltaTime = Dt;
        Progress.Phase = EGameplayPhase::Update;
        Execute(&IGameplayFeature::OnTick, Ctx, EGameplayTickResult::FeatureFailed);
    }

    std::vector<FEntry> Features;
    FGameplaySubmoduleHost SubmoduleHost;
    TServiceLease<IECSRegistryFactory> RegistryFactory;
    IECSRegistry* Registry = nullptr;
    const FServiceRegistry* Services = nullptr;
    FTaskSystem* Pending = nullptr;
    FSimulationClock Clock{};
    FVec3d Origin{};
    std::string WorldName;
    std::string FailedFeature;
    std::size_t LastAttachment = 0;
    FGameplayTickProgress Progress{};
    double PendingError = 0;
    double ElapsedError = 0;
    std::atomic<const IGameplayFeature*> TaskError{nullptr};
    EGameplayTickResult Result = EGameplayTickResult::NotInitialized;
    bool Busy = false;
};

template <ESpaceDimType Dim>
using TGameplayWorld = TGameplayFramework<TComposeGameplayPolicy<GameplayPolicyMixins::TSpace<Dim>>>;

} // namespace Maho
