// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <AIComponent/AIComponent.h>
#include <AIPerceptionComponent/AIPerceptionComponent.h>
#include <GameplayFramework/IGameplayFeature.h>

#include <functional>
#include <memory>
#include <vector>

namespace Maho
{
/// Synchronous, read-only driver callbacks. Use one consistent published snapshot.
/// Do not reenter the feature, mutate ECS or retain the output vector.
struct FAIPerceptionSources
{
    /// Optional broad phase. Append packed entity handles to an empty vector. The center
    /// is relative to the published origin. Return false on failure, true for an empty area.
    std::function<bool(FEntity, const FVec3&, float, std::vector<std::uint64_t>&)> Query;
    /// Optional visibility filter on (observer, candidate). False means occluded.
    std::function<bool(FEntity, FEntity)> Visible;
};

struct FAIPerceptionStats
{
    std::size_t Sensors = 0;
    std::size_t Candidates = 0;
    std::size_t VisibilityChecks = 0;
    std::size_t Hits = 0;
    std::size_t FactWrites = 0;
};

/// Optional producer for FAIAgentComponent. Reads the last published world transforms.
/// Uses an ECS target snapshot unless a spatial query or frozen candidate list is supplied.
class FAIPerceptionFeature final : public IGameplayFeature
{
public:
    FAIPerceptionFeature();
    ~FAIPerceptionFeature() override;
    FAIPerceptionFeature(const FAIPerceptionFeature&) = delete;
    FAIPerceptionFeature& operator=(const FAIPerceptionFeature&) = delete;

    std::string_view GetName() const noexcept override { return "AIPerception"; }
    const void* GetExclusiveKey() const noexcept override { return TypeToken<FAIPerceptionFeature>(); }
    std::int32_t GetOrder() const noexcept override { return -41; }
    bool SupportsReplay() const noexcept override;
    bool OnAttach(const FGameplayContext& Context) override;
    void OnDetach(const FGameplayContext& Context) noexcept override;
    void OnTick(const FGameplayTickContext& Context) override;

    /// Driver only, between ticks while attached. Captures are released on replacement or detach.
    [[nodiscard]] bool SetSources(FAIPerceptionSources Sources) noexcept;
    /// Work performed on the last tick, or zero after failure, detach or a cache hit.
    [[nodiscard]] FAIPerceptionStats GetLastStats() const noexcept;

private:
    struct FState;
    std::unique_ptr<FState> State;
};
} // namespace Maho
