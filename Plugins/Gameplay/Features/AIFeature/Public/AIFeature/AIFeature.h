// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <AI/IAI.h>
#include <AIComponent/AIComponent.h>
#include <GameplayFramework/ComponentBindings.h>
#include <GameplayFramework/IGameplayFeature.h>

#include <memory>

namespace Maho
{

/// Single driver, one feature per world. Settings supply limits only. The framework provides
/// world name and dimension. Register programs after attachment. Detach releases all registrations
/// and instances. Inactive partitions release instances and restart them on reactivation.
class FAIFeature final : public IGameplayFeature
{
public:
    explicit FAIFeature(const FAIWorldDesc& Limits = {});
    ~FAIFeature() override;
    FAIFeature(const FAIFeature&) = delete;
    FAIFeature& operator=(const FAIFeature&) = delete;

    std::string_view GetName() const noexcept override { return "AI"; }
    const void* GetExclusiveKey() const noexcept override { return TypeToken<FAIFeature>(); }
    std::int32_t GetOrder() const noexcept override { return -40; }
    bool SupportsReplay() const noexcept override { return Settings.ThinkBudgetMs == 0; }
    bool OnAttach(const FGameplayContext& Context) override;
    void OnDetach(const FGameplayContext& Context) noexcept override;
    void OnTick(const FGameplayTickContext& Context) override;

    /// Borrow only while attached. The feature alone owns the world and advances its clock.
    [[nodiscard]] IAIWorld* GetWorld() const noexcept;
    /// Driver-only after synchronizing ECS access. Returns false without writing Out when
    /// inactive, unbound or an edit is not yet synchronized. On success HasConsumedFacts()
    /// distinguishes FIFO backlog from evaluated input. Managed agents are read-only.
    [[nodiscard]] bool GetDecision(FEntity Entity, FAIDecision& Out) const noexcept;
    [[nodiscard]] FComponentSyncStats GetLastSyncStats() const noexcept;
    [[nodiscard]] bool RegisterProgram(FAssetGuid Id, std::span<const FAIStateDesc> States) noexcept;
    [[nodiscard]] bool UnregisterProgram(FAssetGuid Id) noexcept;

private:
    struct FState;
    FAIWorldDesc Settings;
    std::unique_ptr<FState> State;
};

} // namespace Maho
