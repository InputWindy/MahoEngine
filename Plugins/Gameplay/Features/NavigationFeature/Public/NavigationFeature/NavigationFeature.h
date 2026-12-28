// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <GameplayFramework/IGameplayFeature.h>
#include <Navigation/INavigation.h>
#include <NavigationComponent/NavigationComponents.h>

#include <unordered_map>

namespace Maho
{

class FPhysicsFeature;

/// The request that produced Path, including unsuccessful evaluated routes.
/// RequestId belongs to the entity. Path.Revision belongs to the navigation world.
struct FNavPathSample
{
    FVec3d Start{};
    FVec3d Goal{};
    std::uint64_t AreaMask = 0;
    std::uint64_t RequestId = 0;
    FNavPathResult Path;

    [[nodiscard]] bool Matches(const FVec3d& Position, const FNavAgentComponent& Input) const noexcept
    {
        return Start == Position && Goal == Input.Goal && AreaMask == Input.AreaMask && RequestId == Input.RequestId;
    }
};

/// Driver-thread route queries for active root entities with TLocalTransformComponent<Dim>.
/// The backend owns surface data. Each world retains its own path results.
class FNavigationFeature final : public IGameplayFeature
{
public:
    FNavigationFeature() = default;
    FNavigationFeature(const FNavigationFeature&) = delete;
    FNavigationFeature& operator=(const FNavigationFeature&) = delete;

    std::string_view GetName() const noexcept override { return "Navigation"; }
    std::int32_t GetOrder() const noexcept override { return -30; }
    bool SupportsReplay() const noexcept override { return true; }
    const void* GetExclusiveKey() const noexcept override { return TypeToken<FNavigationFeature>(); }
    std::span<const FGameplayPrerequisite> GetPrerequisites() const noexcept override
    {
        // A project may own the starting pose. When Physics is present its
        // zero-step overrides must be published before sampling route origins.
        static const FGameplayPrerequisite Inputs[] = {{TypeToken<FPhysicsFeature>(), false}};
        return Inputs;
    }
    bool OnAttach(const FGameplayContext& Context) override;
    bool OnOriginShift(const FVec3d& Delta) noexcept override;
    void OnTick(const FGameplayTickContext& Context) override;
    void OnDetach(const FGameplayContext& Context) noexcept override;

    /// Borrow until detach. Publish surfaces/obstacles in current origin-relative coordinates.
    [[nodiscard]] INavWorld* GetWorld() const noexcept { return World; }
    /// Exact current request only. Both reads use absolute coordinates and require synchronized
    /// ECS access. Borrow until the next input/structure edit, map update, tick, shift or detach.
    [[nodiscard]] const FNavPathResult* GetPath(FEntity Entity) const;
    /// Explicitly allow an earlier request for the same active root and map revision.
    [[nodiscard]] const FNavPathSample* GetLastPath(FEntity Entity) const;
    [[nodiscard]] std::size_t GetLastQueryCount() const noexcept { return LastQueryCount; }
    /// Rows examined after filtering dirty input chunks, before testing exact requests.
    [[nodiscard]] std::size_t GetLastCandidateCount() const noexcept { return LastCandidates; }

private:
    template <ESpaceDimType Dim> bool Sync(const FGameplayTickContext& Context);
    [[nodiscard]] const FNavPathSample* ReadPath(FEntity Entity, bool RequireCurrent) const;

    TServiceLease<INavigationService> Service;
    INavWorld* World = nullptr;
    IECSRegistry* Registry = nullptr;
    bool Published = false;
    std::unordered_map<FEntity, FNavPathSample, FEntityHasher> Requests;
    std::uint64_t LastVersion = 0;
    std::uint64_t LastRevision = 0;
    std::uint64_t LastVisibility = 0;
    std::uint64_t Lifecycle = 0;
    std::size_t LastCandidates = 0;
    std::size_t LastQueryCount = 0;
};

} // namespace Maho
