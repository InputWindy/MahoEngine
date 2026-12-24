// Adapted from Maho2 (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
#include "SpatialLeaseManager.h"

#include <algorithm>

namespace Maho::WorldPartitionDetail
{
namespace
{

constexpr std::uint32_t KMinTtlMs = 1u;
constexpr std::uint32_t KMaxTtlMs = 600000u;

[[nodiscard]] std::uint32_t ClampTtl(std::uint32_t TtlMs) noexcept
{
    return std::clamp(TtlMs, KMinTtlMs, KMaxTtlMs);
}

void FillConflict(FLeaseConflict* Out, ELeaseConflictType Type, std::string Msg,
    std::string_view Holder = {}, FLeaseHandle Handle = {}, const FBox3d& Region = {},
    std::uint64_t ExpectedRev = 0, std::uint64_t CurrentRev = 0)
{
    if (Out == nullptr)
    {
        return;
    }
    Out->Clear();
    Out->ConflictType     = Type;
    Out->Message          = std::move(Msg);
    Out->HolderActorId    = std::string(Holder);
    Out->HolderHandle     = Handle;
    Out->HolderRegion     = Region;
    Out->ExpectedRevision = ExpectedRev;
    Out->CurrentRevision  = CurrentRev;
}

} // namespace

void CSpatialLeaseManager::Reset()
{
    std::lock_guard Lock(Mutex);
    Leases.clear();
    Revisions.clear();
    LastNowMs = 0;
}

void CSpatialLeaseManager::PruneExpiredLocked(std::uint64_t NowMs)
{
    if (NowMs > LastNowMs)
    {
        LastNowMs = NowMs;
    }
    for (auto It = Leases.begin(); It != Leases.end();)
    {
        const std::uint64_t Expiry = It->second.AcquiredMs + static_cast<std::uint64_t>(It->second.TtlMs);
        if (LastNowMs > Expiry)
        {
            It = Leases.erase(It);
        }
        else
        {
            ++It;
        }
    }
}

FLeaseHandle CSpatialLeaseManager::AcquireRegionLease(std::string_view ActorId, const FBox3d& Region,
    std::uint32_t TtlMs, std::uint64_t NowMs, FLeaseConflict* OutConflict)
{
    if (OutConflict != nullptr) { OutConflict->Clear(); }
    if (ActorId.empty() || !Region.IsValid())
    {
        FillConflict(OutConflict, ELeaseConflictType::InvalidArgument, "Invalid ActorId or Region");
        return {};
    }

    std::lock_guard Lock(Mutex);
    PruneExpiredLocked(NowMs);

    for (const auto& [Id, Rec] : Leases)
    {
        if (Rec.ActorId == ActorId)
        {
            continue;
        }
        if (Rec.Type == ELeaseType::Region && Rec.Region.OverlapsStrictly(Region))
        {
            FillConflict(OutConflict, ELeaseConflictType::HeldByOther,
                "Region overlaps lease held by " + Rec.ActorId, Rec.ActorId, Rec.Handle, Rec.Region);
            return {};
        }
        if (Rec.Type == ELeaseType::Entity && Region.Contains(Rec.EntityPos))
        {
            FillConflict(OutConflict, ELeaseConflictType::HeldByOther,
                "Region covers entity lease held by " + Rec.ActorId, Rec.ActorId, Rec.Handle,
                FBox3d{ Rec.EntityPos, Rec.EntityPos });
            return {};
        }
    }

    FLeaseRecord Rec;
    Rec.Handle     = FLeaseHandle{ NextHandleValue++ };
    Rec.Type       = ELeaseType::Region;
    Rec.ActorId    = std::string(ActorId);
    Rec.Region     = Region;
    Rec.AcquiredMs = LastNowMs;
    Rec.TtlMs      = ClampTtl(TtlMs);
    Leases.emplace(Rec.Handle.Value, std::move(Rec));
    return FLeaseHandle{ NextHandleValue - 1 };
}

FLeaseHandle CSpatialLeaseManager::AcquireEntityLease(std::string_view ActorId, const FEntityGuid& Entity,
    const FVec3d& WorldPos, std::uint32_t TtlMs, std::uint64_t NowMs, FLeaseConflict* OutConflict)
{
    if (OutConflict != nullptr) { OutConflict->Clear(); }
    if (ActorId.empty() || !Entity.IsValid() || !WorldPos.IsFinite())
    {
        FillConflict(OutConflict, ELeaseConflictType::InvalidArgument, "Invalid ActorId, Entity, or WorldPos");
        return {};
    }

    std::lock_guard Lock(Mutex);
    PruneExpiredLocked(NowMs);

    for (const auto& [Id, Rec] : Leases)
    {
        if (Rec.ActorId == ActorId)
        {
            continue;
        }
        if (Rec.Type == ELeaseType::Entity && Rec.Entity == Entity)
        {
            FillConflict(OutConflict, ELeaseConflictType::HeldByOther,
                "Entity lease held by " + Rec.ActorId, Rec.ActorId, Rec.Handle,
                FBox3d{ Rec.EntityPos, Rec.EntityPos });
            return {};
        }
        if (Rec.Type == ELeaseType::Region && Rec.Region.Contains(WorldPos))
        {
            FillConflict(OutConflict, ELeaseConflictType::HeldByOther,
                "Entity lies inside region lease held by " + Rec.ActorId, Rec.ActorId, Rec.Handle, Rec.Region);
            return {};
        }
    }

    FLeaseRecord Rec;
    Rec.Handle     = FLeaseHandle{ NextHandleValue++ };
    Rec.Type       = ELeaseType::Entity;
    Rec.ActorId    = std::string(ActorId);
    Rec.Entity     = Entity;
    Rec.EntityPos  = WorldPos;
    Rec.AcquiredMs = LastNowMs;
    Rec.TtlMs      = ClampTtl(TtlMs);
    Leases.emplace(Rec.Handle.Value, std::move(Rec));
    return FLeaseHandle{ NextHandleValue - 1 };
}

bool CSpatialLeaseManager::RenewLease(FLeaseHandle Handle, std::uint32_t TtlMs, std::uint64_t NowMs)
{
    if (!Handle.IsValid()) { return false; }
    std::lock_guard Lock(Mutex);
    PruneExpiredLocked(NowMs);
    const auto It = Leases.find(Handle.Value);
    if (It == Leases.end())
    {
        return false;
    }
    It->second.AcquiredMs = LastNowMs;
    if (TtlMs != 0)
    {
        It->second.TtlMs = ClampTtl(TtlMs);
    }
    return true;
}

bool CSpatialLeaseManager::ReleaseLease(FLeaseHandle Handle)
{
    if (!Handle.IsValid()) { return false; }
    std::lock_guard Lock(Mutex);
    return Leases.erase(Handle.Value) != 0;
}

std::uint32_t CSpatialLeaseManager::TickExpiredLeases(std::uint64_t NowMs)
{
    std::lock_guard Lock(Mutex);
    const std::size_t Before = Leases.size();
    PruneExpiredLocked(NowMs);
    return static_cast<std::uint32_t>(Before - Leases.size());
}

bool CSpatialLeaseManager::CheckWritePermission(std::string_view ActorId, const FEntityGuid& Entity,
    const FVec3d& WorldPos, std::uint64_t ExpectedRevision, FLeaseConflict* OutConflict)
{
    if (OutConflict != nullptr) { OutConflict->Clear(); }
    if (ActorId.empty() || !Entity.IsValid() || !WorldPos.IsFinite())
    {
        FillConflict(OutConflict, ELeaseConflictType::InvalidArgument, "Invalid write check arguments");
        return false;
    }

    std::lock_guard Lock(Mutex);
    PruneExpiredLocked(LastNowMs);

    const auto RevIt = Revisions.find(Entity);
    const std::uint64_t CurrentRev = (RevIt != Revisions.end()) ? RevIt->second : 0ull;
    if (CurrentRev != ExpectedRevision)
    {
        FillConflict(OutConflict, ELeaseConflictType::StaleRevision, "Entity revision mismatch",
            {}, {}, {}, ExpectedRevision, CurrentRev);
        return false;
    }

    for (const auto& [Id, Rec] : Leases)
    {
        if (Rec.ActorId == ActorId)
        {
            continue;
        }
        if (Rec.Type == ELeaseType::Entity && Rec.Entity == Entity)
        {
            FillConflict(OutConflict, ELeaseConflictType::HeldByOther,
                "Entity leased by " + Rec.ActorId, Rec.ActorId, Rec.Handle,
                FBox3d{ Rec.EntityPos, Rec.EntityPos });
            return false;
        }
        if (Rec.Type == ELeaseType::Region && Rec.Region.Contains(WorldPos))
        {
            FillConflict(OutConflict, ELeaseConflictType::HeldByOther,
                "Position leased by " + Rec.ActorId, Rec.ActorId, Rec.Handle, Rec.Region);
            return false;
        }
    }

    return true;
}

std::uint64_t CSpatialLeaseManager::CommitRevision(const FEntityGuid& Entity)
{
    if (!Entity.IsValid()) { return 0; }
    std::lock_guard Lock(Mutex);
    return ++Revisions[Entity];
}

std::uint64_t CSpatialLeaseManager::GetEntityRevision(const FEntityGuid& Entity) const noexcept
{
    std::lock_guard Lock(Mutex);
    const auto It = Revisions.find(Entity);
    return (It != Revisions.end()) ? It->second : 0ull;
}

std::uint32_t CSpatialLeaseManager::GetActiveLeaseCount() const noexcept
{
    std::lock_guard Lock(Mutex);
    return static_cast<std::uint32_t>(Leases.size());
}

} // namespace Maho::WorldPartitionDetail
