// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <Core/Module/ServiceRegistry.h>
#include <ECS/IECS.h>
#include <GameplayFramework/GameplaySubmoduleHost.h>
#include <GameplayFramework/SimulationClock.h>
#include <Math/SpaceTraits.h>
#include <Runtime/Async/TaskSystem.h>

#include <cstdint>
#include <string_view>

namespace Maho
{

// The driver binds these views to a single world. Services are acquired through its own
// registry. Feature instances retain leases for their entire use, including teardown.
struct FGameplayContext
{
    ESpaceDimType Dimension = ESpaceDimType::Space3D;
    IECSRegistry* Registry = nullptr;
    const FServiceRegistry* Services = nullptr;
    FGameplaySubmoduleHost* Submodules = nullptr;
    std::string_view WorldName;
    double FixedDeltaTime = 0;
    FVec3d Origin{};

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

// A single producer may propose a new absolute origin. Every consumer sees the same delta
// before simulation, even if several edits occurred between ticks.
struct FGameplayOriginUpdate
{
    FVec3d Position{};
    bool bChanged = false;
    bool bOverflowed = false;
};

struct FGameplayTickContext : FGameplayContext
{
    const FSimulationClock* Clock = nullptr;
    FTaskSystem* Tasks = nullptr;
    void* UserFrameData = nullptr;
    double StepDeltaTime = 0;
    std::uint32_t SubStepIndex = 0;
    bool bOriginRebased = false;
    bool bRebaseOverflowed = false;
    FVec3d OriginRebaseDelta{};

    // Synchronous driver callbacks can fail a frame without throwing across module boundaries.
    void Fail() const noexcept { bFailed = true; }
    [[nodiscard]] bool HasFailed() const noexcept { return bFailed; }

    // A synchronous ECS system must join preceding conflicting jobs before dereferencing
    // columns. Later jobs cannot be submitted by the driver until this callback returns.
    template <CComponent... Ts>
    [[nodiscard]] bool Synchronize() const
    {
        static_assert(sizeof...(Ts) > 0);
        if (!Registry) { return false; }
        if (!Tasks || !Tasks->LedgerTrackedSlots()) { return true; }
        std::uint8_t* Tokens[] = { Registry->GetComponentLedgerToken<Ts>()... };
        for (auto* Token : Tokens) { if (!Token) { return false; } }
        const auto Fence = Tasks->AddTask("Gameplay.ECS", [&](FTaskBuilder& Builder)
        {
            for (auto* Token : Tokens) { (void)Builder.Write(*Token); }
            return [] {};
        });
        if (!Fence.IsValid()) { return false; }
        Tasks->Wait(Fence);
        return true;
    }

private:
    mutable bool bFailed = false;
};

/// Driver-only. OnAttach must release partial state on failure. OnDetach runs once for
/// each successful attachment, in reverse attachment order, with the registry still alive.
/// Feature and external instance lifetimes must cover every task that captures them.
class IGameplayFeature
{
public:
    virtual ~IGameplayFeature() = default;
    [[nodiscard]] virtual std::string_view GetName() const noexcept = 0;
    [[nodiscard]] virtual const void* GetExclusiveKey() const noexcept { return nullptr; }
    [[nodiscard]] virtual std::int32_t GetOrder() const noexcept { return 0; }
    [[nodiscard]] virtual bool RequiresFixedStep() const noexcept { return false; }
    virtual bool OnAttach(const FGameplayContext&) { return true; }
    virtual bool ResolveOrigin(const FVec3d&, FGameplayOriginUpdate&) { return false; }
    virtual bool OnOriginShift(const FVec3d&) { return true; }
    virtual void OnBeginFrame(const FGameplayTickContext&) {}
    virtual void OnFixedTick(const FGameplayTickContext&) {}
    virtual void OnTick(const FGameplayTickContext&) {}
    virtual void OnDetach(const FGameplayContext&) noexcept {}
};

} // namespace Maho
