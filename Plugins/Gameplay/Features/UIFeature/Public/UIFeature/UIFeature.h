// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <GameplayFramework/IGameplayFeature.h>
#include <GameplayFramework/ComponentObservation.h>
#include <UI/UI.h>
#include <UIComponent/UIComponent.h>

namespace Maho
{
/// Each attached world owns its own UI context. Update before gameplay actions,
/// once per positive-delta logical tick, irrespective of fixed steps or render count.
/// Register views after initialization. Only the driver may change update options.
class FUIFeature final : public IGameplayFeature
{
public:
    std::string_view GetName() const noexcept override { return "UI"; }
    std::int32_t GetOrder() const noexcept override { return -1000; }
    const void* GetExclusiveKey() const noexcept override { return TypeToken<FUIFeature>(); }
    bool OnAttach(const FGameplayContext& Context) override;
    void OnBeginFrame(const FGameplayTickContext& Context) override;
    void OnDetach(const FGameplayContext& Context) noexcept override;

    [[nodiscard]] FUIViews& Views() noexcept { return UI; }
    [[nodiscard]] const FUIViews& Views() const noexcept { return UI; }
    void SetOptions(const FUIUpdateOptions& Options);
    [[nodiscard]] std::size_t GetLastVisitedOwners() const noexcept { return VisitedOwners; }

private:
    FUIContext UI;
    IECSRegistry* Registry = nullptr;
    std::vector<std::uint64_t> VisibleKeys;
    FComponentObservation Owners;
    std::size_t VisitedOwners = 0;
    std::string Scope = "Default";
    FUIUpdateOptions Settings{};
};
} // namespace Maho
