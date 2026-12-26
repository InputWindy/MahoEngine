// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <GameplayFramework/IGameplayFeature.h>
#include <RenderComponent/RenderComponents.h>
#include <RenderScene/RenderSceneTypes.h>

#include <cstddef>
#include <memory>

namespace Maho::Gameplay
{
struct FRenderFeatureStats
{
    // Distinct candidates and submitted keys in the last successful tick.
    // ECS stamps whole chunks. The scene may discard unchanged upserts.
    std::size_t LastVisitedEntities = 0;
    std::size_t LastUpserts = 0;
    std::size_t LastRemovals = 0;
};

/// One render scene per attachment. All methods run on the gameplay driver.
/// Produce the dimension's world transforms before this tick (Scene runs at 10).
/// Entities without a world transform and inactive partitions contribute no proxies.
/// Missing bounds use the world position. Sorting overrides the 2.5D floor layer.
/// Reacquire writable ECS pointers/columns for every write phase. An old pointer
/// written after extraction would bypass the registry's change stamp.
template <ESpaceDimType Dim>
class TRenderFeature final : public IGameplayFeature
{
public:
    TRenderFeature() noexcept;
    ~TRenderFeature() override;
    TRenderFeature(const TRenderFeature&) = delete;
    TRenderFeature& operator=(const TRenderFeature&) = delete;

    std::string_view GetName() const noexcept override { return "Render"; }
    const void* GetExclusiveKey() const noexcept override { return TypeToken<TRenderFeature>(); }
    std::int32_t GetOrder() const noexcept override { return 100; }
    bool OnAttach(const FGameplayContext& Context) override;
    void OnTick(const FGameplayTickContext& Context) override;
    void OnDetach(const FGameplayContext& Context) noexcept override;

    /// Empty before first success and after detach. Copies own immutable data and
    /// can be passed to multiple graphs. A rejected update preserves the last snapshot.
    [[nodiscard]] FRenderSceneSnapshot Snapshot() const noexcept;
    [[nodiscard]] const FRenderFeatureStats& GetStats() const noexcept { return Stats; }

private:
    struct FState;
    std::unique_ptr<FState> State;
    FRenderFeatureStats Stats;
};
} // namespace Maho::Gameplay
