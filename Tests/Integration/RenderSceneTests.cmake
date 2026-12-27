# Copyright (c) 2026 Maho Engine contributors.
add_library(MahoRenderSceneTypesContract OBJECT RenderSceneTypesContract.cpp)
maho_configure_target(MahoRenderSceneTypesContract)
target_link_libraries(MahoRenderSceneTypesContract PRIVATE Maho::RenderSceneTypes)

function(maho_render_scene_host target source test)
    add_executable(${target} ${source} "${MAHO_ROOT}/Engine/Runtime/Private/EntryPoint.cpp")
    maho_configure_target(${target})
    target_link_libraries(${target} PRIVATE Maho::Runtime ${ARGN})
    if(MAHO_PLATFORM STREQUAL "MacOS")
        target_sources(${target} PRIVATE "${MAHO_ROOT}/Engine/Runtime/Private/MacOS/MacOSEntryPoint.cpp")
    endif()
    add_test(NAME ${test} COMMAND ${target} WORKING_DIRECTORY "$<TARGET_FILE_DIR:${target}>")
    set_tests_properties(${test} PROPERTIES TIMEOUT 90)
endfunction()

maho_render_scene_host(MahoRenderFeatureTests RenderFeatureTests.cpp Gameplay.RenderFeature
    Maho::RenderFeature Maho::SceneFeature)
maho_link_plugins(MahoRenderFeatureTests ECS RenderScene)

maho_render_scene_host(MahoRenderFeatureStress RenderFeatureStress.cpp Gameplay.RenderFeatureStress
    Maho::RenderFeature Maho::SceneComponent)
maho_link_plugins(MahoRenderFeatureStress ECS RenderScene)

if(MAHO_TEST_EXTERNAL_PROVIDERS)
    maho_render_scene_host(MahoRenderSceneGraphicsTests RenderSceneGraphicsTests.cpp Graphics.RenderScene
        Maho::RenderSceneGraphics Maho::RenderFramework Maho::Asset)
    maho_link_plugins(MahoRenderSceneGraphicsTests Log Paths Config RHI RDG)
    maho_render_scene_host(MahoRenderSceneE2E RenderSceneGraphicsTests.cpp Graphics.RenderSceneE2E
        Maho::SceneFeature Maho::RenderFeature Maho::RenderSceneGraphics Maho::RenderFramework Maho::Asset)
    target_compile_definitions(MahoRenderSceneE2E PRIVATE MAHO_TEST_RENDER_SCENE_GAMEPLAY)
    maho_link_plugins(MahoRenderSceneE2E ECS RenderScene Log Paths Config RHI RDG)
endif()

# The replacement uses ordered maps. Its service and feature consumers are unchanged.
maho_add_plugin(NAME TestToolRenderScene MODULE RenderScene
    SOURCES AlternativeRenderScene.cpp PRIVATE_DEPS Maho::RenderScene)
function(maho_render_scene_contract target name)
    add_executable(${target} RenderSceneTests.cpp)
    maho_configure_target(${target})
    target_link_libraries(${target} PRIVATE Maho::RenderScene)
    maho_link_plugins(${target} RenderScene ${ARGN})
    add_test(NAME ${name} COMMAND ${target} WORKING_DIRECTORY "$<TARGET_FILE_DIR:${target}>")
    set_tests_properties(${name} PROPERTIES TIMEOUT 60)
endfunction()

maho_render_scene_contract(MahoRenderSceneTests Gameplay.RenderScene)
maho_render_scene_contract(MahoRenderSceneReplacement Gameplay.RenderSceneReplacement
    OVERRIDES RenderScene=TestToolRenderScene)
maho_render_scene_host(MahoRenderFeatureReplacement RenderFeatureTests.cpp Gameplay.RenderFeatureReplacement
    Maho::RenderFeature Maho::SceneFeature)
maho_link_plugins(MahoRenderFeatureReplacement ECS RenderScene OVERRIDES RenderScene=TestToolRenderScene)
