// Copyright (c) 2026 Maho Engine contributors.
/// @file
/// @brief Pluggable Gameplay feature contract (`IGameplayFeature`) for `TGameplayFramework`.
///
/// Architectural Model:
///   - Mirrors `IRenderFeature` in `Plugins/Graphics/RenderFramework` so Gameplay and Graphics
///     share one symmetric, stage-free, DAG-driven extension model:
///       * Graphics features declare passes on `FRDGBuilder` (RDG auto-schedules GPU DAG + barriers).
///       * Gameplay features submit parallel work onto `FTaskSystem` (whose `FMemoryAccessLedger`
///         auto-derives RAW / WAW / WAR dependencies across ECS components and CPU resources).
///   - Zero hard-coded `EGameplayStage` enum and zero engine-owned ECS components.
///   - `GetOrder()` establishes deterministic submission order across features (resolving ties when
///     two features write the same data); independent features automatically run in parallel across
///     worker threads when submitted to `Ctx.Tasks`.
///   - Strict reverse-order teardown: `Shutdown()` invokes `OnDetach()` in reverse attach order
///     before destroying mechanism instances or releasing `TServiceLease`s (R0-3 / R1-10).
#pragma once

#include <AI/IAI.h>
#include <Animation/IAnimation.h>
#include <ECS/IECS.h>
#include <GameplayFramework/GameplaySubmoduleHost.h>
#include <Navigation/INavigation.h>
#include <Physics/IPhysics.h>
#include <Runtime/Async/TaskSystem.h>
#include <SpatialAccel/ISpatialAccel.h>
#include <SpatialLease/ISpatialLease.h>
#include <WorldPartition/IWorldPartition.h>
#include <WorldTypes/WorldTypes.h>

#include <cstdint>
#include <string_view>

namespace Maho
{

class FPartitionStreamingBridge;

/// @brief Non-owning view of enabled World mechanisms passed to `IGameplayFeature::OnAttach` / `OnDetach`
///        and `IGameplaySubmodule::OnInit` / `OnShutdown`.
struct FGameplayContext
{
    IECSRegistry*              Registry        = nullptr;
    ISpatialIndex*             SpatialIndex    = nullptr;
    IWorldPartitionSession*    Partition       = nullptr;
    FPartitionStreamingBridge* StreamingBridge = nullptr;
    ISpatialLeaseSession*      LeaseSession    = nullptr;
    IPhysicsWorld*             Physics         = nullptr;
    INavWorld*                 Navigation      = nullptr;
    IAIWorld*                  AI              = nullptr;
    IAnimationWorld*           Animation       = nullptr;
    FWorldOriginTracker*       OriginTracker   = nullptr;
    FGameplaySubmoduleHost*    Submodules      = nullptr;

    /// @brief Convenience shortcut: lazily materializes and returns a registered World-scoped submodule.
    template <typename TInterface>
        requires std::derived_from<TInterface, IGameplaySubmodule>
    [[nodiscard]] TInterface* Require() const
    {
        return (Submodules != nullptr) ? Submodules->Require<TInterface>() : nullptr;
    }

    /// @brief Convenience shortcut: non-triggering lookup for an already materialized submodule.
    template <typename TInterface>
        requires std::derived_from<TInterface, IGameplaySubmodule>
    [[nodiscard]] TInterface* TryGet() const noexcept
    {
        return (Submodules != nullptr) ? Submodules->TryGet<TInterface>() : nullptr;
    }
};

/// @brief Per-frame / per-fixed-step execution context passed to `IGameplayFeature::OnFixedTick` / `OnTick`.
struct FGameplayTickContext
{
    const FSimulationClock*    Clock             = nullptr;
    IECSRegistry*              Registry          = nullptr;
    ISpatialIndex*             SpatialIndex      = nullptr;
    IWorldPartitionSession*    Partition         = nullptr;
    FPartitionStreamingBridge* StreamingBridge   = nullptr;
    ISpatialLeaseSession*      LeaseSession      = nullptr;
    IPhysicsWorld*             Physics           = nullptr;
    INavWorld*                 Navigation        = nullptr;
    IAIWorld*                  AI                = nullptr;
    IAnimationWorld*           Animation         = nullptr;
    FWorldOriginTracker*       OriginTracker     = nullptr;
    FGameplaySubmoduleHost*    Submodules        = nullptr;
    FTaskSystem*               Tasks             = nullptr;
    void*                      UserFrameData     = nullptr;
    double                     StepDeltaTime     = 0.0; ///< `Clock->FixedDeltaTime` in `OnFixedTick`, `Clock->DeltaTime` in `OnTick`
    std::uint32_t              SubStepIndex      = 0;   ///< 0-based substep index during `OnFixedTick`
    bool                       bOriginRebased    = false;
    bool                       bRebaseOverflowed = false;
    FVec3d                     OriginRebaseDelta{};

    /// @brief Convenience shortcut: lazily materializes and returns a registered World-scoped submodule.
    template <typename TInterface>
        requires std::derived_from<TInterface, IGameplaySubmodule>
    [[nodiscard]] TInterface* Require() const
    {
        return (Submodules != nullptr) ? Submodules->Require<TInterface>() : nullptr;
    }

    /// @brief Convenience shortcut: non-triggering lookup for an already materialized submodule.
    template <typename TInterface>
        requires std::derived_from<TInterface, IGameplaySubmodule>
    [[nodiscard]] TInterface* TryGet() const noexcept
    {
        return (Submodules != nullptr) ? Submodules->TryGet<TInterface>() : nullptr;
    }
};

/// @brief Sole pluggable extension contract for `TGameplayFramework<Dim, GameType, TTraits>`.
///
/// Project systems implement `IGameplayFeature` and register via `AddFeature<T>(...)` or
/// `AttachExternalFeature(...)`. Features may execute synchronously or schedule parallel work on
/// `Ctx.Tasks` (e.g. `Ctx.Registry->Query().ScheduleParallel(*Ctx.Tasks, ...)` or
/// `Ctx.Tasks->AddTask(...)`) so `FMemoryAccessLedger` derives the exact CPU DAG automatically.
class IGameplayFeature
{
public:
    virtual ~IGameplayFeature() = default;

    /// @brief Diagnostic / tracing name for this feature.
    [[nodiscard]] virtual std::string_view GetName() const noexcept = 0;

    /// @brief Deterministic submission order (ascending; ties preserve registration order).
    ///        Controls declaration order onto `FTaskSystem` (and thus precedence between conflicting
    ///        writers); non-conflicting tasks still execute concurrently across workers.
    [[nodiscard]] virtual std::int32_t GetOrder() const noexcept { return 0; }

    /// @brief Called once when the framework initializes (or immediately if attached after `Initialize()`).
    ///        Return `false` to abort attachment / initialization and trigger clean rollback.
    virtual bool OnAttach(const FGameplayContext& Context)
    {
        (void)Context;
        return true;
    }

    /// @brief Called zero or more times per frame inside the deterministic fixed-step accumulator loop
    ///        (only when `TTraits::bUseFixedStep || TTraits::bUsePhysics`).
    virtual void OnFixedTick(const FGameplayTickContext& Context)
    {
        (void)Context;
    }

    /// @brief Called once per frame after fixed steps and enabled engine sub-worlds (AI / Nav / Anim).
    ///        Submit `FTaskSystem` work here to let `FMemoryAccessLedger` schedule the frame DAG.
    virtual void OnTick(const FGameplayTickContext& Context)
    {
        (void)Context;
    }

    /// @brief Called during `Shutdown()` (or `DetachExternalFeature()`) in exact reverse attach order,
    ///        while all mechanism services & leases are still live and safe to access.
    virtual void OnDetach(const FGameplayContext& Context) noexcept
    {
        (void)Context;
    }
};

} // namespace Maho
