// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <GameplayFramework/IGameplayFeature.h>
#include <RenderComponent/RenderComponents.h>
#include <RenderScene/RenderSceneTypes.h>

#include <concepts>
#include <cstddef>
#include <memory>
#include <type_traits>
#include <variant>

namespace Maho { template <ESpaceDimType> class TSceneFeature; }

namespace Maho::Gameplay
{
// Type tags only. The same list selects the binding table and dispatches ECS
// reads/writes without copying a component or holding an ECS pointer.
using FMeshComponentKind = std::variant<std::type_identity<FStaticMeshComponent>,
    std::type_identity<FSkeletalMeshComponent>, std::type_identity<FFoliageComponent>,
    std::type_identity<FHLODComponent>, std::type_identity<FInstancedStaticMeshComponent>,
    std::type_identity<FDynamicMeshComponent>, std::type_identity<FSplineMeshComponent>>;

template <typename T>
concept CMeshComponent = std::constructible_from<FMeshComponentKind, std::type_identity<T>>;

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
    bool SupportsReplay() const noexcept override { return true; }
    std::span<const FGameplayPrerequisite> GetPrerequisites() const noexcept override
    {
        static const FGameplayPrerequisite Inputs[] = {{TypeToken<TSceneFeature<Dim>>(), false}};
        return Inputs;
    }
    bool OnAttach(const FGameplayContext& Context) override;
    void OnTick(const FGameplayTickContext& Context) override;
    void OnDetach(const FGameplayContext& Context) noexcept override;

    // Driver only. Join conflicting ECS producers before access. Overrides
    // are logical slot numbers, independent of LOD and section order. An empty
    // set restores all asset defaults. Missing entities/components reject edits.
    template <CMeshComponent T>
    [[nodiscard]] FMeshMaterialOverrides GetMaterials(FEntity Entity) const noexcept
    {
        return ReadMaterials(Entity, std::type_identity<T>{});
    }

    template <CMeshComponent T>
    [[nodiscard]] bool SetMaterials(FEntity Entity, const FMeshMaterialOverrides& Values) noexcept
    {
        return WriteMaterials(Entity, std::type_identity<T>{}, Values);
    }

    template <CMeshComponent T>
    [[nodiscard]] bool SetMaterial(FEntity Entity, std::uint32_t Slot, FAssetGuid Id) noexcept
    {
        auto Values = GetMaterials<T>(Entity);
        return Values.SetMaterial(Slot, Id) && SetMaterials<T>(Entity, Values);
    }

    template <CMeshComponent T>
    [[nodiscard]] bool ClearMaterial(FEntity Entity, std::uint32_t Slot) noexcept
    {
        auto Values = GetMaterials<T>(Entity);
        return Values.ClearMaterial(Slot) && SetMaterials<T>(Entity, Values);
    }

    /// Empty before first success and after detach. Copies own immutable data and
    /// can be passed to multiple graphs. A rejected update preserves the last snapshot.
    [[nodiscard]] FRenderSceneSnapshot Snapshot() const noexcept;
    [[nodiscard]] const FRenderFeatureStats& GetStats() const noexcept { return Stats; }

private:
    FMeshMaterialOverrides ReadMaterials(FEntity Entity, FMeshComponentKind Kind) const noexcept;
    bool WriteMaterials(FEntity Entity, FMeshComponentKind Kind, const FMeshMaterialOverrides& Values) noexcept;
    struct FState;
    std::unique_ptr<FState> State;
    FRenderFeatureStats Stats;
};
} // namespace Maho::Gameplay
