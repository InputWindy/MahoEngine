// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <Core/Diagnostics/Fatal.h>
#include <GameplayFramework/IGameplayFeature.h>
#include <ECS/IECSRegistryFactory.h>
#include <algorithm>
#include <cmath>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace Maho
{

// Domain choices belong to the project's feature list.
template <ESpaceDimType Dim>
struct TGameplayTraits
{
    static constexpr ESpaceDimType Dimension = Dim;
    static constexpr bool bUseFixedStep = false;
    static constexpr double DefaultFixedDt = 1.0 / 60.0;
};

struct FGameplayFrameworkDesc
{
    std::string WorldName = "World";
};

enum class EGameplayTickResult : std::uint8_t
{
    Success,
    NotInitialized,
    OriginShiftFailed,
    FixedStepFailed,
    FeatureFailed,
    TaskFailed
};

struct FGameplayFrameParams
{
    std::uint64_t FrameNumber = 1;
    double DeltaTime = 1.0 / 60.0;
    FVec3d FocusWorldPos{};
    FTaskSystem* Tasks = nullptr;
    void* UserFrameData = nullptr;
    // If false, the caller keeps Tasks alive until the next join or Shutdown, and
    // must finish outstanding accesses before any structural edits, including lazy module creation.
    bool bWaitTasksAtFrameEnd = true;
};

/// Single-driver world. The registry outlives every feature. The service registry and
/// externally attached features must outlive the binding. Failed ticks latch until shutdown.
template <ESpaceDimType Dim, typename TTraits = TGameplayTraits<Dim>>
class TGameplayFramework
{
public:
    using FTraits = TTraits;
    using FSpace = TSpaceTraits<Dim>;
    using FTransformT = typename FSpace::FTransform;
    static_assert(FTraits::Dimension == Dim && FTraits::DefaultFixedDt > 0.0);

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
                JoinPending();
                Feature->OnDetach(BuildContext());
            }
            Features.erase(It);
            return true;
        }
        return false;
    }

    [[nodiscard]] std::size_t GetFeatureCount() const noexcept { return Features.size(); }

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
    [[nodiscard]] IECSRegistry& GetRegistry() noexcept { return *Registry; }
    [[nodiscard]] const IECSRegistry& GetRegistry() const noexcept { return *Registry; }
    [[nodiscard]] const FSimulationClock& GetClock() const noexcept { return Clock; }
    [[nodiscard]] const FVec3d& GetOrigin() const noexcept { return Origin; }
    [[nodiscard]] EGameplayTickResult GetLastTickResult() const noexcept { return Result; }
    [[nodiscard]] std::string_view GetFailedFeatureName() const noexcept { return FailedFeature; }

    EGameplayTickResult Tick(const FGameplayFrameParams& Params)
    {
        if (Result != EGameplayTickResult::Success) { return Result; }
        if (Busy || SubmoduleHost.IsInitializing()) { return EGameplayTickResult::FeatureFailed; }
        FGuard Guard(Busy);
        if (!JoinPending()) { return Result; }
        Pending = Params.Tasks;
        try
        {
            DriveFrame(Params);
        }
        catch (...) { Result = EGameplayTickResult::FeatureFailed; }
        if (Params.bWaitTasksAtFrameEnd || Result != EGameplayTickResult::Success) { JoinPending(); }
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

    bool AttachNow(FEntry& Entry)
    {
        if (!Entry.Feature->OnAttach(BuildContext())) { return false; }
        Entry.Attached = ++LastAttachment;
        return true;
    }

    bool Attach(IGameplayFeature* Raw, std::unique_ptr<IGameplayFeature> Owned)
    {
        if (!Raw || Busy || SubmoduleHost.IsInitializing() || (Registry && Result != EGameplayTickResult::Success)) { return false; }
        FGuard Guard(Busy);
        const auto* Key = Raw->GetExclusiveKey();
        for (const auto& Entry : Features)
        {
            if (Entry.Feature == Raw || (Key && Entry.Feature->GetExclusiveKey() == Key)) { return false; }
        }
        if (!JoinPending()) { return false; }
        FEntry Entry{Raw, std::move(Owned)};
        if (Features.size() == Features.capacity()) { Features.reserve(Features.size() * 2 + 1); }
        if (Registry && !AttachNow(Entry)) { return false; }
        auto At = std::upper_bound(Features.begin(), Features.end(), Raw->GetOrder(),
            [](std::int32_t Order, const FEntry& E) { return Order < E.Feature->GetOrder(); });
        Features.insert(At, std::move(Entry));
        return true;
    }

    bool JoinPending() noexcept
    {
        auto* Tasks = std::exchange(Pending, nullptr);
        if (!Tasks) { return true; }
        try { Tasks->Wait(); return true; }
        catch (...)
        {
            if (Result == EGameplayTickResult::Success) { Result = EGameplayTickResult::TaskFailed; }
            return false;
        }
    }

    bool Rollback() noexcept
    {
        JoinPending();
        // Late registration can insert a feature earlier in execution order. Detach by
        // actual attachment order, while resources and earlier features are still valid.
        std::sort(Features.begin(), Features.end(),
            [](const FEntry& A, const FEntry& B) { return A.Attached > B.Attached; });
        const auto Context = BuildContext();
        for (const auto& Entry : Features)
        {
            if (Entry.Attached) { Entry.Feature->OnDetach(Context); }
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
        FixedAccumulator = 0.0;
        Clock = {};
        Origin = {};
        FailedFeature.clear();
        Result = EGameplayTickResult::NotInitialized;
        return false;
    }

    FGameplayContext BuildContext() const noexcept
    {
        FGameplayContext Ctx{};
        Ctx.Dimension = Dim;
        Ctx.Registry = Registry;
        Ctx.Services = Services;
        Ctx.Submodules = const_cast<FGameplaySubmoduleHost*>(&SubmoduleHost);
        Ctx.WorldName = WorldName;
        Ctx.FixedDeltaTime = Clock.FixedDeltaTime;
        Ctx.Origin = Origin;
        return Ctx;
    }

    bool Reject(IGameplayFeature& Feature, EGameplayTickResult Error)
    {
        Result = Error;
        FailedFeature = Feature.GetName();
        return false;
    }

    bool Execute(void (IGameplayFeature::*Method)(const FGameplayTickContext&),
        const FGameplayTickContext& Ctx, EGameplayTickResult Failure)
    {
        for (auto& Entry : Features)
        {
            try { (Entry.Feature->*Method)(Ctx); }
            catch (...) { return Reject(*Entry.Feature, Failure); }
            if (Ctx.HasFailed()) { return Reject(*Entry.Feature, Failure); }
        }
        return true;
    }

    void DriveFrame(const FGameplayFrameParams& Params)
    {
        FGameplayOriginUpdate Update{Origin};
        bool HasOrigin = false;
        bool Fixed = FTraits::bUseFixedStep;
        for (auto& Entry : Features)
        {
            Fixed |= Entry.Feature->RequiresFixedStep();
            if (Entry.Feature->ResolveOrigin(Params.FocusWorldPos, Update))
            {
                if (HasOrigin) { Reject(*Entry.Feature, EGameplayTickResult::OriginShiftFailed); return; }
                HasOrigin = true;
            }
        }
        FGameplayTickContext Ctx{};
        Ctx.OriginRebaseDelta = Update.Position - Origin;
        Ctx.bOriginRebased = Update.bChanged || Update.Position != Origin;
        Ctx.bRebaseOverflowed = Update.bOverflowed;
        if (Ctx.bOriginRebased)
        {
            for (auto& Entry : Features)
            {
                if (!Entry.Feature->OnOriginShift(Ctx.OriginRebaseDelta))
                {
                    Reject(*Entry.Feature, EGameplayTickResult::OriginShiftFailed);
                    return;
                }
            }
            Origin = Update.Position;
        }

        static_cast<FGameplayContext&>(Ctx) = BuildContext();
        const auto Previous = Clock;
        const double Dt = std::isfinite(Params.DeltaTime) && Params.DeltaTime >= 0 ? Params.DeltaTime : 0;
        Clock.FrameNumber = Params.FrameNumber;
        Clock.DeltaTime = Dt;
        Clock.ElapsedTime += Dt;
        Clock.FixedStepCount = 0;
        Ctx.Clock = &Clock;
        Ctx.Tasks = Params.Tasks;
        Ctx.UserFrameData = Params.UserFrameData;
        Ctx.StepDeltaTime = Dt;
        Registry->BeginFrame(Params.FrameNumber);
        if (!Registry->SetSingleton(Clock)) { Result = EGameplayTickResult::FeatureFailed; return; }
        if (!Execute(&IGameplayFeature::OnBeginFrame, Ctx, EGameplayTickResult::FeatureFailed)) { return; }

        if (Fixed)
        {
            // Fixed steps mutate the clock shared by all jobs from OnBeginFrame.
            if (FixedAccumulator + Dt + 1e-9 >= Clock.FixedDeltaTime)
            {
                if (!JoinPending()) { return; }
                Pending = Params.Tasks;
            }
            FixedAccumulator += Dt;
            constexpr std::uint32_t MaxSteps = 8;
            while (FixedAccumulator + 1e-9 >= Clock.FixedDeltaTime && Clock.FixedStepCount < MaxSteps)
            {
                Ctx.SubStepIndex = Clock.FixedStepCount++;
                Ctx.StepDeltaTime = Clock.FixedDeltaTime;
                if (!Registry->SetSingleton(Clock)
                    || !Execute(&IGameplayFeature::OnFixedTick, Ctx, EGameplayTickResult::FixedStepFailed))
                {
                    if (Result == EGameplayTickResult::Success) { Result = EGameplayTickResult::FixedStepFailed; }
                    JoinPending();
                    if (Ctx.SubStepIndex == 0) { Clock = Previous; }
                    else { --Clock.FixedStepCount; }
                    (void)Registry->SetSingleton(Clock);
                    return;
                }
                FixedAccumulator -= Clock.FixedDeltaTime;
                if (!JoinPending()) { return; }
                Pending = Params.Tasks;
            }
        }
        Ctx.SubStepIndex = 0;
        Ctx.StepDeltaTime = Dt;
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
    double FixedAccumulator = 0;
    EGameplayTickResult Result = EGameplayTickResult::NotInitialized;
    bool Busy = false;
};

} // namespace Maho
