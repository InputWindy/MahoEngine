// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <Animation/IAnimation.h>
#include <AnimationComponent/AnimationComponent.h>
#include <GameplayFramework/ComponentBindings.h>
#include <GameplayFramework/IGameplayFeature.h>

#include <cmath>
#include <memory>

namespace Maho
{

/// Borrow only until the next feature mutation. The instance and revision
/// together identify one pose, including across partition retirement.
struct FAnimSkinSample
{
    FAnimInstanceHandle Instance{};
    std::uint64_t Revision = 0;
    std::span<const FMat4> InverseBind;

    /// Both inverse binds and final skin matrices must be finite affine
    /// transforms with an invertible linear part for normal transformation.
    [[nodiscard]] static bool IsValidMatrix(const FMat4& Matrix) noexcept
    {
        const auto& M = Matrix.M;
        if (M[3] != 0 || M[7] != 0 || M[11] != 0 || M[15] != 1) { return false; }
        const FVec3 X{M[0], M[1], M[2]}, Y{M[4], M[5], M[6]}, Z{M[8], M[9], M[10]};
        const float Det = X.Dot(Y.Cross(Z));
        return std::isfinite(Det) && Det != 0 && FVec3{M[12], M[13], M[14]}.IsFinite();
    }
};

/// Single driver, one feature per world. Settings supply limits only. The framework provides
/// world name and dimension. Register clips after attachment. Detach releases all registrations
/// and instances. Inactive partitions release instances and restart them on reactivation.
class FAnimationFeature final : public IGameplayFeature
{
public:
    explicit FAnimationFeature(const FAnimWorldDesc& Limits = {});
    ~FAnimationFeature() override;
    FAnimationFeature(const FAnimationFeature&) = delete;
    FAnimationFeature& operator=(const FAnimationFeature&) = delete;

    std::string_view GetName() const noexcept override { return "Animation"; }
    const void* GetExclusiveKey() const noexcept override { return TypeToken<FAnimationFeature>(); }
    std::int32_t GetOrder() const noexcept override { return -20; }
    bool SupportsReplay() const noexcept override { return true; }
    bool OnAttach(const FGameplayContext& Context) override;
    void OnDetach(const FGameplayContext& Context) noexcept override;
    void OnTick(const FGameplayTickContext& Context) override;

    /// Borrow only while attached. The feature alone owns the world and advances its clock.
    [[nodiscard]] IAnimationWorld* GetWorld() const noexcept;
    [[nodiscard]] FComponentSyncStats GetLastSyncStats() const noexcept;
    [[nodiscard]] bool RegisterClip(FAssetGuid Id, const FAnimClipDesc& Clip) noexcept;
    [[nodiscard]] bool UnregisterClip(FAssetGuid Id) noexcept;
    /// Preview a clip, loop or Request change against a synchronized, live
    /// instance. Does not reserve the target or write to the component.
    [[nodiscard]] bool CanSwitchClip(FEntity Entity, const FAnimationComponent& Next) const noexcept;
    /// Driver-only. Requires synchronized ECS access and a completed feature tick.
    /// Rejects unsynchronized playback edits without writing either output.
    [[nodiscard]] bool CopyPose(FEntity Entity, std::span<FAnimBonePose> Local,
        std::span<FMat4> Model = {}) const noexcept;
    /// Same synchronization requirements as CopyPose. Requires this exact world
    /// and the mesh's nonempty skeleton ID. Empty on mismatch or stale input.
    [[nodiscard]] FAnimSkinSample GetSkinSample(const IECSRegistry& Registry, FEntity Entity,
        FAssetGuid Skeleton) const noexcept;

private:
    struct FState;
    FAnimWorldDesc Settings;
    std::unique_ptr<FState> State;
};

} // namespace Maho
