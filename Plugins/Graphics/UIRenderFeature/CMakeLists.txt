# Copyright (c) 2026 Maho Engine contributors.
# Reusable Graphics UI Render Feature plugin (`UIRenderFeature` logical module).
# Implements both `IUIFeatureService` (from `Maho::UI`) and an attachable `IRenderFeature`
# for `TRenderFramework<Profile, TTraits>`, batching declarative UI quads + MSDF text glyphs
# onto RDG/RHI with pointer hit-testing and event push-back.

add_library(MahoUIRenderFeatureInterface INTERFACE)
add_library(Maho::UIRenderFeature ALIAS MahoUIRenderFeatureInterface)
target_include_directories(MahoUIRenderFeatureInterface INTERFACE "${CMAKE_CURRENT_SOURCE_DIR}/Public")
target_link_libraries(MahoUIRenderFeatureInterface INTERFACE
    Maho::Core
    Maho::UI
    Maho::RenderFramework
    Maho::RHI
    Maho::RDG
    Maho::ShaderCompiler)

maho_add_plugin(
    NAME MahoUIRenderFeature
    MODULE UIRenderFeature
    DEFAULT
    SOURCES
        Private/UIRenderFeatureModule.cpp
    PRIVATE_DEPS
        Maho::UIRenderFeature
        Maho::Log
)
