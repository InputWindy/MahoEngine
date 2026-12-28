// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <Core/Module/ServiceRegistry.h>
#include <ECS/IECS.h>
#include <GameplayFramework/GameplaySubmoduleHost.h>
#include <GameplayFramework/SimulationClock.h>
#include <Math/SpaceTraits.h>
#include <Runtime/Async/TaskSystem.h>

#include <atomic>
#include <array>
#include <concepts>
#include <cstdint>
#include <stdexcept>
#include <span>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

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

class IGameplayFeature;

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

    // Wrap a fallible bool-returning task *body* on this world's Tasks. The
    // driver consumes failures at its next join. Do not capture the context or
    // retain the wrapper beyond that join. Raw task exceptions are diagnostics
    // in Runtime and cannot convey a gameplay result through Wait().
    template <typename Fn> requires std::same_as<std::invoke_result_t<Fn&>, bool>
    [[nodiscard]] auto CheckedTask(Fn Work) const
    {
        if (!Tasks || !TaskError || !Feature) { throw std::logic_error("CheckedTask requires a world task context"); }
        return [Work = std::move(Work), Sink = TaskError, Owner = Feature]() mutable noexcept
        {
            if (Sink->load(std::memory_order_acquire)) { return; }
            try { if (Work()) { return; } }
            catch (...) {}
            const IGameplayFeature* Empty = nullptr;
            Sink->compare_exchange_strong(Empty, Owner, std::memory_order_release, std::memory_order_relaxed);
        };
    }

    // Use only for structural changes that may invalidate any ECS column.
    [[nodiscard]] bool SynchronizeAll() const
    {
        if (Tasks) { Tasks->Wait(); }
        return CheckProducer();
    }

    // A synchronous ECS system must join preceding conflicting jobs before dereferencing
    // columns. Later jobs cannot be submitted by the driver until this callback returns.
    template <CComponent... Ts>
    [[nodiscard]] bool Synchronize() const
    {
        static_assert(sizeof...(Ts) > 0);
        const void* Types[] = { TypeToken<Ts>()... };
        return SynchronizeColumns(Types);
    }

    /// Same ledger for statically and dynamically described non-structural access.
    [[nodiscard]] bool SynchronizeColumns(std::span<const void* const> Types) const
    {
        if (!Registry) { return false; }
        if (Types.empty() || !Tasks || !Tasks->LedgerTrackedSlots()) { return CheckProducer(); }
        std::array<std::uint8_t*,KMaxArchetypeComponents> Local;
        std::vector<std::uint8_t*> Extra;
        if (Types.size() > Local.size()) { Extra.resize(Types.size()); }
        auto* Tokens = Extra.empty() ? Local.data() : Extra.data();
        for (std::size_t I=0; I<Types.size(); ++I)
        {
            if (!Types[I]) { return false; }
            Tokens[I] = Registry->GetOrCreateComponentLedgerTokenRaw(Types[I]);
            if (!Tokens[I]) { return false; }
        }
        const auto Fence = Tasks->AddTask("Gameplay.ECS", [&](FTaskBuilder& Builder)
        {
            for (std::size_t I=0; I<Types.size(); ++I) { (void)Builder.Write(*Tokens[I]); }
            return [] {};
        });
        if (!Fence.IsValid()) { return false; }
        Tasks->Wait(Fence);
        return CheckProducer();
    }

private:
    template <ESpaceDimType, typename> friend class TGameplayFramework;
    bool CheckProducer() const noexcept
    {
        if (TaskError && TaskError->load(std::memory_order_acquire)) { Fail(); }
        return !HasFailed();
    }
    std::atomic<const IGameplayFeature*>* TaskError = nullptr;
    const IGameplayFeature* Feature = nullptr;
    mutable bool bFailed = false;
};

/// Same-phase execution, identified by the producer's exclusive key. Required
/// providers must remain attached. Optional ones may be replaced by project data.
struct FGameplayPrerequisite
{
    const void* Key;
    bool Required = true;
};

/// An explicit relative constraint for a provider known only by its logical name.
/// Resolution requires a unique match, checked at composition changes only.
struct FGameplayOrderConstraint
{
    std::string_view Name;
    bool Before = false;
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
    // Order, keys and prerequisite arrays are immutable for the registration.
    [[nodiscard]] virtual std::span<const FGameplayPrerequisite> GetPrerequisites() const noexcept { return {}; }
    [[nodiscard]] virtual std::span<const FGameplayOrderConstraint> GetOrderConstraints() const noexcept { return {}; }
    // Explicit opt-in. A fresh world must reproduce the feature from the
    // project's initial values and ordered inputs without external effects.
    [[nodiscard]] virtual bool SupportsReplay() const noexcept { return false; }
    [[nodiscard]] virtual bool RequiresFixedStep() const noexcept { return false; }
    virtual bool OnAttach(const FGameplayContext&) { return true; }
    virtual bool ResolveOrigin(const FVec3d&, FGameplayOriginUpdate&) { return false; }
    virtual bool OnOriginShift(const FVec3d&) { return true; }
    virtual void OnBeginFrame(const FGameplayTickContext&) {}
    virtual void OnFixedTick(const FGameplayTickContext&) {}
    virtual void OnTick(const FGameplayTickContext&) {}
    // A live external detach may leave world-owned state behind. This veto
    // never applies to shutdown or rollback, which discard the whole world.
    [[nodiscard]] virtual bool CanDetachExternal() const noexcept { return true; }
    virtual void OnDetach(const FGameplayContext&) noexcept {}
};

} // namespace Maho
