// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <RenderFeature/RenderFeature.h>

#include <algorithm>
#include <array>
#include <limits>
#include <unordered_map>

namespace Maho::Gameplay
{
// Keep authored overrides with the world, including sleeping partitions and
// temporarily detached render features. The render scene holds only frozen values.
class FMeshMaterialBindings final : public IGameplaySubmodule
{
    struct FRecord
    {
        FAssetGuid Mesh;
        std::uint64_t Key;
        FMeshMaterialOverrides Overrides;

        template <CMeshComponent T>
        bool Matches(const T* Component) const noexcept
        {
            return Component && Component->Mesh == Mesh && Component->MaterialKey.Value == Key;
        }
    };
    using FMap = std::unordered_map<FEntity, FRecord, FEntityHasher>;
    std::array<FMap, std::variant_size_v<FMeshComponentKind>> Maps;
    std::uint64_t Serial = 0;

    template <CMeshComponent T>
    static constexpr std::size_t Index = FMeshComponentKind{std::type_identity<T>{}}.index();

public:
    template <CMeshComponent T>
    void Prune(const IECSRegistry& Registry, const std::vector<FEcsLifecycleEvent>& Events, bool Rescan)
    {
        auto& Values = Maps[Index<T>];
        if (Values.empty()) { return; }
        if (Rescan)
        {
            std::erase_if(Values, [&](const auto& Row)
            {
                return !Row.second.Matches(Registry.GetComponentConst<T>(Row.first));
            });
            return;
        }
        for (const auto& Event : Events)
        {
            if (Event.EventType == EEcsLifecycleEventType::EntityDestroyed || Event.ComponentTypeId == TypeToken<T>())
            {
                (void)ReconcileInstance(Event.Entity, Registry.GetComponentConst<T>(Event.Entity));
            }
        }
    }

    std::string_view GetName() const noexcept override { return "MeshMaterials"; }
    bool Empty() const noexcept
    {
        return std::all_of(Maps.begin(), Maps.end(), [](const FMap& Map) { return Map.empty(); });
    }

    template <CMeshComponent T>
    bool HasOverrides() const noexcept { return !Maps[Index<T>].empty(); }

    template <CMeshComponent T>
    FMeshMaterialOverrides Read(FEntity Entity, const T* Component) const noexcept
    {
        const auto& Values = Maps[Index<T>];
        const auto It = Values.find(Entity);
        return It != Values.end() && It->second.Matches(Component)
            ? It->second.Overrides : FMeshMaterialOverrides{};
    }

    // Only extraction commits a change of mesh identity. A read or rejected
    // edit between two mesh assignments must not invalidate the previous key.
    template <CMeshComponent T>
    FMeshMaterialOverrides ReconcileInstance(FEntity Entity, const T* Component) noexcept
    {
        auto& Values = Maps[Index<T>];
        if (Values.empty()) { return {}; }
        const auto It = Values.find(Entity);
        if (It == Values.end()) { return {}; }
        if (It->second.Matches(Component)) { return It->second.Overrides; }
        // Replacing the mesh or resetting the component invalidates its key.
        Values.erase(It);
        return {};
    }

    template <CMeshComponent T>
    bool Write(IECSRegistry& Registry, FEntity Entity, const FMeshMaterialOverrides& Input) noexcept
    try
    {
        const auto* Source = Registry.GetComponentConst<T>(Entity);
        if (!Source || !Source->Mesh.IsValid()) { return false; }
        if (Read(Entity, Source) == Input) { return true; }
        // Acquire write access only for actual edits. ECS stamps the column
        // here, including when the instance was previously invisible.
        T* Target = Registry.GetComponent<T>(Entity);
        if (!Target) { return false; }
        if (!Input.Size())
        {
            Maps[Index<T>].erase(Entity);
            Target->MaterialKey = {};
            return true;
        }
        if (Serial == std::numeric_limits<std::uint64_t>::max()) { return false; }
        const auto Key = Serial + 1;
        Maps[Index<T>].insert_or_assign(Entity, FRecord{Target->Mesh, Key, Input});
        Target->MaterialKey.Value = Serial = Key;
        return true;
    }
    catch (...) { return false; }
};
} // namespace Maho::Gameplay
