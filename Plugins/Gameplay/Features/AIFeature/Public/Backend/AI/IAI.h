// Copyright (c) 2026 Maho Engine contributors.
/// @file
/// @brief Parallel AI Decision / Behavior / Perception mechanism contract (`AI` logical module).
#pragma once

#include <Core/Module/ServiceRegistry.h>
#include <GameplayFramework/SimulationClock.h>
#include <Math/SpaceTraits.h>

#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

namespace Maho
{

/// Index is unique among all live agents of one world, including direct users.
/// Reuse requires a new Generation. Retire the slot on generation exhaustion.
/// Handles cannot outlive the loaded provider.
struct FAIAgentHandle
{
    std::uint32_t Index      = 0;
    std::uint32_t Generation = 0;
    std::uint64_t World      = 0;

    [[nodiscard]] constexpr bool IsValid() const noexcept { return Generation != 0 && World != 0; }
    [[nodiscard]] constexpr bool operator==(const FAIAgentHandle&) const noexcept = default;
    [[nodiscard]] constexpr bool operator!=(const FAIAgentHandle&) const noexcept = default;
};

inline constexpr FAIAgentHandle KInvalidAIAgent{};

struct FAIWorldDesc
{
    ESpaceDimType    Dimension    = ESpaceDimType::Space3D;
    std::uint32_t    MaxAgents    = 1024;
    double           ThinkBudgetMs = 2.0;
    std::string_view Name;
    /// Zero disables the corresponding limit. For deterministic scheduling set ThinkBudgetMs to 0.
    std::uint32_t MaxDecisionsPerTick = 0;
};

/// Rules are evaluated in author order. State indices are local to the program.
/// Facts and action IDs belong to the project. The backend never owns gameplay callbacks.
struct FAITransition
{
    std::uint32_t NextState = 0;
    std::uint64_t RequiredFacts = 0;
    std::uint64_t ForbiddenFacts = 0;
    double MinimumStateSeconds = 0;
};

struct FAIStateDesc
{
    std::uint32_t Action = 0;
    std::span<const FAITransition> Transitions{};
};

struct FAIProgramHandle
{
    std::uint64_t World = 0;
    std::uint64_t Id = 0;
    [[nodiscard]] constexpr bool IsValid() const noexcept { return World && Id; }
    [[nodiscard]] constexpr bool operator==(const FAIProgramHandle&) const noexcept = default;
};

struct FAIDecision
{
    std::uint32_t State = 0;
    std::uint32_t Action = 0;
    std::uint64_t Revision = 0;

    // Compare revisions only for the same agent lifetime. An initial action is
    // immediately available even if the FIFO budget has not admitted its facts.
    FAIAgentHandle Agent{};
    std::uint64_t FactsRevision = 0;
    std::uint64_t ConsumedFactsRevision = 0;
    double EvaluatedAt = 0; // World seconds. Meaningful after the first evaluation.

    [[nodiscard]] bool HasConsumedFacts() const noexcept
    {
        return FactsRevision != 0 && ConsumedFactsRevision == FactsRevision;
    }
};

struct FAITickStats
{
    std::uint32_t Evaluated = 0;
    std::uint32_t Changed = 0;
    std::uint32_t Pending = 0;
    bool BudgetExhausted = false;
    bool InvalidClock = false;
};

/// Each world is single-driver. Distinct worlds may run concurrently. Descriptors are copied.
/// During stop existing borrowers can query, remove agents/programs and destroy worlds. New work
/// is refused. No exceptions cross these calls. Invalid/stale handles leave the world unchanged.
/// A tick uses nonnegative finite DeltaTime. One transition per agent per tick, FIFO admission.
/// The initial action has Revision 1. Only transitions advance it. FactsRevision starts at
/// 1 and advances for each change accepted by SetFacts. Admission consumes the latest
/// coalesced revision even if no rule fires. A timer may queue a later re-evaluation.
/// GetDecision copies a snapshot, leaving Out unchanged on failure.
class IAIWorld
{
public:
    virtual ~IAIWorld() = default;

    [[nodiscard]] virtual std::string_view GetName() const noexcept = 0;
    [[nodiscard]] virtual ESpaceDimType    GetDimension() const noexcept = 0;

    [[nodiscard]] virtual FAIProgramHandle CreateProgram(std::span<const FAIStateDesc> States) noexcept = 0;
    /// Refused while agents reference the program. Handles are scoped to the service lifetime.
    virtual bool DestroyProgram(FAIProgramHandle Program) noexcept = 0;
    [[nodiscard]] virtual FAIAgentHandle CreateAgent(FAIProgramHandle Program,
        std::uint64_t Facts = 0, std::uint32_t InitialState = 0) noexcept = 0;
    virtual bool DestroyAgent(FAIAgentHandle Agent) noexcept = 0;
    virtual bool SetFacts(FAIAgentHandle Agent, std::uint64_t Facts) noexcept = 0;
    [[nodiscard]] virtual bool GetDecision(FAIAgentHandle Agent, FAIDecision& Out) const noexcept = 0;
    [[nodiscard]] virtual FAITickStats GetLastTickStats() const noexcept = 0;
    /// Returns each agent whose state changed exactly once, in evaluation order.
    /// The driver borrows this list only until the next world mutation or destruction.
    virtual std::span<const FAIAgentHandle> Tick(const FSimulationClock& Clock) noexcept = 0;
    [[nodiscard]] virtual std::size_t GetActiveAgentCount() const noexcept = 0;
};

/// Concurrent service. Borrow for the entire world lifetime. Only destroy a live world from this
/// service, after its driver has stopped. No retained pointer may outlive DestroyWorld.
class IAIService
{
public:
    virtual ~IAIService() = default;

    [[nodiscard]] virtual IAIWorld* CreateWorld(const FAIWorldDesc& Desc) noexcept = 0;
    virtual bool DestroyWorld(IAIWorld* World) noexcept = 0;
    [[nodiscard]] virtual std::size_t GetWorldCount() const noexcept = 0;
};

[[nodiscard]] inline TServiceLease<IAIService> GetAIService(
    const FServiceRegistry& Services = GetServiceRegistry())
{
    return Services.Acquire<IAIService>();
}

} // namespace Maho
