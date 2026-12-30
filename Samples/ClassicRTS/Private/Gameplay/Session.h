#pragma once
#include "Model/Match.h"
#include <ScriptFeature/GameplayScripts.h>
#include <memory>
#include <span>

namespace Maho::Skirmish
{
struct FMatchTraits : TGameplayTraits<ESpaceDimType::Space2D>
{
    static constexpr bool bUseFixedStep = true;
    static constexpr double DefaultFixedDt = 1.0 / 45.0;
};
class FBattleFeature;

// The order joins Pending immediately after Frame and before the next fixed step.
// Equal frame numbers preserve dispatch order, including an uncommitted last frame.
struct FPlayerOrder
{
    int Frame{};
    FCommand Order;
};

// The VM, command buffer and ECS belong to one match. Replaying a match constructs a new session.
class FSession final
{
  public:
    FSession(const FCatalog& Catalog, const FOptions& Options, std::string_view Source);
    void Send(FCommand Order);
    void Step();
    const FView& View() const { return Snapshot; }
    const FOptions& Settings() const { return Options; }
    std::span<const FPlayerOrder> Orders() const { return Journal; }

  private:
    void Publish();
    // A load may prepare a different map while the current match is still live.
    // Queued impacts retain pointers into this catalog for the world's lifetime.
    const FCatalog Catalog;
    const FOptions Options;
    std::vector<FPlayerOrder> Journal;
    FView Snapshot;
    std::vector<FCommand> Pending;
    FGameplayScripts Scripts;
    TGameplayFramework<ESpaceDimType::Space2D, FMatchTraits> Game;
    FBattleFeature* Battle{};
};
} // namespace Maho::Skirmish
