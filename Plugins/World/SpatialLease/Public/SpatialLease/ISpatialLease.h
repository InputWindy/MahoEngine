// Copyright (c) 2026 Maho Engine contributors.
/// @file
/// @brief Independent multi-user concurrent authoring lease & atomic revision CAS contract
///        (`SpatialLease` logical module). Decoupled from runtime `WorldPartition` so shipping game
///        clients carry zero authoring-lock overhead.
///
/// v2 Fixes & Guarantees:
///   - Per-world `ISpatialLeaseSession` instances (no cross-world global singleton collisions).
///   - Atomic `TryCommitWrite(...)` performs lease check + revision CAS + revision increment under
///     one mutex (eliminates TOCTOU race).
///   - Half-open `[Min, Max)` region semantics so touching regions `[0,100)` and `[100,200)` never
///     mutually lock out entities sitting on `X == 100`.
///   - `ActorId` ownership verification on `RenewLease` / `ReleaseLease`.
///   - Saturating `NowMs + TtlMs` expiry math with `NowMs >= Expiry` boundary and explicit `NowMs` on checks.
///   - Respects `RequestStop` admission closing (`R0-3`): new sessions/acquisitions rejected after stop.
#pragma once

#include <Core/Module/ServiceRegistry.h>
#include <Math/IMath.h>
#include <WorldTypes/WorldTypes.h>

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace Maho
{

enum class ELeaseType : std::uint8_t
{
    Region = 0,
    Entity = 1,
};

enum class ELeaseConflictType : std::uint8_t
{
    None            = 0,
    HeldByOther     = 1,
    StaleRevision   = 2,
    InvalidArgument = 3,
    Stopping        = 4,
};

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

/// @brief Thread-safe per-world concurrent authoring lease & atomic revision CAS session.
///        Unleased entities allow any actor to commit if `ExpectedRevision == CurrentRevision`.
class ISpatialLeaseSession
{
public:
    virtual ~ISpatialLeaseSession() = default;

    [[nodiscard]] virtual std::string_view GetName() const noexcept = 0;
    virtual void Reset() = 0;

    virtual FLeaseHandle AcquireRegionLease(std::string_view ActorId, const FBox3d& Region,
        std::uint32_t TtlMs, std::uint64_t NowMs, FLeaseConflict* OutConflict = nullptr) = 0;

    virtual FLeaseHandle AcquireEntityLease(std::string_view ActorId, const FEntityGuid& Entity,
        const FVec3d& WorldPos, std::uint32_t TtlMs, std::uint64_t NowMs,
        FLeaseConflict* OutConflict = nullptr) = 0;

    virtual bool RenewLease(std::string_view ActorId, FLeaseHandle Handle,
        std::uint32_t TtlMs, std::uint64_t NowMs) = 0;

    virtual bool ReleaseLease(std::string_view ActorId, FLeaseHandle Handle) = 0;
    virtual std::uint32_t TickExpiredLeases(std::uint64_t NowMs) = 0;

    /// @brief Atomic lease-check + revision CAS + revision increment.
    /// @return New revision (> 0) on success, or `0` on conflict (details in `OutConflict`).
    virtual std::uint64_t TryCommitWrite(std::string_view ActorId, const FEntityGuid& Entity,
        const FVec3d& WorldPos, std::uint64_t ExpectedRevision, std::uint64_t NowMs,
        FLeaseConflict* OutConflict = nullptr) = 0;

    [[nodiscard]] virtual std::uint64_t GetEntityRevision(const FEntityGuid& Entity) const noexcept = 0;
    [[nodiscard]] virtual std::uint32_t GetActiveLeaseCount() const noexcept = 0;
};

/// @brief Multi-instance factory for per-world spatial lease sessions (logical module `"SpatialLease"`).
class ISpatialLeaseService
{
public:
    virtual ~ISpatialLeaseService() = default;

    [[nodiscard]] virtual ISpatialLeaseSession* CreateSession(std::string_view Name = {}) = 0;
    virtual bool DestroySession(ISpatialLeaseSession* Session) = 0;
    [[nodiscard]] virtual std::size_t GetSessionCount() const noexcept = 0;
};

[[nodiscard]] inline TServiceLease<ISpatialLeaseService> GetSpatialLeaseService(
    const FServiceRegistry& Services = GetServiceRegistry())
{
    return Services.Acquire<ISpatialLeaseService>();
}

} // namespace Maho
