// Copyright (c) 2026 Maho Engine contributors.
#if defined(MAHO_TEST_ALL_COMPONENTS) || defined(MAHO_TEST_SCENE_COMPONENT)
#include <SceneComponent/SceneComponents.h>
static_assert(!Maho::FHierarchyComponent{}.Parent.IsValid());
#elif __has_include(<SceneComponent/SceneComponents.h>)
#error Unexpected dependency on SceneComponent
#endif

#if defined(MAHO_TEST_ALL_COMPONENTS) || defined(MAHO_TEST_RENDER_COMPONENT)
#include <RenderComponent/RenderComponents.h>
static_assert(Maho::Gameplay::FSpriteComponent{}.VisibilityMask != 0);
#elif __has_include(<RenderComponent/RenderComponents.h>)
#error Unexpected dependency on RenderComponent
#endif

#if __has_include(<RenderScene/RenderSceneTypes.h>) || __has_include(<RenderScene/IRenderScene.h>) || __has_include(<RenderFeature/RenderFeature.h>)
#error Component data depends on scene extraction, the backend or the feature
#endif

#if defined(MAHO_TEST_ALL_COMPONENTS) || defined(MAHO_TEST_PHYSICS_COMPONENT)
#include <PhysicsComponent/PhysicsComponents.h>
static_assert(requires { Maho::FRigidBodyComponent{}; Maho::FColliderComponent{}; });
#elif __has_include(<PhysicsComponent/PhysicsComponents.h>)
#error Unexpected dependency on PhysicsComponent
#endif

#if defined(MAHO_TEST_ALL_COMPONENTS) || defined(MAHO_TEST_NAVIGATION_COMPONENT)
#include <NavigationComponent/NavigationComponents.h>
static_assert(requires { Maho::FNavAgentComponent{}; });
#elif __has_include(<NavigationComponent/NavigationComponents.h>)
#error Unexpected dependency on NavigationComponent
#endif

#if defined(MAHO_TEST_ALL_COMPONENTS) || defined(MAHO_TEST_ANIMATION_COMPONENT)
#include <AnimationComponent/AnimationComponent.h>
static_assert(requires { Maho::FAnimationComponent{}; });
#elif __has_include(<AnimationComponent/AnimationComponent.h>)
#error Unexpected dependency on AnimationComponent
#endif

#if defined(MAHO_TEST_ALL_COMPONENTS) || defined(MAHO_TEST_AI_COMPONENT)
#include <AIComponent/AIComponent.h>
static_assert(requires { Maho::FAIAgentComponent{}; });
#elif __has_include(<AIComponent/AIComponent.h>)
#error Unexpected dependency on AIComponent
#endif

#if defined(MAHO_TEST_ALL_COMPONENTS) || defined(MAHO_TEST_AUDIO_COMPONENT)
#include <AudioComponent/AudioComponents.h>
static_assert(requires { Maho::FAudioSourceComponent{}; Maho::FAudioListenerComponent{}; });
#elif __has_include(<AudioComponent/AudioComponents.h>)
#error Unexpected dependency on AudioComponent
#endif

#if defined(MAHO_TEST_ALL_COMPONENTS) || defined(MAHO_TEST_SCRIPT_COMPONENT)
#include <ScriptComponent/ScriptComponent.h>
static_assert(requires { Maho::FScriptComponent{}; });
#elif __has_include(<ScriptComponent/ScriptComponent.h>)
#error Unexpected dependency on ScriptComponent
#endif

#if defined(MAHO_TEST_ALL_COMPONENTS) || defined(MAHO_TEST_UI_COMPONENT)
#include <UIComponent/UIComponent.h>
static_assert(Maho::FUIViewComponent{}.ViewKey == 0);
#elif __has_include(<UIComponent/UIComponent.h>)
#error Unexpected dependency on UIComponent
#endif

#if __has_include(<UI/UITypes.h>) || __has_include(<UIDrawTypes/UIDrawTypes.h>) \
    || __has_include(<UI/UI.h>) || __has_include(<UI/IUIBackend.h>) || __has_include(<UIFeature/UIFeature.h>)
#error Component data depends on UI views, drawing, the backend or the feature
#endif

#if __has_include(<Core/Module/ServiceRegistry.h>) || __has_include(<Runtime/EngineBase.h>) \
    || __has_include(<ECS/IECS.h>) || __has_include(<GameplayFramework/GameplayFramework.h>)
#error Component data depends on Core, Runtime, an ECS registry or the gameplay framework
#endif

#if __has_include(<SceneFeature/SceneFeature.h>) || __has_include(<PhysicsFeature/PhysicsFeature.h>) \
    || __has_include(<NavigationFeature/NavigationFeature.h>) || __has_include(<AnimationFeature/AnimationFeature.h>) \
    || __has_include(<AIFeature/AIFeature.h>) || __has_include(<AudioFeature/AudioFeature.h>) \
    || __has_include(<ScriptFeature/ScriptFeature.h>)
#error Component data depends on a gameplay feature
#endif

#if __has_include(<Asset/IAsset.h>) || __has_include(<Physics/IPhysics.h>) || __has_include(<Navigation/INavigation.h>) \
    || __has_include(<AI/IAI.h>) || __has_include(<Animation/IAnimation.h>) || __has_include(<Audio/IAudio.h>) \
    || __has_include(<Script/IScript.h>) || __has_include(<SpatialAccel/ISpatialAccel.h>) \
    || __has_include(<SpatialLease/ISpatialLease.h>) || __has_include(<WorldPartition/IWorldPartition.h>)
#error Component data depends on a backend service
#endif
