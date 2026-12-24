// Copyright (c) 2026 Maho Engine contributors.
#include <Core/Diagnostics/Fatal.h>
#include <Core/Module/Module.h>
#include <SpatialLease/ISpatialLease.h>

#include <atomic>
#include <limits>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace
{

[[nodiscard]] std::uint64_t SaturatingAdd(std::uint64_t A, std::uint32_t B) noexcept
{
    const std::uint64_t Max = std::numeric_limits<std::uint64_t>::max();
    return (A > Max - static_cast<std::uint64_t>(B)) ? Max : (A + static_cast<std::uint64_t>(B));
}

/// @brief Half-open point containment `[Min, Max)` — matches `OverlapsStrictly` so touching regions
///        `[0,100)` and `[100,200)` partition space cleanly with zero shared-face lockout.
[[nodiscard]] bool HalfOpenContains(const Maho::FBox3d& Box, const Maho::FVec3d& P) noexcept
{
    return P.X >= Box.Min.X && P.X < Box.Max.X
        && P.Y >= Box.Min.Y && P.Y < Box.Max.Y
        && P.Z >= Box.Min.Z && P.Z < Box.Max.Z;
}

class CSpatialLeaseSession final : public Maho::ISpatialLeaseSession
{
public:
    CSpatialLeaseSession(std::string InName, const std::atomic<bool>& InAccepting)
        : Name(std::move(InName))
        , bModuleAccepting(&InAccepting)
    {
    }

    [[nodiscard]] std::string_view GetName() const noexcept override { return Name; }

    void Reset() override
    {
        std::lock_guard Lock(Mutex);
        Leases.clear();
        Revisions.clear();
        ActiveLeaseCount.store(0, std::memory_order_release);
    }

    Maho::FLeaseHandle AcquireRegionLease(std::string_view ActorId, const Maho::FBox3d& Region,
        std::uint32_t TtlMs, std::uint64_t NowMs, Maho::FLeaseConflict* OutConflict) override
    {
        if (OutConflict != nullptr) { OutConflict->Clear(); }
        if (!bModuleAccepting->load(std::memory_order_acquire))
        {
            if (OutConflict != nullptr)
            {
                OutConflict->ConflictType = Maho::ELeaseConflictType::Stopping;
                OutConflict->Message      = "SpatialLease module is stopping";
            }
            return {};
        }
        if (ActorId.empty() || !Region.IsValid() || TtlMs == 0)
        {
            if (OutConflict != nullptr)
            {
                OutConflict->ConflictType = Maho::ELeaseConflictType::InvalidArgument;
                OutConflict->Message      = "Invalid ActorId, Region, or TtlMs";
            }
            return {};
        }

        std::lock_guard Lock(Mutex);
        PurgeExpiredLocked(NowMs);

        for (const FLeaseRecord& L : Leases)
        {
            if (L.ActorId == ActorId) { continue; }
            bool bConflicts = false;
            if (L.Type == Maho::ELeaseType::Region)
            {
                bConflicts = L.Region.OverlapsStrictly(Region);
            }
            else
            {
                bConflicts = HalfOpenContains(Region, L.EntityPos);
            }
            if (bConflicts)
            {
                if (OutConflict != nullptr)
                {
                    OutConflict->ConflictType  = Maho::ELeaseConflictType::HeldByOther;
                    OutConflict->HolderActorId = L.ActorId;
                    OutConflict->HolderHandle  = L.Handle;
                    OutConflict->HolderRegion  = L.Region;
                    OutConflict->Message       = "Region overlaps existing lease";
                }
                return {};
            }
        }

        FLeaseRecord Rec{};
        Rec.Handle   = Maho::FLeaseHandle{ NextHandle++ };
        Rec.Type     = Maho::ELeaseType::Region;
        Rec.ActorId  = std::string(ActorId);
        Rec.Region   = Region;
        Rec.ExpiryMs = SaturatingAdd(NowMs, TtlMs);
        Leases.push_back(std::move(Rec));
        ActiveLeaseCount.store(static_cast<std::uint32_t>(Leases.size()), std::memory_order_release);
        return Leases.back().Handle;
    }

    Maho::FLeaseHandle AcquireEntityLease(std::string_view ActorId, const Maho::FEntityGuid& Entity,
        const Maho::FVec3d& WorldPos, std::uint32_t TtlMs, std::uint64_t NowMs,
        Maho::FLeaseConflict* OutConflict) override
    {
        if (OutConflict != nullptr) { OutConflict->Clear(); }
        if (!bModuleAccepting->load(std::memory_order_acquire))
        {
            if (OutConflict != nullptr)
            {
                OutConflict->ConflictType = Maho::ELeaseConflictType::Stopping;
                OutConflict->Message      = "SpatialLease module is stopping";
            }
            return {};
        }
        if (ActorId.empty() || !Entity.IsValid() || !WorldPos.IsFinite() || TtlMs == 0)
        {
            if (OutConflict != nullptr)
            {
                OutConflict->ConflictType = Maho::ELeaseConflictType::InvalidArgument;
                OutConflict->Message      = "Invalid ActorId, Entity, WorldPos, or TtlMs";
            }
            return {};
        }

        std::lock_guard Lock(Mutex);
        PurgeExpiredLocked(NowMs);

        for (const FLeaseRecord& L : Leases)
        {
            if (L.ActorId == ActorId) { continue; }
            const bool bConflicts = (L.Type == Maho::ELeaseType::Entity)
                ? (L.Entity == Entity)
                : HalfOpenContains(L.Region, WorldPos);
            if (bConflicts)
            {
                if (OutConflict != nullptr)
                {
                    OutConflict->ConflictType  = Maho::ELeaseConflictType::HeldByOther;
                    OutConflict->HolderActorId = L.ActorId;
                    OutConflict->HolderHandle  = L.Handle;
                    OutConflict->HolderRegion  = L.Region;
                    OutConflict->Message       = "Entity conflicts with existing lease";
                }
                return {};
            }
        }

        FLeaseRecord Rec{};
        Rec.Handle    = Maho::FLeaseHandle{ NextHandle++ };
        Rec.Type      = Maho::ELeaseType::Entity;
        Rec.ActorId   = std::string(ActorId);
        Rec.Entity    = Entity;
        Rec.EntityPos = WorldPos;
        Rec.ExpiryMs  = SaturatingAdd(NowMs, TtlMs);
        Leases.push_back(std::move(Rec));
        ActiveLeaseCount.store(static_cast<std::uint32_t>(Leases.size()), std::memory_order_release);
        return Leases.back().Handle;
    }

    bool RenewLease(std::string_view ActorId, Maho::FLeaseHandle Handle,
        std::uint32_t TtlMs, std::uint64_t NowMs) override
    {
        if (!bModuleAccepting->load(std::memory_order_acquire) || ActorId.empty() || !Handle.IsValid() || TtlMs == 0)
        {
            return false;
        }
        std::lock_guard Lock(Mutex);
        PurgeExpiredLocked(NowMs);
        for (FLeaseRecord& L : Leases)
        {
            if (L.Handle == Handle && L.ActorId == ActorId)
            {
                L.ExpiryMs = SaturatingAdd(NowMs, TtlMs);
                return true;
            }
        }
        return false;
    }

    bool ReleaseLease(std::string_view ActorId, Maho::FLeaseHandle Handle) override
    {
        if (ActorId.empty() || !Handle.IsValid()) { return false; }
        std::lock_guard Lock(Mutex);
        for (auto It = Leases.begin(); It != Leases.end(); ++It)
        {
            if (It->Handle == Handle && It->ActorId == ActorId)
            {
                Leases.erase(It);
                ActiveLeaseCount.store(static_cast<std::uint32_t>(Leases.size()), std::memory_order_release);
                return true;
            }
        }
        return false;
    }

    std::uint32_t TickExpiredLeases(std::uint64_t NowMs) override
    {
        std::lock_guard Lock(Mutex);
        return PurgeExpiredLocked(NowMs);
    }

    std::uint64_t TryCommitWrite(std::string_view ActorId, const Maho::FEntityGuid& Entity,
        const Maho::FVec3d& WorldPos, std::uint64_t ExpectedRevision, std::uint64_t NowMs,
        Maho::FLeaseConflict* OutConflict) override
    {
        if (OutConflict != nullptr) { OutConflict->Clear(); }
        if (!bModuleAccepting->load(std::memory_order_acquire))
        {
            if (OutConflict != nullptr)
            {
                OutConflict->ConflictType = Maho::ELeaseConflictType::Stopping;
                OutConflict->Message      = "SpatialLease module is stopping";
            }
            return 0;
        }
        if (ActorId.empty() || !Entity.IsValid() || !WorldPos.IsFinite())
        {
            if (OutConflict != nullptr)
            {
                OutConflict->ConflictType = Maho::ELeaseConflictType::InvalidArgument;
                OutConflict->Message      = "Invalid ActorId, Entity, or WorldPos";
            }
            return 0;
        }

        std::lock_guard Lock(Mutex);
        PurgeExpiredLocked(NowMs);

        for (const FLeaseRecord& L : Leases)
        {
            if (L.ActorId == ActorId) { continue; }
            const bool bBlocked = (L.Type == Maho::ELeaseType::Entity)
                ? (L.Entity == Entity)
                : HalfOpenContains(L.Region, WorldPos);
            if (bBlocked)
            {
                if (OutConflict != nullptr)
                {
                    OutConflict->ConflictType  = Maho::ELeaseConflictType::HeldByOther;
                    OutConflict->HolderActorId = L.ActorId;
                    OutConflict->HolderHandle  = L.Handle;
                    OutConflict->HolderRegion  = L.Region;
                    OutConflict->Message       = "Write blocked by another actor's lease";
                }
                return 0;
            }
        }

        std::uint64_t& CurRev = Revisions[Entity];
        if (CurRev != ExpectedRevision)
        {
            if (OutConflict != nullptr)
            {
                OutConflict->ConflictType     = Maho::ELeaseConflictType::StaleRevision;
                OutConflict->ExpectedRevision = ExpectedRevision;
                OutConflict->CurrentRevision  = CurRev;
                OutConflict->Message          = "Revision CAS mismatch";
            }
            return 0;
        }

        ++CurRev;
        return CurRev;
    }

    [[nodiscard]] std::uint64_t GetEntityRevision(const Maho::FEntityGuid& Entity) const noexcept override
    {
        try
        {
            std::lock_guard Lock(Mutex);
            const auto It = Revisions.find(Entity);
            return (It != Revisions.end()) ? It->second : 0u;
        }
        catch (...)
        {
            return 0u;
        }
    }

    [[nodiscard]] std::uint32_t GetActiveLeaseCount() const noexcept override
    {
        return ActiveLeaseCount.load(std::memory_order_acquire);
    }

private:
    struct FLeaseRecord
    {
        Maho::FLeaseHandle Handle{};
        Maho::ELeaseType   Type = Maho::ELeaseType::Region;
        std::string        ActorId;
        Maho::FBox3d       Region{};
        Maho::FEntityGuid  Entity{};
        Maho::FVec3d       EntityPos{};
        std::uint64_t      ExpiryMs = 0;
    };

    std::uint32_t PurgeExpiredLocked(std::uint64_t NowMs)
    {
        std::uint32_t Removed = 0;
        for (auto It = Leases.begin(); It != Leases.end(); )
        {
            if (NowMs >= It->ExpiryMs)
            {
                It = Leases.erase(It);
                ++Removed;
            }
            else
            {
                ++It;
            }
        }
        if (Removed > 0)
        {
            ActiveLeaseCount.store(static_cast<std::uint32_t>(Leases.size()), std::memory_order_release);
        }
        return Removed;
    }

    std::string               Name;
    const std::atomic<bool>*  bModuleAccepting = nullptr;
    mutable std::mutex        Mutex;
    std::vector<FLeaseRecord> Leases;
    std::unordered_map<Maho::FEntityGuid, std::uint64_t, Maho::FEntityGuidHasher> Revisions;
    std::uint64_t             NextHandle = 1;
    std::atomic<std::uint32_t> ActiveLeaseCount{ 0 };
};

class FSpatialLeaseModule final : public Maho::IModule, public Maho::ISpatialLeaseService
{
public:
    bool Startup(Maho::FModuleContext& Context) override
    {
        if (!Context.Services.Register<Maho::ISpatialLeaseService>(static_cast<Maho::ISpatialLeaseService*>(this)))
        {
            Maho::ReportError("SpatialLease: failed to register ISpatialLeaseService");
            return false;
        }
        bAccepting.store(true, std::memory_order_release);
        return true;
    }

    void RequestStop(Maho::FModuleContext&) noexcept override
    {
        bAccepting.store(false, std::memory_order_release);
    }

    void Shutdown(Maho::FModuleContext& Context) override
    {
        try
        {
            bAccepting.store(false, std::memory_order_release);
            Context.Services.Unregister<Maho::ISpatialLeaseService>(static_cast<Maho::ISpatialLeaseService*>(this));
            std::lock_guard Lock(Mutex);
            Sessions.clear();
            SessionCount.store(0, std::memory_order_release);
            NextId = 0;
        }
        catch (...)
        {
            Maho::ReportError("SpatialLease: unexpected exception during Shutdown");
        }
    }

    [[nodiscard]] Maho::ISpatialLeaseSession* CreateSession(std::string_view Name) override
    {
        if (!bAccepting.load(std::memory_order_acquire)) { return nullptr; }
        std::lock_guard Lock(Mutex);
        if (!bAccepting.load(std::memory_order_acquire)) { return nullptr; }
        std::string SName(Name);
        if (SName.empty()) { SName = "SpatialLease#" + std::to_string(NextId++); }
        auto S = std::make_unique<CSpatialLeaseSession>(std::move(SName), bAccepting);
        Maho::ISpatialLeaseSession* Handle = S.get();
        Sessions.push_back(std::move(S));
        SessionCount.store(Sessions.size(), std::memory_order_release);
        return Handle;
    }

    bool DestroySession(Maho::ISpatialLeaseSession* Session) override
    {
        if (Session == nullptr) { return false; }
        std::lock_guard Lock(Mutex);
        for (auto It = Sessions.begin(); It != Sessions.end(); ++It)
        {
            if (It->get() == Session)
            {
                Sessions.erase(It);
                SessionCount.store(Sessions.size(), std::memory_order_release);
                return true;
            }
        }
        return false;
    }

    [[nodiscard]] std::size_t GetSessionCount() const noexcept override
    {
        return SessionCount.load(std::memory_order_acquire);
    }

private:
    mutable std::mutex                                 Mutex;
    std::atomic<bool>                                  bAccepting{ false };
    std::atomic<std::size_t>                           SessionCount{ 0 };
    std::vector<std::unique_ptr<CSpatialLeaseSession>> Sessions;
    std::size_t                                        NextId = 0;
};

} // namespace

MAHO_IMPLEMENT_MODULE(FSpatialLeaseModule, "SpatialLease", nullptr)
