// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <GameplayFramework/IGameplayFeature.h>
#include <RenderComponent/RenderComponents.h>

#include <concepts>
#include <cstdint>
#include <functional>

namespace Maho
{
class FGameplayScripts;
class FPhysicsFeature;
class IPhysicsWorld;
struct FPhysicsBodyHandle;
template <ESpaceDimType, typename> class TGameplayFramework;
template <ESpaceDimType> class TSceneFeature;
namespace Gameplay { template <ESpaceDimType> class TRenderFeature; }

/// Register the standard ECS views and commands once on the gameplay driver before Load.
/// This does not mount any features. On registration failure discard the partial scripts.
/// Published fields are the last ECS sample, with no guarantee that a request was consumed.
/// Scene.SetLocalPosition and Navigation.SetGoal use double {x,y,z} (z optional in 2D).
/// Physics.SetLinearVelocity writes a complete one-shot override, including explicit zero.
/// Physics.GetLinearVelocity returns the last publication, independent of pending input.
[[nodiscard]] bool BindGameplayComponents(FGameplayScripts& Scripts);

namespace Detail
{
bool BindSceneParent(FGameplayScripts&, std::function<bool(const FGameplayContext&, FEntity, FEntity)>);
bool BindStaticMeshMaterial(FGameplayScripts&,
    std::function<bool(const FGameplayContext&, FEntity, std::uint32_t, FAssetGuid)>);
bool BindPhysicsRaycast(FGameplayScripts&,
    std::function<const IPhysicsWorld*(const FGameplayContext&, FEntity, FPhysicsBodyHandle&)>);
}

/// Optional live operations. Pass features mounted on Game and keep them attached for
/// all script callbacks. References are borrowed on the driver and never sent to the VM.
/// Scene.SetParent accepts {parent=entity}, with zero detaching the child.
template <ESpaceDimType Dim, typename TTraits>
[[nodiscard]] bool BindGameplayScene(FGameplayScripts& Scripts, TGameplayFramework<Dim, TTraits>& Game,
    TSceneFeature<Dim>& Scene)
{
    return Detail::BindSceneParent(Scripts, [&](const FGameplayContext& C, FEntity Child, FEntity Parent)
    {
        return Game.IsAttached(Scene,C.Registry) && Scene.SetParent(Child, Parent);
    });
}

/// Render.SetMaterial accepts {slot=uint32,material=32-hex-digit GUID} for a StaticMesh.
/// A zero GUID clears that slot. Other overrides are retained.
template <ESpaceDimType Dim, typename TTraits>
[[nodiscard]] bool BindGameplayRender(FGameplayScripts& Scripts, TGameplayFramework<Dim, TTraits>& Game,
    Gameplay::TRenderFeature<Dim>& Render)
{
    return Detail::BindStaticMeshMaterial(Scripts,
        [&](const FGameplayContext& C, FEntity Entity, std::uint32_t Slot, FAssetGuid Material)
    {
        if (!Game.IsAttached(Render,C.Registry)) return false;
        using T = Gameplay::FStaticMeshComponent;
        return Material.IsValid() ? Render.template SetMaterial<T>(Entity, Slot, Material)
                                  : Render.template ClearMaterial<T>(Entity, Slot);
    });
}

/// Physics.Raycast inspects the closest hit using origin-relative {x,y,z,dx,dy,dz,range}.
/// The result reports hit and, on a hit, whether it was the requested body (target),
/// distance, relative point (x,y,z) and normal (nx,ny,nz). No backend IDs cross the VM.
template <ESpaceDimType Dim, typename TTraits, typename TPhysics>
    requires std::same_as<TPhysics, FPhysicsFeature>
[[nodiscard]] bool BindGameplayPhysics(FGameplayScripts& Scripts, TGameplayFramework<Dim, TTraits>& Game,
    TPhysics& Physics)
{
    return Detail::BindPhysicsRaycast(Scripts,
        [&](const FGameplayContext& C, FEntity Entity, FPhysicsBodyHandle& Target) -> const IPhysicsWorld*
    {
        if (!Game.IsAttached(Physics,C.Registry)) return nullptr;
        Target = Physics.GetBody(Entity);
        return Physics.GetWorld();
    });
}
} // namespace Maho
