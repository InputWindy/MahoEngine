// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <Physics/IPhysics.h>
#include <array>
#include <string>
#include <vector>

namespace Maho::PhysicsDetail
{
constexpr std::uint32_t KNone = UINT32_MAX;

struct FBody
{
    FPhysicsBodyDesc Desc{};
    std::uint32_t Generation = 1;
    std::uint32_t NextFree = KNone;
    std::uint32_t ActiveIndex = KNone;
    bool Active = false;
    float InvMass = 0;
    FVec3 LocalInvInertia{};
    std::array<FVec3, 3> Axes{};
    FAabb3 Bounds{};

    void UpdateBounds() noexcept;
    [[nodiscard]] FVec3 InverseInertia(FVec3 Momentum) const noexcept;
    void Impulse(FVec3 Value, FVec3 Lever) noexcept;
};

struct FConstraint
{
    FVec3 LeverA{};
    FVec3 LeverB{};
    FVec3 FrictionImpulse{};
    float NormalMass = 0;
    float TargetSpeed = 0;
    float Friction = 0;
};

class FWorld final : public IPhysicsWorld
{
public:
    FWorld(const FPhysicsWorldDesc& Desc, std::uint64_t Id);
    std::string_view GetName() const noexcept override { return Name; }
    ESpaceDimType GetDimension() const noexcept override { return Settings.Dimension; }
    double GetFixedDeltaTime() const noexcept override { return Settings.FixedDeltaTime; }
    std::size_t GetBodyCount() const noexcept override { return Active.size(); }
    FPhysicsBodyHandle CreateBody(const FPhysicsBodyDesc& Desc) noexcept override;
    bool DestroyBody(FPhysicsBodyHandle Handle) noexcept override;
    bool GetBodyState(FPhysicsBodyHandle Handle, FPhysicsBodyState& Out) const noexcept override;
    bool SetBodyState(FPhysicsBodyHandle Handle, const FPhysicsBodyState& State) noexcept override;
    bool ApplyImpulse(FPhysicsBodyHandle Handle, const FVec3& Impulse) noexcept override;
    bool ApplyImpulseAtPoint(FPhysicsBodyHandle Handle, const FVec3& Impulse,
        const FVec3& WorldPoint) noexcept override;
    bool Step(double Delta) noexcept override;
    bool ShiftOrigin(const FVec3d& Delta) noexcept override;
    bool Raycast(const FRay3& Ray, FPhysicsRaycastHit& Out, std::uint64_t Mask) const noexcept override;
    std::span<const FPhysicsContact> GetContacts() const noexcept override { return Contacts; }
    std::span<const FPhysicsOverlapPair> GetOverlaps() const noexcept override;
    FPhysicsOverlapCursor GetOverlapCursor() const noexcept override { return {WorldId, Sequence}; }
    FPhysicsOverlapRead ReadOverlapEvents(FPhysicsOverlapCursor& Cursor,
        std::span<FPhysicsOverlapEvent> Output) const noexcept override;

private:
    [[nodiscard]] bool Valid(FPhysicsBodyHandle Handle) const noexcept;
    [[nodiscard]] bool Accepts(const FPhysicsBodyDesc& Desc) const noexcept;
    [[nodiscard]] bool Integrate(float Dt) noexcept;
    [[nodiscard]] bool Solve() noexcept;
    using FPairs = std::vector<FPhysicsOverlapPair>;
    void FindContacts(FPairs& Sample);
    bool StageOverlaps(std::uint32_t SubStep);
    bool CommitOverlaps();
    void EndOverlaps(FPhysicsBodyHandle Handle) noexcept;
    void IndexOverlaps() const noexcept;

    std::string Name;
    FPhysicsWorldDesc Settings;
    const std::uint64_t WorldId;
    const bool Planar;
    std::uint32_t FreeHead = KNone;
    std::vector<FBody> Bodies;
    std::vector<std::uint32_t> Active;
    std::vector<FPhysicsBodyState> Backup;
    std::vector<FPhysicsContact> Contacts;
    std::vector<FPhysicsContact> Pending;
    std::vector<FConstraint> Constraints;

    // Never mutate the published pairs or history while a step can still fail.
    std::array<FPairs, 2> Samples;
    std::vector<FPhysicsOverlapEvent> Staged;
    std::vector<FPhysicsOverlapEvent> History;
    std::uint64_t Steps = 0, Sequence = 0, StagedCount = 0;

    // Two intrusive next indices per pair. Retire only incident pairs when
    // unloading a partition. Compact once on the next observation or step.
    struct FLinks { std::size_t NextA, NextB; };
    mutable FPairs Pairs;
    mutable std::vector<FLinks> Links;
    mutable std::vector<std::size_t> Heads;
    mutable bool Retired = false;
};
}
