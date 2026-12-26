// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <GameplayFramework/IGameplayFeature.h>
#include <Navigation/INavigation.h>
#include <NavigationComponent/NavigationComponents.h>

#include <unordered_map>

namespace Maho
{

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
    const void* GetExclusiveKey() const noexcept override { return TypeToken<FNavigationFeature>(); }
    bool OnAttach(const FGameplayContext& Context) override;
    bool OnOriginShift(const FVec3d& Delta) noexcept override;
    void OnTick(const FGameplayTickContext& Context) override;
    void OnDetach(const FGameplayContext& Context) noexcept override;

    /// Borrow until detach. Publish surfaces/obstacles in current origin-relative coordinates.
    [[nodiscard]] INavWorld* GetWorld() const noexcept { return World; }
    /// Last evaluated path in absolute coordinates. Borrow until next update, shift or detach.
    [[nodiscard]] const FNavPathResult* GetPath(FEntity Entity) const;
    [[nodiscard]] std::size_t GetLastQueryCount() const noexcept { return LastQueryCount; }

private:
    struct FRequest
    {
        FVec3d Start{};
        FVec3d Goal{};
        std::uint64_t AreaMask = 0;
        std::uint64_t RequestId = 0;
        FNavPathResult Path;
        bool bSeen = false;
    };
    template <ESpaceDimType Dim> bool Sync(const FGameplayTickContext& Context);

    TServiceLease<INavigationService> Service;
    INavWorld* World = nullptr;
    IECSRegistry* Registry = nullptr;
    const void* LocalTransformType = nullptr;
    std::unordered_map<FEntity, FRequest, FEntityHasher> Requests;
    std::uint64_t LastVersion = 0;
    std::uint64_t LastRevision = 0;
    std::size_t LastQueryCount = 0;
};

} // namespace Maho
