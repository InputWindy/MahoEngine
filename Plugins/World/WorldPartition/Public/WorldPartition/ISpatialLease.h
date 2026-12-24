// Adapted from Maho2 (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
/// @file
/// @brief Non-blocking, deadlock-free concurrent authoring leases (Region / Entity with TTL) + Revision CAS.
#pragma once

#include <Core/Module/ServiceRegistry.h>
#include <WorldPartition/WorldPartitionTypes.h>

#include <cstdint>
#include <string>
#include <string_view>

namespace Maho
{

struct FLeaseHandle
{
    std::uint64_t Value = 0;

    [[nodiscard]] constexpr bool IsValid() const noexcept { return Value != 0; }
    [[nodiscard]] constexpr bool operator==(const FLeaseHandle&) const noexcept = default;
    [[nodiscard]] constexpr bool operator!=(const FLeaseHandle&) const noexcept = default;
};

struct FLeaseConflict
{
    ELeaseConflictType ConflictType     = ELeaseConflictType::None;
    std::string        Message;
    std::string        HolderActorId;
    FLeaseHandle       HolderHandle{};
    FBox3d             HolderRegion{};
    std::uint64_t      ExpectedRevision = 0;
    std::uint64_t      CurrentRevision  = 0;

    void Clear() noexcept
    {
        ConflictType     = ELeaseConflictType::None;
        Message.clear();
        HolderActorId.clear();
        HolderHandle     = {};
        HolderRegion     = {};
        ExpectedRevision = 0;
        CurrentRevision  = 0;
    }
};

class ISpatialLeaseService
{
public:
    virtual ~ISpatialLeaseService() = default;

    virtual void Reset() = 0;

    virtual FLeaseHandle AcquireRegionLease(std::string_view ActorId, const FBox3d& Region,
        std::uint32_t TtlMs, std::uint64_t NowMs, FLeaseConflict* OutConflict = nullptr) = 0;

    virtual FLeaseHandle AcquireEntityLease(std::string_view ActorId, const FEntityGuid& Entity,
        const FVec3d& WorldPos, std::uint32_t TtlMs, std::uint64_t NowMs,
        FLeaseConflict* OutConflict = nullptr) = 0;

    virtual bool RenewLease(FLeaseHandle Handle, std::uint32_t TtlMs, std::uint64_t NowMs) = 0;
    virtual bool ReleaseLease(FLeaseHandle Handle) = 0;
    virtual std::uint32_t TickExpiredLeases(std::uint64_t NowMs) = 0;

    virtual bool CheckWritePermission(std::string_view ActorId, const FEntityGuid& Entity,
        const FVec3d& WorldPos, std::uint64_t ExpectedRevision,
        FLeaseConflict* OutConflict = nullptr) = 0;

    virtual std::uint64_t CommitRevision(const FEntityGuid& Entity) = 0;
    [[nodiscard]] virtual std::uint64_t GetEntityRevision(const FEntityGuid& Entity) const noexcept = 0;
    [[nodiscard]] virtual std::uint32_t GetActiveLeaseCount() const noexcept = 0;
};

[[nodiscard]] inline TServiceLease<ISpatialLeaseService> GetSpatialLeaseService(
    const FServiceRegistry& Services = GetServiceRegistry())
{
    return Services.Acquire<ISpatialLeaseService>();
}

} // namespace Maho
