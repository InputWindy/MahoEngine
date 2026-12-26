// Copyright (c) 2026 Maho Engine contributors.
#include <SceneComponent/SceneComponents.h>
#include <PhysicsComponent/PhysicsComponents.h>
#include <NavigationComponent/NavigationComponents.h>
#include <AnimationComponent/AnimationComponent.h>
#include <AIComponent/AIComponent.h>
#include <AudioComponent/AudioComponents.h>
#include <ScriptComponent/ScriptComponent.h>

#if __has_include(<ECS/IECS.h>) || __has_include(<GameplayFramework/GameplayFramework.h>) || __has_include(<SceneFeature/SceneFeature.h>)
#error Component data depends on a registry, framework or feature
#endif

static_assert(!Maho::FHierarchyComponent{}.Parent.IsValid());
