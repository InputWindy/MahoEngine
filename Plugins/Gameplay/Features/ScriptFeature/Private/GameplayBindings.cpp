// Copyright (c) 2026 Maho Engine contributors.
#include <ScriptFeature/GameplayBindings.h>
#include <ScriptFeature/GameplayFields.h>
#include <ScriptFeature/GameplayScripts.h>

#include <AIComponent/AIComponent.h>
#include <AnimationComponent/AnimationComponent.h>
#include <AudioComponent/AudioComponents.h>
#include <NavigationComponent/NavigationComponents.h>
#include <Physics/IPhysics.h>
#include <PhysicsComponent/PhysicsComponents.h>
#include <SceneComponent/SceneComponents.h>
#include <ScriptComponent/ScriptComponent.h>
#include <UIComponent/UIComponent.h>

#include <cmath>
#include <limits>
#include <string>
#include <type_traits>
#include <utility>

namespace Maho
{
namespace
{
using FValue = FScriptValue;
using FResult = TScriptResult<FValue>;
using FSchema = FGameplaySchema;
using GameplayFields::Published;
using GameplayFields::Input;
using GameplayFields::ToScalar;

template <ESpaceDimType Dim>
bool Transforms(FGameplayScripts& Scripts, const char* Suffix)
{
    using L = TLocalTransformComponent<Dim>;
    using W = TWorldTransformComponent<Dim>;
    using Space = TSpaceTraits<Dim>;
    // A local row might be a physics-owned root. Only the position command
    // has enough context to check ownership. World transforms are outputs.
    std::vector<TGameplayField<L>> Local{
        Published<L>("x", [](const L& C) { return Space::GetAbsolutePosition3d(C.Value).X; }),
        Published<L>("y", [](const L& C) { return Space::GetAbsolutePosition3d(C.Value).Y; }),
        Input<L>("scaleX", [](auto& C) -> auto& { return C.Value.Scale.X; }),
        Input<L>("scaleY", [](auto& C) -> auto& { return C.Value.Scale.Y; })};
    std::vector<TGameplayField<W>> World{
        Published<W>("x", [](const W& C) { return Space::GetAbsolutePosition3d(C.Absolute).X; }),
        Published<W>("y", [](const W& C) { return Space::GetAbsolutePosition3d(C.Absolute).Y; })};
    if constexpr (Dim != ESpaceDimType::Space2D)
    {
        Local.push_back(Published<L>("z", [](const L& C) { return Space::GetAbsolutePosition3d(C.Value).Z; }));
        Local.push_back(Input<L>("scaleZ", [](auto& C) -> auto& { return C.Value.Scale.Z; }));
        World.push_back(Published<W>("z", [](const W& C) { return Space::GetAbsolutePosition3d(C.Absolute).Z; }));
    }
    return Scripts.Bind(FSchema::Native<L>(std::string("LocalTransform") + Suffix, std::move(Local), true))
        && Scripts.Bind(FSchema::Native<W>(std::string("WorldTransform") + Suffix, std::move(World)));
}

bool BindMotion(FGameplayScripts& Scripts)
{
    using H = FHierarchyComponent;
    using B = FRigidBodyComponent;
    using I = FRigidBodyInputComponent;
    using C = FColliderComponent;
    using N = FNavAgentComponent;
    return Transforms<ESpaceDimType::Space2D>(Scripts, "2D")
        && Transforms<ESpaceDimType::Space2_5D>(Scripts, "2_5D")
        && Transforms<ESpaceDimType::Space3D>(Scripts, "3D")
        && Scripts.Bind(FSchema::Native<H>("Hierarchy", {
            Published<H>("parent", &H::Parent), Published<H>("depth", &H::Depth)}))
        && Scripts.Bind(FSchema::Native<B>("RigidBody", {
            Published<B>("motion", [](const B& Body) { return Body.Config.Motion; }),
            Published<B>("mass", [](const B& Body) { return Body.Config.Mass; }),
            Input<B>("gravityScale", [](auto& Body) -> auto& { return Body.Config.GravityScale; }),
            Input<B>("linearDamping", [](auto& Body) -> auto& { return Body.Config.LinearDamping; }, 0),
            Input<B>("angularDamping", [](auto& Body) -> auto& { return Body.Config.AngularDamping; }, 0),
            Published<B>("vx", [](const B& Body) { return Body.GetLinearVelocity().X; }),
            Published<B>("vy", [](const B& Body) { return Body.GetLinearVelocity().Y; }),
            Published<B>("vz", [](const B& Body) { return Body.GetLinearVelocity().Z; })}, true))
        && Scripts.Bind(FSchema::Native<I>("RigidBodyInput", {
            Published<I>("hasLinearVelocity", [](const I& In) { return In.LinearVelocity.has_value(); }),
            Published<I>("hasAngularVelocity", [](const I& In) { return In.AngularVelocity.has_value(); }),
            Published<I>("hasTeleport", [](const I& In) { return In.Teleport.has_value(); })}, true))
        && Scripts.Bind(FSchema::Native<C>("Collider", {
            Input<C>("sensor", &C::bSensor), Input<C>("restitution", &C::Restitution, 0, 1),
            Input<C>("friction", &C::Friction, 0), Input<C>("collidesWith", &C::CollidesWith)}, true))
        && Scripts.Bind(FSchema::Native<N>("NavAgent", {
            Input<N>("goalX", [](auto& Agent) -> auto& { return Agent.Goal.X; }),
            Input<N>("goalY", [](auto& Agent) -> auto& { return Agent.Goal.Y; }),
            Input<N>("goalZ", [](auto& Agent) -> auto& { return Agent.Goal.Z; }),
            Input<N>("areaMask", &N::AreaMask), Input<N>("requestId", &N::RequestId),
            Published<N>("status", &N::Status), Published<N>("waypointCount", &N::WaypointCount),
            Published<N>("cost", &N::Cost)}, true));
}

bool BindBehavior(FGameplayScripts& Scripts)
{
    using A = FAIAgentComponent;
    using P = FAnimationComponent;
    using S = FScriptComponent;
    using M = FAudioSourceComponent;
    using V = FUIViewComponent;
    // Programs remain host-selected. A clip change selects a registered logical
    // asset. The owning feature resolves it and alone publishes results.
    auto Clip = Input<P>("clip", &P::Clip);
    Clip.Write = [](P& Player, const FValue& V)
    {
        return FAssetGuid::Parse(V.AsString(), Player.Clip) && Player.Clip.IsValid();
    };
    return Scripts.Bind(FSchema::Native<A>("AIAgent", {
            Published<A>("program", &A::Program), Input<A>("facts", &A::Facts),
            Input<A>("request", &A::Request), Input<A>("initialState", &A::InitialState),
            Published<A>("state", &A::State), Published<A>("action", &A::Action),
            Published<A>("revision", &A::Revision)}))
        && Scripts.Bind(FSchema::Native<P>("Animation", {
            Clip, Input<P>("startSeconds", &P::StartSeconds),
            Input<P>("blendSeconds", &P::BlendSeconds, 0), Input<P>("rate", &P::Rate),
            Input<P>("request", &P::Request), Input<P>("loop", &P::bLoop), Input<P>("paused", &P::bPaused),
            Published<P>("finished", &P::bFinished), Published<P>("timeSeconds", &P::TimeSeconds),
            Published<P>("blendAlpha", &P::BlendAlpha), Published<P>("hasSprite", &P::bHasSprite),
            Published<P>("spriteFrame", &P::SpriteFrame)}))
        && Scripts.Bind(FSchema::Native<S>("Script", {
            Published<S>("script", &S::Script), Input<S>("enabled", &S::bEnabled),
            Input<S>("initialValue", &S::InitialValue), Input<S>("revision", &S::Revision),
            Published<S>("value", &S::Value)}))
        && Scripts.Bind(FSchema::Native<M>("AudioSource", {
            Published<M>("clip", &M::Clip), Input<M>("request", &M::Request),
            Input<M>("play", &M::bPlay), Input<M>("loop", &M::bLoop),
            Input<M>("volume", &M::Volume, 0, 4), Input<M>("pitch", &M::Pitch, 0.1, 4),
            Input<M>("pan", &M::Pan, -1, 1)}))
        && Scripts.Bind(FSchema::Native<V>("UIView", {
            Input<V>("viewKey", &V::ViewKey), Input<V>("visible", &V::bVisible)}, true));
}

bool BindAppearance(FGameplayScripts& Scripts)
{
    using R = FRenderSortComponent;
    using S = Gameplay::FSpriteComponent;
    using M = Gameplay::FStaticMeshComponent;
    return Scripts.Bind(FSchema::Native<R>("RenderSort", {
            Input<R>("sortingLayer", &R::SortingLayer), Input<R>("orderInLayer", &R::OrderInLayer)}, true))
        && Scripts.Bind(FSchema::Native<S>("Sprite", {
            Input<S>("visibilityMask", &S::VisibilityMask),
            Input<S>("texture", [](auto& C) -> auto& { return C.Proxy.Texture; }),
            Input<S>("material", [](auto& C) -> auto& { return C.Proxy.Material; }),
            Input<S>("frame", [](auto& C) -> auto& { return C.Proxy.Frame; }),
            Input<S>("alpha", [](auto& C) -> auto& { return C.Proxy.Tint.W; }, 0, 1)}))
        && Scripts.Bind(FSchema::Native<M>("StaticMesh", {
            Published<M>("mesh", &M::Mesh), Input<M>("visibilityMask", &M::VisibilityMask)}));
}

bool Active(const FGameplayContext& C, FEntity E)
{
    return C.Registry && E.IsValid() && C.Registry->IsAlive(E)
        && C.Registry->IsPartitionGroupActive(C.Registry->GetEntityPartitionGroup(E));
}

FResult Reject(const char* Message)
{
    return FResult::Fail(EScriptErrorCode::InvalidArgument, Message);
}

template <typename T>
bool Number(const FValue* Value, T& Out)
{
    if (!Value || !Value->IsNumber()) return false;
    const auto V = Value->AsDouble();
    if (!std::isfinite(V) || std::abs(V) > std::numeric_limits<T>::max()) return false;
    Out = static_cast<T>(V);
    if (Value->IsInt())
        return Out >= -0x1p63 && Out < 0x1p63 && static_cast<std::int64_t>(Out) == Value->AsInt();
    return V == 0 || Out != 0;
}

template <typename TVector>
bool Vector(const FGameplayContext& C, const FValue& Args, TVector& Out)
{
    const auto* Map = Args.TryGetMap();
    const auto* Z = Args.FindMapValue("z");
    const bool Planar = C.Dimension == ESpaceDimType::Space2D;
    return Map && Map->size() == (Z ? 3u : 2u)
        && Number(Args.FindMapValue("x"), Out.X) && Number(Args.FindMapValue("y"), Out.Y)
        && (Z ? Number(Z, Out.Z) : Planar) && (!Planar || Out.Z == 0);
}

FResult SetPosition(const FGameplayContext& C, FEntity E, const FValue& Args)
{
    FVec3d P{};
    if (!Active(C, E) || !Vector(C, Args, P) || C.Registry->HasComponent<FRigidBodyComponent>(E))
        return Reject("Scene.SetLocalPosition requires an active non-rigid entity and a local position");
    switch (C.Dimension)
    {
    case ESpaceDimType::Space2D:
        if (auto* L = C.Registry->GetComponent<FLocalTransform2DComponent>(E))
        {
            L->Value.Position = {P.X, P.Y};
            return FResult::Ok({});
        }
        break;
    case ESpaceDimType::Space2_5D:
        if (auto* L = C.Registry->GetComponent<FLocalTransform2_5DComponent>(E))
        {
            L->Value.PlanarPosition = {P.X, P.Y};
            L->Value.Elevation = P.Z;
            return FResult::Ok({});
        }
        break;
    case ESpaceDimType::Space3D:
        if (auto* L = C.Registry->GetComponent<FLocalTransform3DComponent>(E))
        {
            L->Value.Position = P;
            return FResult::Ok({});
        }
        break;
    }
    return Reject("Scene.SetLocalPosition requires a local transform matching the world dimension");
}

FResult SetLinearVelocity(const FGameplayContext& C, FEntity E, const FValue& Args)
{
    FVec3 V{};
    const auto* Body = Active(C, E) ? C.Registry->GetComponentConst<FRigidBodyComponent>(E) : nullptr;
    if (!Body || !Vector(C, Args, V) || (Body->Config.Motion == EPhysicsMotion::Static && V != FVec3{}))
        return Reject("Physics.SetLinearVelocity requires a compatible body and velocity");
    // Only execution after the full patch phase can perform this structural edit.
    if (auto* Existing = C.Registry->GetComponent<FRigidBodyInputComponent>(E)) Existing->LinearVelocity = V;
    else
    {
        FRigidBodyInputComponent Input{};
        Input.LinearVelocity = V;
        if (!C.Registry->AddComponent(E, Input)) return Reject("Cannot add RigidBodyInput");
    }
    return FResult::Ok({});
}

FResult LinearVelocity(const FGameplayContext& C, FEntity E, const FValue& Args)
{
    const auto* Body = Active(C, E) ? C.Registry->GetComponentConst<FRigidBodyComponent>(E) : nullptr;
    if (!Body || !(Args.IsNull() || (Args.IsMap() && Args.TryGetMap()->empty())
        || (Args.IsArray() && Args.TryGetArray()->empty())))
        return Reject("Physics.GetLinearVelocity requires a body and no arguments");
    const auto V = Body->GetLinearVelocity();
    return FResult::Ok(FValue::MakeMap({{"x", ToScalar(V.X)}, {"y", ToScalar(V.Y)}, {"z", ToScalar(V.Z)}}));
}

FResult SetGoal(const FGameplayContext& C, FEntity E, const FValue& Args)
{
    FVec3d Goal{};
    const auto* Agent = Active(C, E) ? C.Registry->GetComponentConst<FNavAgentComponent>(E) : nullptr;
    if (!Agent || !Vector(C, Args, Goal) || Agent->RequestId == std::numeric_limits<std::uint64_t>::max())
        return Reject("Navigation.SetGoal requires a NavAgent, valid goal and available request ID");
    auto* Output = C.Registry->GetComponent<FNavAgentComponent>(E);
    if (!Output) return Reject("NavAgent unavailable");
    Output->Goal = Goal;
    ++Output->RequestId;
    return FResult::Ok({});
}
} // namespace

bool BindGameplayComponents(FGameplayScripts& Scripts)
{
    // Position and velocity operations write published or transient fields
    // that cannot be selected by a replication domain. SetGoal changes four
    // projectable inputs, including Z in a planar world and the request ID.
    return BindMotion(Scripts) && BindBehavior(Scripts) && BindAppearance(Scripts)
        && Scripts.Bind(FGameplayCapability{"Scene.SetLocalPosition", false, true, SetPosition, {},
            std::vector<const void*>{TypeToken<FRigidBodyComponent>(),TypeToken<FLocalTransform2DComponent>(),
                TypeToken<FLocalTransform2_5DComponent>(),TypeToken<FLocalTransform3DComponent>()}})
        && Scripts.Bind(FGameplayCapability{"Physics.SetLinearVelocity", false, true, SetLinearVelocity})
        && Scripts.Bind(FGameplayCapability{"Physics.GetLinearVelocity", true, true, LinearVelocity, {},
            std::vector<const void*>{TypeToken<FRigidBodyComponent>()}})
        && Scripts.Bind(FGameplayCapability{"Navigation.SetGoal", false, true, SetGoal, {},
            std::vector<const void*>{},{{"NavAgent","goalX"},{"NavAgent","goalY"},
                {"NavAgent","goalZ"},{"NavAgent","requestId"}}});
}

bool Detail::BindSceneParent(FGameplayScripts& Scripts,
    std::function<bool(const FGameplayContext&, FEntity, FEntity)> Apply)
{
    return Scripts.Bind(FGameplayCapability{"Scene.SetParent", false, true,
        [Apply = std::move(Apply)](const FGameplayContext& C, FEntity Child, const FValue& Args)
    {
        const auto* Id = Args.FindMapValue("parent");
        if (!Active(C, Child) || !Id || !Id->IsInt() || Args.TryGetMap()->size() != 1)
            return Reject("Scene.SetParent requires an active child and parent entity or zero");
        const auto Parent = FEntity::Unpack(static_cast<std::uint64_t>(Id->AsInt()));
        if (Id->AsInt() != 0 && (!Active(C, Parent) || C.Registry->HasComponent<FRigidBodyComponent>(Child)
            || C.Registry->HasComponent<FNavAgentComponent>(Child)))
            return Reject("Inactive parent or child required to stay at root");
        return Apply(C, Child, Parent) ? FResult::Ok({}) : Reject("Scene rejected parent change");
    }, {"parent"}});
}

bool Detail::BindStaticMeshMaterial(FGameplayScripts& Scripts,
    std::function<bool(const FGameplayContext&, FEntity, std::uint32_t, FAssetGuid)> Apply)
{
    return Scripts.Bind(FGameplayCapability{"Render.SetMaterial", false, true,
        [Apply = std::move(Apply)](const FGameplayContext& C, FEntity E, const FValue& Args)
    {
        const auto* Slot = Args.FindMapValue("slot");
        const auto* Id = Args.FindMapValue("material");
        FAssetGuid Guid;
        if (!Active(C, E) || !Slot || !Slot->IsInt() || !std::in_range<std::uint32_t>(Slot->AsInt())
            || !Id || Args.TryGetMap()->size() != 2 || Id->AsString().size() != 32
            || !FAssetGuid::Parse(Id->AsString(), Guid)
            || !Apply(C, E, static_cast<std::uint32_t>(Slot->AsInt()), Guid))
            return Reject("Render.SetMaterial requires a StaticMesh, valid slot and material GUID");
        return FResult::Ok({});
    }});
}

bool Detail::BindPhysicsRaycast(FGameplayScripts& Scripts,
    std::function<const IPhysicsWorld*(const FGameplayContext&, FEntity, FPhysicsBodyHandle&)> Resolve)
{
    return Scripts.Bind(FGameplayCapability{"Physics.Raycast", true, true,
        [Resolve = std::move(Resolve)](const FGameplayContext& C, FEntity E, const FValue& Args)
    {
        FRay3 Ray{};
        if (!Active(C, E) || !Args.TryGetMap() || Args.TryGetMap()->size() != 7
            || !Number(Args.FindMapValue("x"), Ray.Origin.X) || !Number(Args.FindMapValue("y"), Ray.Origin.Y)
            || !Number(Args.FindMapValue("z"), Ray.Origin.Z) || !Number(Args.FindMapValue("dx"), Ray.Direction.X)
            || !Number(Args.FindMapValue("dy"), Ray.Direction.Y) || !Number(Args.FindMapValue("dz"), Ray.Direction.Z)
            || !Number(Args.FindMapValue("range"), Ray.TMax) || Ray.TMax < 0
            || (C.Dimension == ESpaceDimType::Space2D && (Ray.Origin.Z != 0 || Ray.Direction.Z != 0))
            || !(Ray.Direction.Length() > 0) || !std::isfinite(Ray.Direction.Length()))
            return Reject("Physics.Raycast requires a finite ray with nonzero direction and nonnegative range");
        FPhysicsBodyHandle Target;
        const auto* World = Resolve(C, E, Target);
        if (!World || !Target.IsValid()) return Reject("Physics.Raycast requires a synchronized rigid body");
        FPhysicsRaycastHit Hit;
        if (!World->Raycast(Ray, Hit)) return FResult::Ok(FValue::MakeMap({{"hit", ToScalar(false)}}));
        return FResult::Ok(FValue::MakeMap({{"hit", ToScalar(true)}, {"target", ToScalar(Hit.Body == Target)},
            {"distance", ToScalar(Hit.Distance)}, {"x", ToScalar(Hit.Point.X)}, {"y", ToScalar(Hit.Point.Y)},
            {"z", ToScalar(Hit.Point.Z)}, {"nx", ToScalar(Hit.Normal.X)}, {"ny", ToScalar(Hit.Normal.Y)},
            {"nz", ToScalar(Hit.Normal.Z)}}));
    }});
}

} // namespace Maho
