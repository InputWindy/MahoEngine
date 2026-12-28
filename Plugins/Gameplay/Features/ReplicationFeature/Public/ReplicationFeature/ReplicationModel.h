// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <ReplicationFeature/ReplicationSchema.h>
#include <Replication/Commands.h>
#include <Replication/IReplication.h>
#include <ReplicationComponent/ReplicationComponent.h>

#include <functional>
#include <memory>

namespace Maho::Gameplay
{
enum class EReplicationRole { Publisher, Subscriber };
enum class EReplicationDecision { Accept, Reject, Defer };

struct FReplicationChange
{
    FEntity Entity;
    std::string_view Component;
    FGameplayValue Old, New;
    bool Initial = false;
};

// Valid only inside the handler. Stage all native writes with Set. Read
// other state through the const registry. Reject and Defer discard the plan.
class FReplicationInvocation
{
public:
    FEntity Entity;
    std::uint64_t Sender, Sequence, Step;
    std::string_view Name;
    FGameplayValue Data;
    const IECSRegistry& Registry;
    [[nodiscard]] bool Set(FEntity Target, const FGameplaySchema& Component,
        std::string_view Field, const FGameplayValue& Value) const;

private:
    friend class FReplicationModel;
    struct FPlan;
    FReplicationInvocation(FEntity, std::uint64_t, const FCommandView&,
        std::string_view, FGameplayValue, const IECSRegistry&, FPlan&);
    FPlan& Plan;
};

// A group names an identical broad-phase query. Advance Revision when its
// input changes within a tick. The final permission predicate is per peer.
struct FReplicationGroup
{
    std::uint64_t Group = 0, Revision = 0;
    bool operator==(const FReplicationGroup&) const noexcept = default;
};

struct FReplicationEvent
{
    FEntity Entity;
    std::uint64_t Sequence;
    std::uint64_t BaselineStep; // recipient's confirmed projection at admission
    std::string_view Name;
    FGameplayValue Data;
};

struct FEventSubmission
{
    ECommandResult Result = ECommandResult::Invalid;
    std::size_t Recipients = 0;
};

struct FReplicationModelStats
{
    std::size_t Visited = 0, Gathers = 0, SharedSelections = 0;
    std::size_t Projected = 0, Encoded = 0, Reused = 0;
    std::size_t Created = 0, Updated = 0, Destroyed = 0, PendingChanges = 0;
};

// One driver, one attachment per model. Configure before attachment. Supply
// LocalObserver on the subscriber. The schema borrows field descriptors.
// Keep descriptors, model and callbacks alive through world shutdown.
// A model has one authority direction. The transport and VM are optional.
class FReplicationModel final
{
public:
    using FRelevance = std::function<bool(const IECSRegistry&, FEntity, FReplicationScope)>;
    using FGroup = std::function<FReplicationGroup(FReplicationScope)>;
    using FGather = std::function<bool(const IECSRegistry&, FReplicationGroup, std::vector<FEntity>&)>;
    using FEventHandler = std::function<bool(const FReplicationEvent&)>;
    using FHandler = std::function<EReplicationDecision(const FReplicationInvocation&)>;
    using FObserver = std::function<bool(const FReplicationChange&)>;
    using FDecision = std::function<bool(std::uint64_t, bool)>;

    explicit FReplicationModel(EReplicationRole Role, std::uint64_t LocalObserver = 0,
        std::size_t MaxPendingChanges = 65536);
    ~FReplicationModel();
    FReplicationModel(const FReplicationModel&) = delete;
    FReplicationModel& operator=(const FReplicationModel&) = delete;

    [[nodiscard]] FReplicationSchema& Schema() noexcept;
    [[nodiscard]] const FReplicationSchema& Schema() const noexcept;
    [[nodiscard]] EReplicationRole Role() const noexcept;
    [[nodiscard]] std::uint64_t LocalObserver() const noexcept;
    [[nodiscard]] bool IsAttached(const IECSRegistry& Registry) const noexcept;
    // Subscriber only. Borrow until close/detach on the gameplay driver.
    [[nodiscard]] const FCommandOutbox* Commands(FReplicationScope Scope) const noexcept;
    // Publisher configuration. In an Owner domain without references, expose
    // these two UInt64 fields as zero when Grant does not match the current
    // authority epoch. One watermark per domain. No mutation of the source.
    [[nodiscard]] bool ProtectWatermark(std::uint32_t Domain, std::string_view Grant, std::string_view Value);
    [[nodiscard]] bool SetRelevance(FRelevance Visible);
    [[nodiscard]] bool SetCandidates(FGroup Select, FGather Gather);
    [[nodiscard]] bool OnEvent(std::string_view Name, FEventHandler Handler);
    // Emit to active observers with an application-confirmed replica.
    // Only AuthorityToObserver accepts (and requires) a nonzero observer.
    [[nodiscard]] FEventSubmission Emit(FEntity Target, std::string_view Event,
        const FGameplayValue& Data, std::uint64_t Observer = 0) noexcept;
    [[nodiscard]] bool Handle(std::string_view Name, FHandler Handler);
    [[nodiscard]] bool Observe(std::string_view Component, std::vector<std::string> Fields, FObserver Observer);
    [[nodiscard]] bool OnDecision(FDecision Observer);

    [[nodiscard]] FEntity Resolve(std::uint64_t Object) const noexcept;
    [[nodiscard]] bool IsReplica(FEntity Entity) const noexcept;
    [[nodiscard]] bool IsOwner(FEntity Entity) const noexcept;
    [[nodiscard]] bool CanWrite(FEntity Entity, const FGameplaySchema& Component,
        std::size_t FieldIndex) const noexcept;
    // Native gameplay features use this checked path for local field edits.
    [[nodiscard]] bool Write(FEntity Entity, const FGameplaySchema& Component,
        std::size_t FieldIndex, const FGameplayValue& Value);
    [[nodiscard]] bool Transfer(FEntity Entity, std::uint64_t NewController) noexcept;
    [[nodiscard]] ECommandResult Submit(FEntity Target, std::string_view Command,
        const FGameplayValue& Data) noexcept;
    [[nodiscard]] const FReplicationModelStats& Stats() const noexcept;

private:
    friend class FReplicationFeature;
    struct FImpl;
    std::unique_ptr<FImpl> Impl;
    bool Attach(IECSRegistry&);
    void Detach() noexcept;
    bool Open(FReplicationScope, EReplicationRole, FCommandOutbox*, IReplicationStream&,
        FCommandLimits, std::uint32_t MaxEventWaitImages);
    const FCommandOutbox* Events(FReplicationScope) const noexcept;
    EReplicationResult PrepareEvent(FReplicationScope, std::size_t Index, std::span<const std::byte>& Packet);
    ECommandResult ReceiveEvent(FReplicationScope, std::span<const std::byte>) noexcept;
    const FCommandInbox* ReceivedEvents(FReplicationScope) const noexcept;
    ECommandResult ConfirmEvents(FReplicationScope, std::span<const std::byte>, FCommandDecisions&) noexcept;
    bool Close(FReplicationScope);
    EReplicationResult Project(FReplicationScope, IReplicationStream&, std::uint64_t Step,
        double Time, std::size_t Budget, bool Full);
    EReplicationResult Apply(FReplicationScope, IReplicationStream&, std::span<const std::byte>);
    std::optional<bool> Decide(FReplicationScope, const FCommandView&) noexcept;
    ECommandResult Confirm(FCommandOutbox&, std::span<const std::byte>, FCommandDecisions&) noexcept;
    bool Dispatch();
};
} // namespace Maho::Gameplay
