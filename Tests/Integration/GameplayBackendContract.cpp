// Copyright (c) 2026 Maho Engine contributors.
#include MAHO_BACKEND_HEADER

#if __has_include(<RenderComponent/RenderComponents.h>) || __has_include(<RenderFeature/RenderFeature.h>) || __has_include(<RenderFramework/RenderFramework.h>)
#error Backend contract exposes a rendering component or framework
#endif

#if __has_include(<ECS/IECS.h>) || __has_include(<ECS/IECSRegistryFactory.h>) \
    || __has_include(<GameplayFramework/GameplayFramework.h>) || __has_include(<GameplayFramework/IGameplayFeature.h>)
#error Backend contracts must not require an ECS registry or gameplay framework
#endif

#if __has_include(<SceneFeature/SceneFeature.h>) || __has_include(<PhysicsFeature/PhysicsFeature.h>) \
    || __has_include(<NavigationFeature/NavigationFeature.h>) || __has_include(<AnimationFeature/AnimationFeature.h>) \
    || __has_include(<AIFeature/AIFeature.h>) || __has_include(<AudioFeature/AudioFeature.h>) \
    || __has_include(<ScriptFeature/ScriptFeature.h>) || __has_include(<UIFeature/UIFeature.h>)
#error Backend contract exposes a gameplay feature
#endif

#if __has_include(<ReplicationComponent/ReplicationComponent.h>) || __has_include(<ReplicationFeature/ReplicationFeature.h>) \
    || __has_include(<SceneComponent/SceneComponents.h>) || __has_include(<PhysicsComponent/PhysicsComponents.h>) \
    || __has_include(<NavigationComponent/NavigationComponents.h>) || __has_include(<AnimationComponent/AnimationComponent.h>) \
    || __has_include(<AIComponent/AIComponent.h>) || __has_include(<AudioComponent/AudioComponents.h>) \
    || __has_include(<ScriptComponent/ScriptComponent.h>) || __has_include(<UIComponent/UIComponent.h>)
#error Backend contract exposes a gameplay component
#endif

#if defined(miniaudio_h) || defined(lua_h) || defined(IMGUI_VERSION) \
    || (__has_include(<miniaudio.h>) && !defined(MAHO_IMPLICIT_miniaudio)) \
    || (__has_include(<lua.h>) && !defined(MAHO_IMPLICIT_lua)) \
    || (__has_include(<imgui.h>) && !defined(MAHO_IMPLICIT_imgui))
#error Backend contract exposes a private third-party dependency
#endif
