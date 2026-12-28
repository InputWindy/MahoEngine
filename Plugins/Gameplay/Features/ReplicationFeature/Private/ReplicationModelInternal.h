// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <ReplicationFeature/ReplicationModel.h>
#include <algorithm>
#include <array>
#include <map>
#include <utility>

namespace Maho::Gameplay
{
namespace Replica
{
using FBytes = std::vector<std::byte>;
using FId = std::uint64_t;
inline constexpr std::uint32_t Control = UINT32_MAX;
inline constexpr FId Automatic = FId{1} << 63;

struct FSample
{
    FBytes Bytes;
    double Time = 0;
    bool Dirty = true;
};
struct FSource
{
    FEntity Entity;
    FReplicationComponent Identity;
    std::vector<FSample> Samples;
    std::array<std::byte, 8> Grant{};
    bool Active = false;
    bool Found = false;
};
struct FReplica
{
    FEntity Entity;
    std::uint32_t Generation;
};
struct FWatch
{
    const FGameplaySchema* Type;
    struct FField { std::size_t Index; std::uint32_t Domain; };
    std::vector<FField> Fields;
    FReplicationModel::FObserver Callback;
};
struct FNotice
{
    std::size_t Index;
    FReplicationChange Change;
    struct FCondition { FReplicationKey Key; bool Initial, Changed; };
    std::vector<FCondition> Required;
};
} // namespace Replica

struct FReplicationModel::FImpl
{
    FImpl(EReplicationRole InRole, std::uint64_t InLocal, std::size_t InLimit)
        : Side(InRole), Local(InLocal), MaxPending(InLimit) {}
    const EReplicationRole Side;
    const Replica::FId Local;
    const std::size_t MaxPending;
    FReplicationSchema Schema;
    IECSRegistry* Registry = nullptr;
    FRelevance Relevant;
    std::map<std::uint32_t, FHandler> Handlers;
    std::vector<Replica::FWatch> Watches;
    FDecision Decisions;
    bool Bound = false;

    // Publisher cache is shared by all observers. Selection and permission
    // always run again, even on a tick with no dirty columns.
    std::map<Replica::FId, Replica::FSource> Sources;
    std::map<Replica::FId, std::uint32_t> Retired;
    Replica::FId NextObject = Replica::Automatic;
    Replica::FId LastWrite = 0, LastLifecycle = 0, LastVisibility = 0;
    bool Indexed = false;
    std::vector<FEntityChunkView> Chunks;
    std::vector<FReplicationRow> Rows;
    bool RefreshIdentities();
    bool Refresh();

    // One subscriber binding. Rows are ordered by logical object id.
    std::vector<std::pair<Replica::FId, Replica::FReplica>> Replicas;
    std::vector<Replica::FNotice> Pending;
    std::vector<std::pair<Replica::FId, bool>> Receipts;
    FCommandOutbox* Outbox = nullptr;
    std::uint64_t LastStep = 0;
    bool Install(FReplicationView Old, FReplicationView Next, bool Closing = false);
    FReplicationModelStats Counters;
};
} // namespace Maho::Gameplay
