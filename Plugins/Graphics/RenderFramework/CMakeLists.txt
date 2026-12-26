# Copyright (c) 2026 Maho Engine contributors.
# Pure header-only Graphics Render Framework assembly scaffold (`TRenderFramework<Profile, TTraits>`).
# Links ONLY INTERFACE headers — zero plugin implementations are forced onto any project's link line.
# Projects declare only the plugins their specialization actually uses via `maho_link_plugins(...)`.
add_library(MahoRenderFrameworkInterface INTERFACE)
add_library(Maho::RenderFramework ALIAS MahoRenderFrameworkInterface)
target_include_directories(MahoRenderFrameworkInterface INTERFACE "${CMAKE_CURRENT_SOURCE_DIR}/Public")
target_link_libraries(MahoRenderFrameworkInterface INTERFACE
    Maho::Core
    Maho::Config
    Maho::Runtime
    Maho::RHI
    Maho::RDG
    Maho::Material
    Maho::ShaderCompiler)
target_compile_features(MahoRenderFrameworkInterface INTERFACE cxx_std_20)
