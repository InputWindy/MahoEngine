// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <GameplayFramework/IGameplayFeature.h>
#include <Physics/IPhysics.h>
#include <PhysicsComponent/PhysicsComponents.h>

#include <unordered_map>

namespace Maho
{

/// Driver-thread feature. Physics owns the pose of active root entities carrying both components
/// and TLocalTransformComponent<Dim>. Edits apply before the next fixed step. A frame with no
/// fixed step still reconciles lifetime and configuration. Stepping also advances unbound bodies.
class FPhysicsFeature final : public IGameplayFeature
{
public:
    FPhysicsFeature() = default;
    FPhysicsFeature(const FPhysicsFeature&) = delete;
    FPhysicsFeature& operator=(const FPhysicsFeature&) = delete;

    std::string_view GetName() const noexcept override { return "Physics"; }
    std::int32_t GetOrder() const noexcept override { return -50; }
    const void* GetExclusiveKey() const noexcept override { return TypeToken<FPhysicsFeature>(); }
    bool RequiresFixedStep() const noexcept override { return true; }
    bool OnAttach(const FGameplayContext& Context) override;
    bool OnOriginShift(const FVec3d& Delta) noexcept override;
    void OnFixedTick(const FGameplayTickContext& Context) override;
    void OnTick(const FGameplayTickContext& Context) override;
    void OnDetach(const FGameplayContext& Context) noexcept override;

    /// Borrow until detach. Step, shift, and managed-body destruction belong to this feature.
    [[nodiscard]] IPhysicsWorld* GetWorld() const noexcept { return World; }
    /// Re-query after any ECS or configuration change. A replacement body has a different handle.
    [[nodiscard]] FPhysicsBodyHandle GetBody(FEntity Entity) const noexcept;

private:
    struct FBinding
    {
        FPhysicsBodyHandle Handle{};
        FRigidBodyComponent Body{};
        FColliderComponent Collider{};
        FVec3 Position{};
        FQuat Rotation{};
        bool bSeen = false;
    };
    template <ESpaceDimType Dim> bool Sync(const FGameplayTickContext& Context, bool bStep);
    void Run(const FGameplayTickContext& Context, bool bStep);

    TServiceLease<IPhysicsService> Service;
    IPhysicsWorld* World = nullptr;
    IECSRegistry* Registry = nullptr;
    const void* LocalTransformType = nullptr;
    std::unordered_map<FEntity, FBinding, FEntityHasher> Bodies;
    std::uint64_t LastVersion = 0;
    bool bHasMovingBodies = false;
};

} // namespace Maho
