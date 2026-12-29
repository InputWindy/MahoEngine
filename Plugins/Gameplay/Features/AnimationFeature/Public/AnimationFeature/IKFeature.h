// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <AnimationFeature/AnimationFeature.h>
#include <GameplayFramework/GameplayFramework.h>
#include <IK/IK.h>
#include <IKComponent/IKComponent.h>

#include <array>
#include <memory>
#include <utility>
#include <vector>

namespace Maho
{
struct FIKPose
{
    FIKTargetComponent Target{};
    FAssetGuid Clip{};
    FAssetGuid Pose{}; // Scene-local, includes ECS generation.
    std::uint64_t Revision = 0;
    FIKResult Result{};
    std::vector<FAnimBonePose> Local;
    std::vector<FMat4> Model;
    std::vector<std::array<float, 16>> Skin; // Empty for gameplay-only goals.
};
using FIKSnapshot = std::shared_ptr<const FIKPose>;

struct FIKStats
{
    std::size_t Candidates = 0;
    std::size_t Solved = 0;
    std::size_t MeshWrites = 0;
};

/// Single driver. Game and the exact Animation producer must outlive the
/// attachment. The producer keeps the unmodified sampled pose. IK publishes
/// the corrected pose and, on request, owns the manual mesh pose fields.
class FIKFeature final : public IGameplayFeature
{
public:
    template<ESpaceDimType Dim, typename Traits>
    FIKFeature(const TGameplayFramework<Dim, Traits>& Game, FAnimationFeature& Animation,
        std::unique_ptr<IIKSolver> Solver = CreateIKSolver())
        : FIKFeature(&Game, Animation, std::move(Solver),
            [](const void* Host, const FAnimationFeature& Producer, const IECSRegistry* Registry) noexcept
            {
                return static_cast<const TGameplayFramework<Dim, Traits>*>(Host)->IsAttached(Producer, Registry);
            }) {}
    ~FIKFeature() override;
    FIKFeature(const FIKFeature&) = delete;
    FIKFeature& operator=(const FIKFeature&) = delete;

    std::string_view GetName() const noexcept override { return "IK"; }
    const void* GetExclusiveKey() const noexcept override { return TypeToken<FIKFeature>(); }
    std::int32_t GetOrder() const noexcept override { return 0; }
    bool SupportsReplay() const noexcept override { return true; }
    std::span<const FGameplayPrerequisite> GetPrerequisites() const noexcept override
    {
        static const FGameplayPrerequisite Required[]{{TypeToken<FAnimationFeature>()}};
        return Required;
    }
    bool OnAttach(const FGameplayContext& Context) override;
    void OnTick(const FGameplayTickContext& Context) override;
    bool CanDetachExternal() const noexcept override;
    void OnDetach(const FGameplayContext& Context) noexcept override;

    /// Register IK clips here once. This also registers the clip on Animation.
    /// Only unregister these IDs through this feature.
    [[nodiscard]] bool RegisterClip(FAssetGuid Id, const FAnimClipDesc& Desc) noexcept;
    [[nodiscard]] bool UnregisterClip(FAssetGuid Id) noexcept;
    /// Driver only, after synchronized producers. Returns empty for stale inputs.
    /// Retained snapshots are immutable and independent of the world.
    [[nodiscard]] FIKSnapshot GetPose(FEntity Entity) const noexcept;
    [[nodiscard]] FIKStats GetLastStats() const noexcept;
    static constexpr std::uint64_t PoseNamespace = 0x494b504f53450001ULL;

private:
    using FAttached = bool (*)(const void*, const FAnimationFeature&, const IECSRegistry*) noexcept;
    FIKFeature(const void*, FAnimationFeature&, std::unique_ptr<IIKSolver>, FAttached);
    struct FState;
    const void* Host;
    FAnimationFeature& Producer;
    std::unique_ptr<IIKSolver> Backend;
    FAttached Attached;
    std::unique_ptr<FState> State;
};
} // namespace Maho
