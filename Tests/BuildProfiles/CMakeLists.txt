# Loaded as MAHO_APPLICATION_DIR. No third-party checkout or SDK is available.
set(integration "${MAHO_ROOT}/Tests/Integration")
add_executable(ComputeStandalone ComputeStandalone.cpp)
maho_configure_target(ComputeStandalone)
target_link_libraries(ComputeStandalone PRIVATE Maho::ComputeGraph)
set_target_properties(ComputeStandalone PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/run/$<CONFIG>")
add_custom_target(RunComputeStandalone COMMAND "$<TARGET_FILE:ComputeStandalone>"
    DEPENDS ComputeStandalone VERBATIM)
add_subdirectory("${MAHO_ROOT}/Samples/MinimalApp" MinimalApp)
function(add_host name source)
    add_executable(${name} "${integration}/${source}" "${MAHO_ROOT}/Engine/Runtime/Private/EntryPoint.cpp")
    if(MAHO_PLATFORM STREQUAL "MacOS")
        target_sources(${name} PRIVATE "${MAHO_ROOT}/Engine/Runtime/Private/MacOS/MacOSEntryPoint.cpp")
    endif()
    maho_configure_target(${name})
    target_link_libraries(${name} PRIVATE Maho::Runtime ${ARGN})
endfunction()
add_host(Server GameplayPruned2DTests.cpp Maho::GameplayFramework Maho::SceneSpatialBridge Maho::Inspect)
maho_link_plugins(Server ECS SpatialAccel)
add_host(NativeReplication NetworkProcessTests.cpp Maho::ReplicationNetwork)
maho_link_plugins(NativeReplication ECS Replication Network)
maho_add_plugin(NAME TestScript MODULE Script
    SOURCES "${integration}/AlternativeScriptBackend.cpp" PRIVATE_DEPS Maho::Script)
add_host(Replacement ScriptReplacementTests.cpp Maho::Script)
maho_link_plugins(Replacement Script OVERRIDES Script=TestScript)

maho_add_plugin(NAME TestToolRenderScene MODULE RenderScene
    SOURCES "${integration}/AlternativeRenderScene.cpp" PRIVATE_DEPS Maho::RenderScene)
add_executable(RenderSceneWithoutDefault "${integration}/RenderSceneTests.cpp")
maho_configure_target(RenderSceneWithoutDefault)
target_link_libraries(RenderSceneWithoutDefault PRIVATE Maho::RenderScene)
maho_link_plugins(RenderSceneWithoutDefault RenderScene OVERRIDES RenderScene=TestToolRenderScene)

maho_add_plugin(NAME TestUIBackend MODULE UI
    SOURCES "${integration}/AlternativeUIBackend.cpp" PRIVATE_DEPS Maho::UIBackend)
add_executable(UIWithoutImGui "${integration}/UITests.cpp")
maho_configure_target(UIWithoutImGui)
find_package(Threads REQUIRED)
target_link_libraries(UIWithoutImGui PRIVATE Maho::UI Threads::Threads)
maho_link_plugins(UIWithoutImGui UI OVERRIDES UI=TestUIBackend)

foreach(contract IN ITEMS ComputeTypes ComputeGraph ComputeCPU ComputeRDG RenderScene RenderProxyTypes RenderSceneTypes RenderSceneGraphics RenderComponent RenderFeature RHI ShaderCompiler Audio Asset Script UI UIBackend UIDrawTypes UIRenderFeature
        AI Animation Physics Navigation SpatialAccel SpatialLease WorldPartition
        Network Replication ReplicationFeature ReplicationNetwork)
    if(NOT TARGET Maho::${contract})
        message(FATAL_ERROR "Missing public contract Maho::${contract}")
    endif()
endforeach()
foreach(provider IN ITEMS MahoComputeBake MahoComputePlayback MahoRenderScene MahoRHI MahoShaderCompiler MahoAudio MahoAsset MahoScriptLua54 MahoAssetCompiler MahoUI
        MahoAI MahoAnimation MahoPhysics MahoNavigation MahoSpatialLease MahoWorldPartition
        Maho::ThirdParty::MiniAudio Maho::ThirdParty::Lua54
        MahoGameTransport GameNetworkingSockets_s)
    if(TARGET ${provider})
        message(FATAL_ERROR "Configured unselected provider ${provider}")
    endif()
endforeach()
if(COMMAND maho_ensure_lz4 OR TARGET Vulkan::Vulkan)
    message(FATAL_ERROR "Unexpected dependency discovery in a provider-free application")
endif()

if(REQUEST AND NOT REQUEST STREQUAL "None")
    add_executable(Graphics "${integration}/RHIRDGTests.cpp")
    maho_link_plugins(Graphics ${REQUEST})
endif()
