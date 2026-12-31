// Copyright (c) 2026 Maho Engine contributors.
#include <ScriptFeature/GameplayBindings.h>
#include <ScriptFeature/GameplayScripts.h>

#include <AIComponent/AIComponent.h>
#include <AnimationComponent/AnimationComponent.h>
#include <AudioComponent/AudioComponents.h>
#include <NavigationComponent/NavigationComponents.h>
#include <PhysicsFeature/PhysicsFeature.h>
#include <RenderFeature/RenderFeature.h>
#include <SceneFeature/SceneFeature.h>
#include <ScriptComponent/ScriptComponent.h>
#include <UIComponent/UIComponent.h>

#include <cstdio>
#include <string>
#include <string_view>

namespace
{
using namespace Maho;
using namespace Maho::Gameplay;
using EResult = EGameplayTickResult;
constexpr auto D2 = ESpaceDimType::Space2D;
constexpr auto D3 = ESpaceDimType::Space3D;

#define CHECK(...) do { if (!(__VA_ARGS__)) { \
    std::fprintf(stderr, "GameplayBindingsTests line %d: %s (%s)\n", __LINE__, #__VA_ARGS__, \
        std::string(Scripts.Error()).c_str()); return false; \
} } while (false)

// Component-only applications have no animation, AI, navigation or media backends.
// The last published facts and transient controls must round-trip independently.
bool ComponentViews(FServiceRegistry& Services)
{
    FGameplayScripts Scripts;
    TGameplayWorld<D3> Game;
    CHECK(BindGameplayComponents(Scripts));
    CHECK(Scripts.Load(Services, R"lua(
        Maho.GameplayFeature{
            Name='NativeInputs',
            Write={'LocalTransform3D','NavAgent','AIAgent','Animation','Script','AudioSource',
                   'UIView','RenderSort','Sprite'},
            Commands={'Scene.SetLocalPosition','Navigation.SetGoal'},
            OnTick=function(ctx)
                for id,t,n,a in ctx:Query('LocalTransform3D','NavAgent','AIAgent') do
                    assert(t.x==1 and n.cost==9 and n.waypointCount==3)
                    assert(a.state==7 and a.action==3 and a.revision=='8000000000000000')
                    a.facts='FEDCBA9876543210'
                    a.request=a.request+1
                    t.scaleY=0.5
                    ctx:Command('Scene.SetLocalPosition',id,{x=1.25,y=-2,z=3})
                    ctx:Command('Navigation.SetGoal',id,{x=4,y=5,z=6})
                end
                for _,anim,s,sound,ui in ctx:Query('Animation','Script','AudioSource','UIView') do
                    assert(anim.finished and anim.timeSeconds==3 and anim.blendAlpha==0.25)
                    anim.clip='00000000000000010000000000000002'
                    anim.blendSeconds=0.5
                    anim.paused=true
                    anim.rate=-1
                    s.initialValue=s.value+1
                    s.enabled=false
                    sound.pan=-0.5
                    sound.volume=0.25
                    sound.request=sound.request+1
                    ui.visible=not ui.visible
                end
                for _,sort,sprite in ctx:Query('RenderSort','Sprite') do
                    sort.orderInLayer=-12
                    sprite.material='00000000000000030000000000000004'
                    sprite.frame=4294967295
                    sprite.alpha=0.5
                end
            end
        }
    )lua"));
    CHECK(Scripts.Install(Game) && Game.Initialize({"ScriptInputs"}, Services));
    auto& R = Game.GetRegistry();
    FLocalTransform3DComponent Pose{};
    Pose.Value.Position.X = 1;
    FNavAgentComponent Nav{};
    Nav.Cost = 9;
    Nav.WaypointCount = 3;
    Nav.RequestId = 12;
    FAIAgentComponent Agent{};
    Agent.State = 7;
    Agent.Action = 3;
    Agent.Revision = 1ULL << 63;
    FAnimationComponent Animation{};
    Animation.bFinished = true;
    Animation.TimeSeconds = 3;
    Animation.BlendAlpha = 0.25f;
    FScriptComponent Script{};
    Script.Value = 18;
    const auto E = R.CreateEntity(Pose, Nav, Agent, Animation, Script, FAudioSourceComponent{},
        FUIViewComponent{123}, FRenderSortComponent{}, FSpriteComponent{});
    CHECK(E.IsValid() && Game.Tick({}) == EResult::Success);
    const auto* Local = R.GetComponentConst<FLocalTransform3DComponent>(E);
    const auto* Path = R.GetComponentConst<FNavAgentComponent>(E);
    const auto* AI = R.GetComponentConst<FAIAgentComponent>(E);
    const auto* Player = R.GetComponentConst<FAnimationComponent>(E);
    const auto* Legacy = R.GetComponentConst<FScriptComponent>(E);
    const auto* Sound = R.GetComponentConst<FAudioSourceComponent>(E);
    const auto* View = R.GetComponentConst<FUIViewComponent>(E);
    const auto* Sort = R.GetComponentConst<FRenderSortComponent>(E);
    const auto* Sprite = R.GetComponentConst<FSpriteComponent>(E);
    CHECK(Local && Local->Value.Position == FVec3d{1.25, -2, 3} && Local->Value.Scale.Y == 0.5f);
    CHECK(Path && Path->Goal == FVec3d{4, 5, 6} && Path->RequestId == 13 && Path->Cost == 9);
    CHECK(AI && AI->Facts == 0xfedcba9876543210ULL && AI->Request == 1 && AI->Action == 3);
    CHECK(Player && Player->Clip == FAssetGuid{1, 2} && Player->bPaused && Player->Rate == -1
        && Player->BlendSeconds == 0.5 && Player->TimeSeconds == 3 && Player->bFinished);
    CHECK(Legacy && Legacy->InitialValue == 19 && Legacy->Value == 18 && !Legacy->bEnabled);
    CHECK(Sound && Sound->Pan == -0.5f && Sound->Volume == 0.25f && Sound->Request == 1);
    CHECK(View && !View->bVisible && View->ViewKey == 123);
    CHECK(Sort && Sort->OrderInLayer == -12);
    CHECK(Sprite && Sprite->Proxy.Material == FAssetGuid{3, 4} && Sprite->Proxy.Frame == UINT32_MAX
        && Sprite->Proxy.Tint.W == 0.5f);
    return true;
}

struct FFixed : TGameplayTraits<D2> { static constexpr bool bUseFixedStep = true; };

bool MountedFeatures(FServiceRegistry& Services)
{
    FGameplayScripts Scripts;
    TGameplayFramework<TGameplayPolicyAdapter<D2, FFixed>> Game;
    auto* Scene = Game.AddFeature<TSceneFeature<D2>>();
    auto* Physics = Game.AddFeature<FPhysicsFeature>();
    auto* Render = Game.AddFeature<TRenderFeature<D2>>();
    CHECK(Scene && Physics && Render && BindGameplayComponents(Scripts));
    CHECK(BindGameplayScene(Scripts, Game, *Scene) && BindGameplayRender(Scripts, Game, *Render)
        && BindGameplayPhysics(Scripts, Game, *Physics));
    CHECK(Scripts.Load(Services, R"lua(
        local tick=0
        Maho.GameplayFeature{
            Name='NativeCommands', Order=0, After={'Physics'}, Before={'Scene','Render'},
            Read={'RigidBody','StaticMesh','Hierarchy'}, Write={'LocalTransform2D'},
            Commands={'Scene.SetParent','Scene.SetLocalPosition','Render.SetMaterial',
                      'Physics.Raycast','Physics.SetLinearVelocity','Physics.GetLinearVelocity'},
            OnTick=function(ctx)
                tick=tick+1
                local parent
                for id,b in ctx:Query('RigidBody') do
                    parent=id
                    local v=ctx:Inspect('Physics.GetLinearVelocity',id)
                    assert(v.x==b.vx and v.y==b.vy)
                    local hit=ctx:Inspect('Physics.Raycast',id,{x=-3,y=0,z=0,dx=2,dy=0,dz=0,range=5})
                    assert(hit.hit and hit.target and hit.distance==2.5 and hit.nx==-1)
                    if tick==1 then
                        local velocity={x=3,y=0}
                        ctx:Command('Physics.SetLinearVelocity',id,velocity)
                        velocity.x=0
                        ctx:Command('Physics.SetLinearVelocity',id,velocity)
                        velocity.x=9
                    end
                end
                assert(parent)
                for id,m,h,t in ctx:Query('StaticMesh','Hierarchy','LocalTransform2D') do
                    if tick==1 then
                        assert(h.parent==0 and h.depth==0)
                        t.scaleX=2
                        ctx:Command('Scene.SetLocalPosition',id,{x=6,y=5})
                        ctx:Command('Scene.SetParent',id,{parent=parent})
                        ctx:Command('Render.SetMaterial',id,{slot=1,material='00000000000000070000000000000009'})
                    else
                        assert(h.parent==parent and h.depth==1 and t.x==6)
                        ctx:Command('Scene.SetParent',id,{parent=0})
                        ctx:Command('Render.SetMaterial',id,{slot=1,material=string.rep('0',32)})
                    end
                end
            end
        }
    )lua"));
    CHECK(Scripts.Install(Game) && Game.Initialize({"ScriptFeatures"}, Services));
    auto& R = Game.GetRegistry();
    const auto Body = Scene->SpawnNode({}, {});
    const auto Child = Scene->SpawnNode({}, {});
    FStaticMeshComponent Mesh{};
    Mesh.Mesh = {8, 9};
    CHECK(Body.IsValid() && Child.IsValid() && R.AddComponent(Body, FRigidBodyComponent{})
        && R.AddComponent(Body, FColliderComponent{}) && R.AddComponent(Child, Mesh));
    CHECK(Render->SetMaterial<FStaticMeshComponent>(Child, 2, {10, 11}));
    CHECK(Game.Tick({.DeltaTime=0}) == EResult::Success);
    CHECK(Scene->GetParent(Child) == Body);
    const auto* Pose = R.GetComponentConst<FWorldTransform2DComponent>(Child);
    CHECK(Pose && Pose->Absolute.Position == FVec2d{6, 5} && Pose->Absolute.Scale.X == 2);
    const auto First = Render->GetMaterials<FStaticMeshComponent>(Child);
    CHECK(First.GetMaterial(1) == FAssetGuid{7, 9} && First.GetMaterial(2) == FAssetGuid{10, 11});
    const auto* Input = R.GetComponentConst<FRigidBodyInputComponent>(Body);
    CHECK(Input && Input->LinearVelocity == FVec3{});
    // A pending explicit zero overrides an impulse despite matching the last publication.
    CHECK(Physics->GetWorld()->ApplyImpulse(Physics->GetBody(Body), {2, 0, 0}));
    CHECK(Game.Tick({.DeltaTime=0}) == EResult::Success && !Scene->GetParent(Child).IsValid());
    const auto* Accepted = R.GetComponentConst<FRigidBodyInputComponent>(Body);
    const auto* Published = R.GetComponentConst<FRigidBodyComponent>(Body);
    CHECK(Accepted && !Accepted->IsPending() && Published && Published->GetLinearVelocity() == FVec3{});
    const auto Next = Render->GetMaterials<FStaticMeshComponent>(Child);
    CHECK(!Next.GetMaterial(1).IsValid() && Next.GetMaterial(2) == FAssetGuid{10, 11});
    CHECK(First.GetMaterial(1) == FAssetGuid{7, 9});
    return true;
}

bool ConflictingAdd(FServiceRegistry& Services)
{
    FGameplayScripts Scripts;
    TGameplayWorld<D2> Game;
    CHECK(BindGameplayComponents(Scripts));
    CHECK(Scripts.Load(Services, R"lua(
        Maho.GameplayFeature{Name="Apply", Read={"RigidBody"}, Write={"RigidBodyInput"},
            Structural=true, Commands={"Physics.SetLinearVelocity"}, OnTick=function(c)
                for e in c:Query("RigidBody") do
                    c:Command("Physics.SetLinearVelocity",e,{x=0,y=0})
                    c:Add(e,"RigidBodyInput")
                end
            end}
    )lua") && Scripts.Install(Game) && Game.Initialize({},Services));
    auto E = Game.GetRegistry().CreateEntity(FRigidBodyComponent{});
    CHECK(Game.Tick({}) == EResult::FeatureFailed);
    const auto* Input = Game.GetRegistry().GetComponentConst<FRigidBodyInputComponent>(E);
    CHECK(Input && Input->LinearVelocity.has_value() && Scripts.Stats().Commands==1);
    return true;
}

bool RejectedWrite(FServiceRegistry& Services, std::string_view Statement)
{
    FGameplayScripts Scripts;
    TGameplayWorld<D2> Game;
    CHECK(BindGameplayComponents(Scripts));
    std::string Source = R"lua(
        Maho.GameplayFeature{
            Name='Rejected', Write={'RigidBody','AudioSource','AIAgent'},
            Commands={'Scene.SetLocalPosition','Physics.SetLinearVelocity'},
            OnTick=function(ctx)
                for id,b,s,a in ctx:Query('RigidBody','AudioSource','AIAgent') do
    )lua";
    Source += Statement;
    Source += "\n end end }";
    CHECK(Scripts.Load(Services, Source) && Scripts.Install(Game) && Game.Initialize({"Rejected"}, Services));
    auto& R = Game.GetRegistry();
    const auto E = R.CreateEntity(FRigidBodyComponent{}, FLocalTransform2DComponent{}, FAudioSourceComponent{},
        FAIAgentComponent{});
    CHECK(E.IsValid() && Game.Tick({}) == EResult::FeatureFailed && !Scripts.Error().empty());
    const auto* Local = R.GetComponentConst<FLocalTransform2DComponent>(E);
    const auto* Body = R.GetComponentConst<FRigidBodyComponent>(E);
    const auto* Sound = R.GetComponentConst<FAudioSourceComponent>(E);
    const auto* AI = R.GetComponentConst<FAIAgentComponent>(E);
    CHECK(Local && Local->Value.Position == FVec2d{} && Body && Body->GetLinearVelocity() == FVec3{});
    CHECK(Sound && Sound->Pan == 0 && AI && AI->State == 0 && !R.HasComponent<FRigidBodyInputComponent>(E));
    return true;
}
#undef CHECK
} // namespace

bool TestGameplayBindings(Maho::FServiceRegistry& Services)
{
    return ComponentViews(Services) && MountedFeatures(Services) && ConflictingAdd(Services)
        && RejectedWrite(Services, "b.vx=1")
        && RejectedWrite(Services, "a.state=8")
        && RejectedWrite(Services, "s.pan=1.5")
        && RejectedWrite(Services, "ctx:Command('Scene.SetLocalPosition',id,{x=2,y=3})")
        && RejectedWrite(Services, "ctx:Command('Physics.SetLinearVelocity',id,{x=0,y=0,z=1})");
}
