// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <Animation/IAnimation.h>
#include <AnimationComponent/AnimationComponent.h>
#include <GameplayFramework/ComponentBindings.h>
#include <GameplayFramework/IGameplayFeature.h>

#include <memory>

namespace Maho
{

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
    /// Driver-only. Requires synchronized ECS access and a completed feature tick.
    /// Rejects unsynchronized playback edits without writing either output.
    [[nodiscard]] bool CopyPose(FEntity Entity, std::span<FAnimBonePose> Local,
        std::span<FMat4> Model = {}) const noexcept;

private:
    struct FState;
    FAnimWorldDesc Settings;
    std::unique_ptr<FState> State;
};

} // namespace Maho
