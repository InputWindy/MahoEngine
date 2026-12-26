// Copyright (c) 2026 Maho Engine contributors.
#include <UIDrawTypes/UIDrawTypes.h>

#include <memory>
#include <type_traits>

#if __has_include(<UI/UITypes.h>) || __has_include(<UIComponent/UIComponent.h>) \
    || __has_include(<UI/UI.h>) || __has_include(<UI/IUIBackend.h>) || __has_include(<imgui.h>) \
    || __has_include(<UIFeature/UIFeature.h>) || __has_include(<UIRenderFeature/UIRenderFeature.h>) \
    || __has_include(<Core/Module/ServiceRegistry.h>) || __has_include(<Runtime/EngineBase.h>) \
    || __has_include(<ECS/IECS.h>) || __has_include(<GameplayFramework/GameplayFramework.h>) \
    || __has_include(<RenderFramework/RenderFramework.h>) || __has_include(<RHI/IRHI.h>)
#error UI draw data must remain usable with only the standard library
#endif

static_assert(std::is_const_v<Maho::FUIDrawSnapshot::element_type>);

[[maybe_unused]] static Maho::FUIDrawSnapshot MakeSnapshot()
{
    auto Packet = std::make_shared<Maho::FUIDrawPacket>();
    Packet->Atlases.push_back(std::make_shared<Maho::FUIDrawAtlas>());
    return Packet;
}
