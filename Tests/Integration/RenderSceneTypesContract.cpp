// Copyright (c) 2026 Maho Engine contributors.
#include <RenderScene/RenderSceneTypes.h>
#include <RenderScene/RenderIntent.h>

#include <type_traits>

#if __has_include(<RenderComponent/RenderComponents.h>) || __has_include(<RenderScene/IRenderScene.h>) \
    || __has_include(<RenderScene/RenderSceneGraphics.h>) || __has_include(<RenderFeature/RenderFeature.h>) \
    || __has_include(<Core/Module/ServiceRegistry.h>) || __has_include(<Runtime/EngineBase.h>) \
    || __has_include(<ECS/IECS.h>) || __has_include(<GameplayFramework/GameplayFramework.h>) \
    || __has_include(<RenderFramework/RenderFramework.h>) || __has_include(<RHI/IRHI.h>)
#error Render snapshots must only depend on independent value types.
#endif

using namespace Maho::Gameplay;
static_assert(std::is_const_v<FRenderSceneSnapshot::element_type>);
static_assert(std::is_const_v<decltype(FRenderScenePacket::Pages)::value_type::element_type>);
static_assert(std::is_same_v<decltype((*FRenderSceneSnapshot{})[0]), const FRenderProxy&>);
static_assert(std::is_trivially_copyable_v<FRenderProxyChange>);
static_assert(std::is_same_v<decltype(FRenderSceneSnapshot{}->ChangesSince({})),
    std::optional<std::span<const FRenderProxyChange>>>);
static_assert(FRenderProxyChange{{}, FRenderProxyChange::Missing, 0}.IsAddition());
static_assert(FRenderProxyChange{{}, 3, FRenderProxyChange::Missing}.IsRemoval());
static_assert(std::is_trivially_copyable_v<FRenderIntent> && std::is_trivially_copyable_v<FRenderIntentOverrides>);
static_assert(std::is_same_v<decltype(FRenderProxy::Intent), FRenderIntent>);
static_assert(std::is_same_v<decltype(FMeshInstance::Intent), FRenderIntentOverrides>);
static_assert(FRenderIntentOverrides{}.Resolve(FRenderIntent{}) == FRenderIntent{});
static_assert(!FRenderIntent{0x40u}.IsValid() && !FRenderIntentOverrides{0x40u, 0}.IsValid());
static_assert(!FRenderIntentOverrides{0, 1}.IsValid());
