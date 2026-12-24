// Adapted from Maho2 (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
#pragma once

#include <WorldPartition/ISpatialLease.h>

#include <cstdint>
#include <map>
#include <mutex>
#include <string>
#include <string_view>

namespace Maho::WorldPartitionDetail
{

class CSpatialLeaseManager final : public ISpatialLeaseService
{
public:
    void Reset() override;

    FLeaseHandle AcquireRegionLease(std::string_view ActorId, const FBox3d& Region,
        std::uint32_t TtlMs, std::uint64_t NowMs, FLeaseConflict* OutConflict = nullptr) override;

    FLeaseHandle AcquireEntityLease(std::string_view ActorId, const FEntityGuid& Entity,
        const FVec3d& WorldPos, std::uint32_t TtlMs, std::uint64_t NowMs,
        FLeaseConflict* OutConflict = nullptr) override;

    bool RenewLease(FLeaseHandle Handle, std::uint32_t TtlMs, std::uint64_t NowMs) override;
    bool ReleaseLease(FLeaseHandle Handle) override;
    std::uint32_t TickExpiredLeases(std::uint64_t NowMs) override;

    bool CheckWritePermission(std::string_view ActorId, const FEntityGuid& Entity,
        const FVec3d& WorldPos, std::uint64_t ExpectedRevision,
        FLeaseConflict* OutConflict = nullptr) override;

    std::uint64_t CommitRevision(const FEntityGuid& Entity) override;
    [[nodiscard]] std::uint64_t GetEntityRevision(const FEntityGuid& Entity) const noexcept override;
    [[nodiscard]] std::uint32_t GetActiveLeaseCount() const noexcept override;

private:
    struct FLeaseRecord
    {
        FLeaseHandle  Handle{};
        ELeaseType    Type = ELeaseType::Region;
        std::string   ActorId;
        FBox3d        Region{};
        FEntityGuid   Entity{};
        FVec3d        EntityPos{};
        std::uint64_t AcquiredMs = 0;
        std::uint32_t TtlMs      = 1000;
    };

    void PruneExpiredLocked(std::uint64_t NowMs);

    mutable std::mutex                    Mutex;
    std::map<std::uint64_t, FLeaseRecord> Leases;
    std::map<FEntityGuid, std::uint64_t>  Revisions;
    std::uint64_t                         NextHandleValue = 1;
    std::uint64_t                         LastNowMs       = 0;
};

} // namespace Maho::WorldPartitionDetail
