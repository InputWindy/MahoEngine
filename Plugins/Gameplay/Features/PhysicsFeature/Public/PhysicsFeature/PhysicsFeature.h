// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <GameplayFramework/IGameplayFeature.h>
#include <Physics/IPhysics.h>
#include <PhysicsComponent/PhysicsComponents.h>

#include <unordered_map>
#include <vector>

namespace Maho
{

/// Driver-thread feature. Physics owns the pose of active root entities carrying both components
/// and TLocalTransformComponent<Dim>. Use FRigidBodyInputComponent for bound pose and velocity
/// overrides. Edits apply before the next fixed step, or at OnTick when no fixed step runs.
/// Stepping also advances unbound bodies.
class FPhysicsFeature final : public IGameplayFeature
{
public:
    FPhysicsFeature() = default;
    explicit FPhysicsFeature(std::uint32_t InOverlapEventCapacity) noexcept
        : OverlapEventCapacity(InOverlapEventCapacity) {}
    FPhysicsFeature(const FPhysicsFeature&) = delete;
    FPhysicsFeature& operator=(const FPhysicsFeature&) = delete;

    std::string_view GetName() const noexcept override { return "Physics"; }
    std::int32_t GetOrder() const noexcept override { return -50; }
    bool SupportsReplay() const noexcept override { return true; }
    const void* GetExclusiveKey() const noexcept override { return TypeToken<FPhysicsFeature>(); }
    bool RequiresFixedStep() const noexcept override { return true; }
    bool OnAttach(const FGameplayContext& Context) override;
    bool OnOriginShift(const FVec3d& Delta) noexcept override;
    void OnFixedTick(const FGameplayTickContext& Context) override;
    void OnTick(const FGameplayTickContext& Context) override;
    void OnDetach(const FGameplayContext& Context) noexcept override;

    /// Borrow until detach. ApplyImpulse[AtPoint] is immediate. Step, shift, SetBodyState
    /// on managed bodies and their destruction belong to this feature.
    [[nodiscard]] IPhysicsWorld* GetWorld() const noexcept { return World; }
    /// Re-query after any ECS or configuration change. A replacement body has a different handle.
    [[nodiscard]] FPhysicsBodyHandle GetBody(FEntity Entity) const noexcept;
    /// Historical identity including a retired generation, or invalid for direct bodies.
    /// For live access also require GetBody(Entity) == Endpoint.Handle after synchronization.
    [[nodiscard]] FEntity GetOverlapEntity(const FPhysicsOverlapBody& Endpoint) const noexcept
    {
        if (!World || Endpoint.UserTag != EntityTag || Endpoint.Handle.World != World->GetOverlapCursor().World)
            return {};
        return FEntity::Unpack(Endpoint.UserData);
    }
    /// Totals for this tick, including all catch-up steps. Candidate rows come
    /// from dirty input chunks. Readbacks exclude static bodies and direct users.
    [[nodiscard]] std::size_t GetLastCandidateCount() const noexcept { return LastCandidates; }
    [[nodiscard]] std::size_t GetLastReadbackCount() const noexcept { return LastReadbacks; }

private:
    static constexpr std::uint8_t EntityTag = 1;
    std::uint32_t OverlapEventCapacity = KDefaultOverlapEventCapacity;
    struct FBinding
    {
        FPhysicsBodyHandle Handle{};
        FRigidBodyComponent Body{};
        FColliderComponent Collider{};
        FRigidBodyPose PublishedPose{};
        FVec3 Position{}; // Backend-relative position before the next step.
        std::size_t MovingIndex = NotMoving;
    };
    static constexpr std::size_t NotMoving = static_cast<std::size_t>(-1);
    using FBodyMap = std::unordered_map<FEntity, FBinding, FEntityHasher>;
    void RemoveMoving(FBinding& Binding) noexcept;
    template <ESpaceDimType Dim> bool Sync(const FGameplayTickContext& Context, bool bStep);
    void Run(const FGameplayTickContext& Context, bool bStep);

    TServiceLease<IPhysicsService> Service;
    IPhysicsWorld* World = nullptr;
    IECSRegistry* Registry = nullptr;
    const void* LocalTransformType = nullptr;
    FBodyMap Bodies;
    // Pointers to map elements survive rehash. Unlink before erasing an element.
    std::vector<FBodyMap::value_type*> Moving;
    std::uint64_t LastVersion = 0;
    std::uint64_t LastVisibility = 0;
    std::uint64_t Lifecycle = 0;
    std::size_t LastCandidates = 0;
    std::size_t LastReadbacks = 0;
};

} // namespace Maho
