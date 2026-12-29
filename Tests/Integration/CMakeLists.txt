include(AITests.cmake)

add_library(MahoTestContracts INTERFACE)
target_include_directories(MahoTestContracts INTERFACE "${CMAKE_CURRENT_SOURCE_DIR}")
maho_add_plugin(NAME TestProvider MODULE Provider DEFAULT SOURCES Provider.cpp
                PRIVATE_DEPS MahoTestContracts)
maho_add_plugin(NAME AlternativeProvider MODULE Provider SOURCES AlternativeProvider.cpp
                PRIVATE_DEPS MahoTestContracts)
maho_add_plugin(NAME TestConsumer MODULE Consumer DEFAULT SOURCES Consumer.cpp
                PRIVATE_DEPS MahoTestContracts)

function(add_module_contract host test_name expected)
    add_executable(${host} ModuleTests.cpp)
    maho_configure_target(${host})
    target_link_libraries(${host} PRIVATE MahoTestContracts)
    # Both hosts request the same logical modules, in reverse dependency order.
    maho_link_plugins(${host} Consumer Provider ${ARGN})
    add_test(NAME ${test_name} COMMAND ${host} ${expected}
             WORKING_DIRECTORY "$<TARGET_FILE_DIR:TestConsumer>")
    set_tests_properties(${test_name} PROPERTIES TIMEOUT 30)
endfunction()

add_module_contract(MahoModuleTests Integration.Modules D)
add_module_contract(MahoAlternativeModuleTests Integration.Modules.Alternative A
                    OVERRIDES Provider=AlternativeProvider)

find_package(Threads REQUIRED)
maho_add_plugin(NAME TestLifecycleConsumer MODULE LifecycleConsumer DEFAULT
                SOURCES LifecycleConsumer.cpp PRIVATE_DEPS MahoTestContracts Threads::Threads)
add_executable(MahoLifecycleTests LifecycleTests.cpp)
maho_configure_target(MahoLifecycleTests)
target_link_libraries(MahoLifecycleTests PRIVATE MahoTestContracts Threads::Threads)
maho_link_plugins(MahoLifecycleTests LifecycleConsumer)
add_test(NAME Integration.ModuleLifecycle COMMAND MahoLifecycleTests)
add_test(NAME Integration.UnsafeShutdown COMMAND "${CMAKE_COMMAND}"
    "-DPROGRAM=$<TARGET_FILE:MahoLifecycleTests>" "-DARGUMENT=blocked"
    "-DEXPECTED=Module manager destroyed before safe shutdown"
    -P "${MAHO_ROOT}/Engine/Core/Tests/ExpectFatal.cmake")
set_tests_properties(Integration.ModuleLifecycle Integration.UnsafeShutdown PROPERTIES
    TIMEOUT 30 WORKING_DIRECTORY "$<TARGET_FILE_DIR:TestLifecycleConsumer>")

function(add_common_test name)
    set(host Maho${name}Tests)
    add_executable(${host} ${name}Tests.cpp)
    maho_configure_target(${host})
    target_link_libraries(${host} PRIVATE Threads::Threads)
    foreach(module IN LISTS ARGN)
        target_link_libraries(${host} PRIVATE Maho::${module})
    endforeach()
    maho_link_plugins(${host} ${ARGN})
    add_test(NAME Common.${name} COMMAND ${host} WORKING_DIRECTORY "$<TARGET_FILE_DIR:${host}>")
    set_tests_properties(Common.${name} PROPERTIES TIMEOUT 45)
endfunction()

add_common_test(Log Log)
add_common_test(Name Name)
add_common_test(Reflect Reflect Log)
add_common_test(Archive Archive Reflect Log)
add_common_test(Transaction Transaction Archive Reflect Log)
add_common_test(PathsConfig Config Paths)
add_common_test(VFS VFS)
add_common_test(Integration Log Paths Config VFS)

# Run through the application entry so Async owns all test work. The schema
# provider and the application compile the same type in separate images.
function(add_common_engine_test name)
    set(host Maho${name}Tests)
    add_executable(${host} ${name}Tests.cpp "${MAHO_ROOT}/Engine/Runtime/Private/EntryPoint.cpp")
    maho_configure_target(${host})
    target_link_libraries(${host} PRIVATE Maho::Runtime)
    if(MAHO_PLATFORM STREQUAL "MacOS")
        target_sources(${host} PRIVATE "${MAHO_ROOT}/Engine/Runtime/Private/MacOS/MacOSEntryPoint.cpp")
    endif()
    maho_link_plugins(${host} ${ARGN})
    add_test(NAME Common.${name} COMMAND ${host} WORKING_DIRECTORY "$<TARGET_FILE_DIR:${host}>")
    set_tests_properties(Common.${name} PROPERTIES TIMEOUT 45)
endfunction()

maho_add_plugin(NAME TestSchema MODULE TestSchema DEFAULT SOURCES SchemaProvider.cpp
                PRIVATE_DEPS Maho::Name Maho::Reflect)
add_common_engine_test(Schema TestSchema Transaction Archive Reflect Name Log)
target_link_libraries(MahoSchemaTests PRIVATE Maho::Transaction Maho::Name)

# Exercise the application entry and generated manifest together, including
# unloading a real DLL after the last plugin-owned capture has been destroyed.
maho_add_plugin(NAME TestAsyncConsumer MODULE AsyncConsumer DEFAULT SOURCES AsyncConsumer.cpp
                PRIVATE_DEPS Maho::Runtime Maho::Log)
add_executable(MahoEngineAsyncTests EngineAsyncTests.cpp "${MAHO_ROOT}/Engine/Runtime/Private/EntryPoint.cpp")
maho_configure_target(MahoEngineAsyncTests)
target_link_libraries(MahoEngineAsyncTests PRIVATE Maho::Runtime Maho::Log)
if(MAHO_PLATFORM STREQUAL "MacOS")
    target_sources(MahoEngineAsyncTests PRIVATE "${MAHO_ROOT}/Engine/Runtime/Private/MacOS/MacOSEntryPoint.cpp")
endif()
maho_link_plugins(MahoEngineAsyncTests AsyncConsumer Log)
add_test(NAME Integration.EngineAsync COMMAND "${CMAKE_COMMAND}"
    "-DPROGRAM=$<TARGET_FILE:MahoEngineAsyncTests>" "-DLOGGING=$<CONFIG:Development>"
    -P "${CMAKE_CURRENT_SOURCE_DIR}/CheckEngineAsync.cmake")
set_tests_properties(Integration.EngineAsync PROPERTIES TIMEOUT 45)

# The window and input protocols are independently selectable. Also exercise
# their composition through the real application entry and its async owner.
function(add_frontend_contract name)
    set(host MahoPlugin${name}Tests)
    add_executable(${host} ${name}Tests.cpp)
    maho_configure_target(${host})
    foreach(module IN LISTS ARGN)
        target_link_libraries(${host} PRIVATE Maho::${module})
    endforeach()
    maho_link_plugins(${host} ${ARGN})
    add_test(NAME Integration.${name} COMMAND ${host} WORKING_DIRECTORY "$<TARGET_FILE_DIR:${host}>")
    set_tests_properties(Integration.${name} PROPERTIES TIMEOUT 40)
endfunction()

add_frontend_contract(Input Input)
add_frontend_contract(InputFrames Input)
add_frontend_contract(Window Window)
add_frontend_contract(WindowSurface Window)
target_link_libraries(MahoPluginWindowSurfaceTests PRIVATE Maho::Runtime)
add_frontend_contract(WindowInput Window Input)
target_link_libraries(MahoPluginWindowInputTests PRIVATE Maho::Runtime)
target_sources(MahoPluginWindowInputTests PRIVATE "${MAHO_ROOT}/Engine/Runtime/Private/EntryPoint.cpp")
if(MAHO_PLATFORM STREQUAL "MacOS")
    target_sources(MahoPluginWindowInputTests PRIVATE "${MAHO_ROOT}/Engine/Runtime/Private/MacOS/MacOSEntryPoint.cpp")
endif()

add_frontend_contract(UI UI)
add_frontend_contract(UIInput Input UI)
target_link_libraries(MahoPluginUITests PRIVATE Threads::Threads)
maho_add_plugin(NAME TestUIBackend MODULE UI SOURCES AlternativeUIBackend.cpp PRIVATE_DEPS Maho::UIBackend)
add_executable(MahoUIReplacementTests UITests.cpp)
maho_configure_target(MahoUIReplacementTests)
target_link_libraries(MahoUIReplacementTests PRIVATE Maho::UI Threads::Threads)
maho_link_plugins(MahoUIReplacementTests UI OVERRIDES UI=TestUIBackend)
add_test(NAME Integration.UIReplacement COMMAND MahoUIReplacementTests --expect-test-packet
    WORKING_DIRECTORY "$<TARGET_FILE_DIR:MahoUIReplacementTests>")
set_tests_properties(Integration.UIReplacement PROPERTIES TIMEOUT 40)

function(maho_ui_world_contract target test)
    add_executable(${target} UIFeatureTests.cpp "${MAHO_ROOT}/Engine/Runtime/Private/EntryPoint.cpp")
    maho_configure_target(${target})
    target_link_libraries(${target} PRIVATE Maho::Runtime Maho::UIFeature Maho::Inspect)
    if(MAHO_PLATFORM STREQUAL "MacOS")
        target_sources(${target} PRIVATE "${MAHO_ROOT}/Engine/Runtime/Private/MacOS/MacOSEntryPoint.cpp")
    endif()
    maho_link_plugins(${target} ECS UI Inspect ${ARGN})
    add_test(NAME ${test} COMMAND ${target} WORKING_DIRECTORY "$<TARGET_FILE_DIR:${target}>")
    set_tests_properties(${test} PROPERTIES TIMEOUT 60)
endfunction()
maho_ui_world_contract(MahoUIFeatureTests Gameplay.UIFeature)
maho_ui_world_contract(MahoUIFeatureReplacementTests Gameplay.UIFeatureReplacement OVERRIDES UI=TestUIBackend)

# Exercise RDG's private cache publication and rollback without a GPU or a
# global allocator override. Only the value-type handles come from the RHI API.
add_executable(MahoRDGPipelineCacheTests RDGPipelineCacheTests.cpp)
maho_configure_target(MahoRDGPipelineCacheTests)
target_include_directories(MahoRDGPipelineCacheTests PRIVATE "${MAHO_ROOT}/Plugins/Graphics/RDG/Private")
target_link_libraries(MahoRDGPipelineCacheTests PRIVATE Maho::Core Maho::RHI)
add_test(NAME Integration.RDGPipelineCache COMMAND MahoRDGPipelineCacheTests)
set_tests_properties(Integration.RDGPipelineCache PROPERTIES TIMEOUT 15)

if(MAHO_TEST_EXTERNAL_PROVIDERS)
    # Full RHI (Vulkan 1.3 Core + VMA) + ShaderCompiler (shaderc) + RDG integration suite.
    add_executable(MahoRHIRDGTests RHIRDGTests.cpp "${MAHO_ROOT}/Engine/Runtime/Private/EntryPoint.cpp")
    maho_configure_target(MahoRHIRDGTests)
    target_link_libraries(MahoRHIRDGTests PRIVATE
        Maho::Runtime Maho::Log Maho::Paths Maho::Config Maho::Window
        Maho::RHI Maho::ShaderCompiler Maho::RDG)
    if(MAHO_PLATFORM STREQUAL "MacOS")
        target_sources(MahoRHIRDGTests PRIVATE "${MAHO_ROOT}/Engine/Runtime/Private/MacOS/MacOSEntryPoint.cpp")
    endif()
    maho_link_plugins(MahoRHIRDGTests RDG ShaderCompiler RHI Window Config Paths Log)
    add_test(NAME Integration.RHIRDG COMMAND MahoRHIRDGTests WORKING_DIRECTORY "$<TARGET_FILE_DIR:MahoRHIRDGTests>")
    set_tests_properties(Integration.RHIRDG PROPERTIES TIMEOUT 90
        ENVIRONMENT "VK_LAYER_VALIDATE_SYNC=1")
    include(RHIFailureTests.cmake)

    foreach(name IN ITEMS ShaderCompiler ShaderParameters RenderFrameworkFault)
        set(host Maho${name}Tests)
        add_executable(${host} ${name}Tests.cpp "${MAHO_ROOT}/Engine/Runtime/Private/EntryPoint.cpp")
        maho_configure_target(${host})
        target_link_libraries(${host} PRIVATE Maho::Runtime)
        if(MAHO_PLATFORM STREQUAL "MacOS")
            target_sources(${host} PRIVATE "${MAHO_ROOT}/Engine/Runtime/Private/MacOS/MacOSEntryPoint.cpp")
        endif()
    endforeach()
    target_link_libraries(MahoShaderParametersTests PRIVATE Maho::RHI Maho::RDG Maho::ShaderCompiler Maho::StreamingGPU)
    maho_link_plugins(MahoShaderParametersTests RDG RHI ShaderCompiler Log Config Paths)
    add_test(NAME Integration.ShaderParameters COMMAND MahoShaderParametersTests
        WORKING_DIRECTORY "$<TARGET_FILE_DIR:MahoShaderParametersTests>")
    set_tests_properties(Integration.ShaderParameters PROPERTIES TIMEOUT 90
        ENVIRONMENT "VK_LAYER_VALIDATE_SYNC=1")
    target_link_libraries(MahoShaderCompilerTests PRIVATE Maho::ShaderCompiler Maho::VFS)
    target_link_libraries(MahoRenderFrameworkFaultTests PRIVATE Maho::RenderFramework)
    maho_link_plugins(MahoShaderCompilerTests ShaderCompiler VFS Log)
    add_test(NAME Integration.ShaderCompiler COMMAND MahoShaderCompilerTests
        WORKING_DIRECTORY "$<TARGET_FILE_DIR:MahoShaderCompilerTests>")
    set_tests_properties(Integration.ShaderCompiler PROPERTIES TIMEOUT 45)
    maho_link_plugins(MahoRenderFrameworkFaultTests RDG RHI Config Paths Log OVERRIDES RHI=MahoRHIFaultTest)
    foreach(borrow IN ITEMS 0 1)
        add_test(NAME Integration.RenderFrameworkFault.${borrow} COMMAND MahoRenderFrameworkFaultTests
            WORKING_DIRECTORY "$<TARGET_FILE_DIR:MahoRenderFrameworkFaultTests>")
        set_tests_properties(Integration.RenderFrameworkFault.${borrow} PROPERTIES TIMEOUT 45
            ENVIRONMENT "MAHO_TEST_RHI_FAILURE=Idle;MAHO_TEST_BORROW_RHI=${borrow}")
    endforeach()

    add_executable(MahoRHILifetimeStress RHILifetimeStress.cpp "${MAHO_ROOT}/Engine/Runtime/Private/EntryPoint.cpp")
    maho_configure_target(MahoRHILifetimeStress)
    target_link_libraries(MahoRHILifetimeStress PRIVATE Maho::Runtime Maho::RHI Maho::Config)
    if(MAHO_PLATFORM STREQUAL "MacOS")
        target_sources(MahoRHILifetimeStress PRIVATE "${MAHO_ROOT}/Engine/Runtime/Private/MacOS/MacOSEntryPoint.cpp")
    endif()
    maho_link_plugins(MahoRHILifetimeStress RHI Config Paths Log)
    add_test(NAME Integration.RHILifetimeStress COMMAND MahoRHILifetimeStress
             WORKING_DIRECTORY "$<TARGET_FILE_DIR:MahoRHILifetimeStress>")
    set_tests_properties(Integration.RHILifetimeStress PROPERTIES TIMEOUT 60 SKIP_RETURN_CODE 77 RUN_SERIAL TRUE)

    add_executable(MahoRDGQueueStress RDGQueueStress.cpp "${MAHO_ROOT}/Engine/Runtime/Private/EntryPoint.cpp")
    maho_configure_target(MahoRDGQueueStress)
    target_link_libraries(MahoRDGQueueStress PRIVATE
        Maho::Runtime Maho::Log Maho::Paths Maho::Config Maho::Window
        Maho::RHI Maho::ShaderCompiler Maho::RDG)
    if(MAHO_PLATFORM STREQUAL "MacOS")
        target_sources(MahoRDGQueueStress PRIVATE "${MAHO_ROOT}/Engine/Runtime/Private/MacOS/MacOSEntryPoint.cpp")
    endif()
    maho_link_plugins(MahoRDGQueueStress RDG ShaderCompiler RHI Window Config Paths Log)
    add_test(NAME Integration.RDGQueueStress COMMAND MahoRDGQueueStress WORKING_DIRECTORY "$<TARGET_FILE_DIR:MahoRDGQueueStress>")
    set_tests_properties(Integration.RDGQueueStress PROPERTIES TIMEOUT 75
        ENVIRONMENT "VK_LAYER_VALIDATE_SYNC=1")

    add_executable(MahoRDGGraphStress RDGGraphStress.cpp "${MAHO_ROOT}/Engine/Runtime/Private/EntryPoint.cpp")
    maho_configure_target(MahoRDGGraphStress)
    target_link_libraries(MahoRDGGraphStress PRIVATE Maho::Runtime Maho::RHI Maho::RDG)
    if(MAHO_PLATFORM STREQUAL "MacOS")
        target_sources(MahoRDGGraphStress PRIVATE "${MAHO_ROOT}/Engine/Runtime/Private/MacOS/MacOSEntryPoint.cpp")
    endif()
    maho_link_plugins(MahoRDGGraphStress RDG RHI Config Paths Log)
    add_test(NAME Integration.RDGGraphStress COMMAND MahoRDGGraphStress
        WORKING_DIRECTORY "$<TARGET_FILE_DIR:MahoRDGGraphStress>")
    set_tests_properties(Integration.RDGGraphStress PROPERTIES TIMEOUT 180
        ENVIRONMENT "VK_LAYER_VALIDATE_SYNC=1")

    # Pipeline-extensible Material mechanism layer tests (pure-CPU + 2D/UI, 3D Forward, 3D MRT Deferred, Compute GPU).
    add_executable(MahoMaterialTests MaterialTests.cpp "${MAHO_ROOT}/Engine/Runtime/Private/EntryPoint.cpp")
    maho_configure_target(MahoMaterialTests)
    target_link_libraries(MahoMaterialTests PRIVATE
        Maho::Runtime Maho::Log Maho::Paths Maho::Config Maho::VFS Maho::Reflect Maho::Archive
        Maho::Math Maho::Window Maho::RHI Maho::ShaderCompiler Maho::RDG Maho::Material)
    if(MAHO_PLATFORM STREQUAL "MacOS")
        target_sources(MahoMaterialTests PRIVATE "${MAHO_ROOT}/Engine/Runtime/Private/MacOS/MacOSEntryPoint.cpp")
    endif()
    maho_link_plugins(MahoMaterialTests Log Paths Config VFS Reflect Archive Window RHI ShaderCompiler RDG Material)
    add_test(NAME Integration.Material COMMAND MahoMaterialTests WORKING_DIRECTORY "$<TARGET_FILE_DIR:MahoMaterialTests>")
    set_tests_properties(Integration.Material PROPERTIES TIMEOUT 90)

    add_executable(MahoMaterialLifecycleTests MaterialLifecycleTests.cpp)
    maho_configure_target(MahoMaterialLifecycleTests)
    target_link_libraries(MahoMaterialLifecycleTests PRIVATE Maho::Runtime Maho::Material Maho::Reflect)
    maho_link_plugins(MahoMaterialLifecycleTests Log Reflect Material)
    add_test(NAME Integration.MaterialLifecycle COMMAND MahoMaterialLifecycleTests
        WORKING_DIRECTORY "$<TARGET_FILE_DIR:MahoMaterialLifecycleTests>")
    add_test(NAME Integration.MaterialLifecycle.Blocked COMMAND MahoMaterialLifecycleTests blocked
        WORKING_DIRECTORY "$<TARGET_FILE_DIR:MahoMaterialLifecycleTests>")
    set_tests_properties(Integration.MaterialLifecycle Integration.MaterialLifecycle.Blocked PROPERTIES TIMEOUT 30)

    # Project-level PC pipelines exercise the same public framework in offscreen mode.
    function(maho_add_pc_graphics_test name pipeline)
        set(target "MahoPC${name}Tests")
        set(samples "${MAHO_ROOT}/Samples/GraphicsPC")
        add_executable(${target} "PC${name}Tests.cpp" "${samples}/${pipeline}/${pipeline}.cpp"
            "${MAHO_ROOT}/Engine/Runtime/Private/EntryPoint.cpp")
        maho_configure_target(${target})
        target_include_directories(${target} PRIVATE "${samples}")
        target_link_libraries(${target} PRIVATE Maho::Runtime Maho::RenderFramework Maho::Math Maho::PostProcessRenderFeature Maho::OutputRenderFeature)
        if(MAHO_PLATFORM STREQUAL "MacOS")
            target_sources(${target} PRIVATE "${MAHO_ROOT}/Engine/Runtime/Private/MacOS/MacOSEntryPoint.cpp")
        endif()
        maho_link_plugins(${target} Log Paths Config VFS Reflect Archive RHI ShaderCompiler RDG Material)
        add_test(NAME Integration.PC${name} COMMAND ${target}
            WORKING_DIRECTORY "$<TARGET_FILE_DIR:${target}>")
        add_test(NAME Integration.PC${name}.Stress COMMAND ${target} --stress
            WORKING_DIRECTORY "$<TARGET_FILE_DIR:${target}>")
        set_tests_properties(Integration.PC${name} Integration.PC${name}.Stress PROPERTIES
            TIMEOUT 120 RESOURCE_LOCK GraphicsPC
            ENVIRONMENT "VK_LAYER_VALIDATE_SYNC=1")
    endfunction()
    maho_add_pc_graphics_test(Canvas Canvas2D)
    maho_add_pc_graphics_test(Forward Forward3D)
    target_link_libraries(MahoPCCanvasTests PRIVATE Maho::SpriteRenderFeature)

    function(maho_test_render_pipeline name)
        set(target "Maho${name}PipelineTests")
        add_executable(${target} "${name}PipelineTests.cpp" "${MAHO_ROOT}/Engine/Runtime/Private/EntryPoint.cpp")
        maho_configure_target(${target})
        if(MAHO_PLATFORM STREQUAL "MacOS")
            target_sources(${target} PRIVATE "${MAHO_ROOT}/Engine/Runtime/Private/MacOS/MacOSEntryPoint.cpp")
        endif()
        target_link_libraries(${target} PRIVATE Maho::Runtime Maho::RenderFramework
            Maho::PostProcessRenderFeature Maho::UIRenderFeature Maho::OutputRenderFeature)
        add_test(NAME Graphics.${name}Pipeline COMMAND ${target} WORKING_DIRECTORY "$<TARGET_FILE_DIR:${target}>")
        set_tests_properties(Graphics.${name}Pipeline PROPERTIES TIMEOUT 120 RESOURCE_LOCK GraphicsPC
            ENVIRONMENT "VK_LAYER_VALIDATE_SYNC=1")
    endfunction()
    maho_test_render_pipeline(Temporal)
    target_link_libraries(MahoTemporalPipelineTests PRIVATE Maho::TemporalRenderFeature Maho::Window)
    maho_link_plugins(MahoTemporalPipelineTests Log Paths Config Window ShaderCompiler RHI RDG)
    add_test(NAME Graphics.TemporalPipeline.Window COMMAND MahoTemporalPipelineTests --window
        WORKING_DIRECTORY "$<TARGET_FILE_DIR:MahoTemporalPipelineTests>")
    set_tests_properties(Graphics.TemporalPipeline.Window PROPERTIES TIMEOUT 120 SKIP_RETURN_CODE 77 RESOURCE_LOCK GraphicsPC
        ENVIRONMENT "VK_LAYER_VALIDATE_SYNC=1")
    maho_test_render_pipeline(Sprite)
    target_link_libraries(MahoSpritePipelineTests PRIVATE Maho::SpriteRenderFeature Maho::Math Maho::SpriteCSM Maho::CascadedShadowBackend)
    maho_link_plugins(MahoSpritePipelineTests Log Paths Config VFS Reflect Archive RHI ShaderCompiler RDG Material)
    include(BillboardTests.cmake)
    maho_test_render_pipeline(Forward)
    target_link_libraries(MahoForwardPipelineTests PRIVATE Maho::ForwardRenderFeature Maho::CascadedShadowBackend)
    maho_link_plugins(MahoForwardPipelineTests Log Paths Config RHI ShaderCompiler RDG)
    maho_test_render_pipeline(ForwardOverlay)
    target_link_libraries(MahoForwardOverlayPipelineTests PRIVATE Maho::ForwardHZB Maho::CascadedShadowBackend
        Maho::SpriteRenderFeature Maho::Math)
    maho_link_plugins(MahoForwardOverlayPipelineTests Log Paths Config VFS Reflect Archive RHI ShaderCompiler RDG Material)

    add_executable(MahoShadowFeatureTests ShadowFeatureTests.cpp "${MAHO_ROOT}/Engine/Runtime/Private/EntryPoint.cpp")
    maho_configure_target(MahoShadowFeatureTests)
    target_link_libraries(MahoShadowFeatureTests PRIVATE Maho::Runtime Maho::RenderFramework Maho::CascadedShadowBackend)
    if(MAHO_PLATFORM STREQUAL "MacOS")
        target_sources(MahoShadowFeatureTests PRIVATE "${MAHO_ROOT}/Engine/Runtime/Private/MacOS/MacOSEntryPoint.cpp")
    endif()
    maho_link_plugins(MahoShadowFeatureTests Log Paths Config RHI ShaderCompiler RDG)
    add_test(NAME Graphics.ShadowFeature COMMAND MahoShadowFeatureTests
        WORKING_DIRECTORY "$<TARGET_FILE_DIR:MahoShadowFeatureTests>")
    set_tests_properties(Graphics.ShadowFeature PROPERTIES TIMEOUT 120 RESOURCE_LOCK GraphicsPC
        ENVIRONMENT "VK_LAYER_VALIDATE_SYNC=1")

    # No GI, shadow backend, lighting resolve, raster feature or material service.
    add_executable(MahoClusteredLightTests ClusteredLightTests.cpp "${MAHO_ROOT}/Engine/Runtime/Private/EntryPoint.cpp")
    maho_configure_target(MahoClusteredLightTests)
    target_link_libraries(MahoClusteredLightTests PRIVATE Maho::Runtime Maho::LightCullingRenderFeature)
    if(MAHO_PLATFORM STREQUAL "MacOS")
        target_sources(MahoClusteredLightTests PRIVATE "${MAHO_ROOT}/Engine/Runtime/Private/MacOS/MacOSEntryPoint.cpp")
    endif()
    maho_link_plugins(MahoClusteredLightTests Log Paths Config RHI ShaderCompiler RDG)
    add_test(NAME Graphics.Lighting.Clustered COMMAND MahoClusteredLightTests
        WORKING_DIRECTORY "$<TARGET_FILE_DIR:MahoClusteredLightTests>")
    set_tests_properties(Graphics.Lighting.Clustered PROPERTIES TIMEOUT 120 RESOURCE_LOCK GraphicsPC
        ENVIRONMENT "VK_LAYER_VALIDATE_SYNC=1")

    # Each executable instantiates only its chosen lighting shader layouts.
    function(maho_test_lighting_policy name mode)
        set(target "MahoLighting${name}Tests")
        add_executable(${target} LightingPolicyTests.cpp "${MAHO_ROOT}/Engine/Runtime/Private/EntryPoint.cpp")
        maho_configure_target(${target})
        target_compile_definitions(${target} PRIVATE MAHO_TEST_SHADOW_MODE=${mode})
        target_link_libraries(${target} PRIVATE Maho::Runtime Maho::LightingRenderFeature ${ARGN})
        if(MAHO_PLATFORM STREQUAL "MacOS")
            target_sources(${target} PRIVATE "${MAHO_ROOT}/Engine/Runtime/Private/MacOS/MacOSEntryPoint.cpp")
        endif()
        maho_link_plugins(${target} Log Paths Config RHI ShaderCompiler RDG)
        add_test(NAME Graphics.Lighting.${name} COMMAND ${target}
            WORKING_DIRECTORY "$<TARGET_FILE_DIR:${target}>")
        set_tests_properties(Graphics.Lighting.${name} PROPERTIES TIMEOUT 120 RESOURCE_LOCK GraphicsPC
            ENVIRONMENT "VK_LAYER_VALIDATE_SYNC=1")
    endfunction()
    maho_test_lighting_policy(None 0)
    maho_test_lighting_policy(CSM 1 Maho::CascadedShadowBindings)
    maho_test_lighting_policy(VSM 2 Maho::VirtualShadowBindings)
    maho_test_lighting_policy(Custom 3)
    maho_test_lighting_policy(Mixed 4 Maho::CascadedShadowBindings Maho::VirtualShadowBindings)

    add_executable(MahoGPUDrivenTests GPUDrivenTests.cpp "${MAHO_ROOT}/Engine/Runtime/Private/EntryPoint.cpp")
    maho_configure_target(MahoGPUDrivenTests)
    # White-box admission test for mixed old/new allocation ownership.
    target_sources(MahoGPUDrivenTests PRIVATE GPUDrivenAdmissionTests.cpp ShadowVertexTests.cpp)
    set_source_files_properties(GPUDrivenAdmissionTests.cpp ShadowVertexTests.cpp PROPERTIES
        INCLUDE_DIRECTORIES "${MAHO_ROOT}/Plugins/Graphics/Features/GeometryRenderFeature/Private")
    target_link_libraries(MahoGPUDrivenTests PRIVATE Maho::MaterialBaking Maho::Runtime Maho::SpriteRenderFeature Maho::PostProcessRenderFeature Maho::OutputRenderFeature Maho::GPUDrivenBackend
        Maho::GeometryRenderFeature Maho::HZBRenderFeature Maho::LightingRenderFeature Maho::UIRenderFeature Maho::RenderScene Maho::RenderSceneGraphics Maho::SpatialAccel Maho::NanoMesh Maho::StreamingGPU Maho::VFS
        Maho::SurfaceCache Maho::VirtualShadowMap Maho::GPUDrivenShadowCasters Maho::GPUDrivenCascadeCasters
        Maho::CascadedShadowBackend Maho::VirtualShadowBackend)
    if(MAHO_PLATFORM STREQUAL "MacOS")
        target_sources(MahoGPUDrivenTests PRIVATE "${MAHO_ROOT}/Engine/Runtime/Private/MacOS/MacOSEntryPoint.cpp")
    endif()
    maho_link_plugins(MahoGPUDrivenTests Log Paths Config VFS Reflect Archive RHI ShaderCompiler RDG Material RenderScene SpatialAccel)
    add_test(NAME Graphics.GPUDriven COMMAND MahoGPUDrivenTests
        WORKING_DIRECTORY "$<TARGET_FILE_DIR:MahoGPUDrivenTests>")
    set_tests_properties(Graphics.GPUDriven PROPERTIES TIMEOUT 120 RESOURCE_LOCK GraphicsPC
        ENVIRONMENT "VK_LAYER_VALIDATE_SYNC=1")

    set(replay_root "${MAHO_ROOT}/Samples/GraphicsValidation")
    add_executable(MahoSceneReplayTests SceneReplayTests.cpp
        "${replay_root}/Private/Scene.cpp" "${replay_root}/Private/Replay.cpp" "${replay_root}/Private/Metrics.cpp"
        "${MAHO_ROOT}/Engine/Runtime/Private/EntryPoint.cpp")
    maho_configure_target(MahoSceneReplayTests)
    target_include_directories(MahoSceneReplayTests PRIVATE "${replay_root}/Public")
    target_link_libraries(MahoSceneReplayTests PRIVATE Maho::Runtime Maho::SpriteRenderFeature Maho::PostProcessRenderFeature Maho::OutputRenderFeature Maho::GPUDrivenBackend Maho::TemporalRenderFeature
        Maho::GeometryRenderFeature Maho::HZBRenderFeature Maho::LightingRenderFeature Maho::UIRenderFeature Maho::RenderScene Maho::RenderSceneGraphics Maho::SpatialAccel Maho::NanoMesh Maho::StreamingGPU Maho::VFS
        Maho::SurfaceCache Maho::VirtualShadowMap Maho::GPUDrivenShadowCasters Maho::GPUDrivenCascadeCasters
        Maho::CascadedShadowBackend Maho::VirtualShadowBackend)
    if(MAHO_PLATFORM STREQUAL "MacOS")
        target_sources(MahoSceneReplayTests PRIVATE "${MAHO_ROOT}/Engine/Runtime/Private/MacOS/MacOSEntryPoint.cpp")
    endif()
    maho_link_plugins(MahoSceneReplayTests Log Paths Config VFS Reflect Archive RHI ShaderCompiler RDG Material RenderScene SpatialAccel)
    add_test(NAME Graphics.SceneReplay COMMAND MahoSceneReplayTests
        WORKING_DIRECTORY "$<TARGET_FILE_DIR:MahoSceneReplayTests>")
    set_tests_properties(Graphics.SceneReplay PROPERTIES TIMEOUT 180 RESOURCE_LOCK GraphicsPC
        ENVIRONMENT "VK_LAYER_VALIDATE_SYNC=1")

    add_test(NAME Graphics.SceneReplay.Temporal COMMAND MahoSceneReplayTests
        --temporal --sorted-alpha --single-queue --output Saved/SceneReplayTemporal
        WORKING_DIRECTORY "$<TARGET_FILE_DIR:MahoSceneReplayTests>")
    set_tests_properties(Graphics.SceneReplay.Temporal PROPERTIES TIMEOUT 180 RESOURCE_LOCK GraphicsPC
        ENVIRONMENT "VK_LAYER_VALIDATE_SYNC=1")

    # RenderFramework build-time pruning verification: links ONLY Log + Paths + Config + RHI + RDG (ZERO Material/ShaderCompiler/Window).
    add_executable(MahoRenderFrameworkPrunedTests RenderFrameworkPrunedTests.cpp "${MAHO_ROOT}/Engine/Runtime/Private/EntryPoint.cpp")
    maho_configure_target(MahoRenderFrameworkPrunedTests)
    target_link_libraries(MahoRenderFrameworkPrunedTests PRIVATE Maho::Runtime Maho::RenderFramework)
    if(MAHO_PLATFORM STREQUAL "MacOS")
        target_sources(MahoRenderFrameworkPrunedTests PRIVATE "${MAHO_ROOT}/Engine/Runtime/Private/MacOS/MacOSEntryPoint.cpp")
    endif()
    maho_link_plugins(MahoRenderFrameworkPrunedTests RDG RHI Config Paths Log)
    add_test(NAME Integration.RenderFrameworkPruned COMMAND MahoRenderFrameworkPrunedTests WORKING_DIRECTORY "$<TARGET_FILE_DIR:MahoRenderFrameworkPrunedTests>")
    set_tests_properties(Integration.RenderFrameworkPruned PROPERTIES TIMEOUT 90)

    # RenderFramework full profile, capability negotiation, rollback & symmetric Gameplay<->Render hand-off tests.
    add_executable(MahoRenderFrameworkTests RenderFrameworkTests.cpp "${MAHO_ROOT}/Engine/Runtime/Private/EntryPoint.cpp")
    maho_configure_target(MahoRenderFrameworkTests)
    target_link_libraries(MahoRenderFrameworkTests PRIVATE
        Maho::Runtime Maho::GameplayFramework Maho::RenderFramework)
    if(MAHO_PLATFORM STREQUAL "MacOS")
        target_sources(MahoRenderFrameworkTests PRIVATE "${MAHO_ROOT}/Engine/Runtime/Private/MacOS/MacOSEntryPoint.cpp")
    endif()
    maho_link_plugins(MahoRenderFrameworkTests Log Paths Config VFS Reflect Archive RHI ShaderCompiler RDG Material ECS)
    add_test(NAME Integration.RenderFramework COMMAND MahoRenderFrameworkTests WORKING_DIRECTORY "$<TARGET_FILE_DIR:MahoRenderFrameworkTests>")
    set_tests_properties(Integration.RenderFramework PROPERTIES TIMEOUT 90)
endif()

include("${CMAKE_CURRENT_LIST_DIR}/PhysicsTests.cmake")

# Math, entity identity and world origin foundation tests.
add_executable(MahoMathTests MathTests.cpp)
maho_configure_target(MahoMathTests)
target_link_libraries(MahoMathTests PRIVATE Maho::Math Maho::EntityTypes Maho::WorldOriginTracker)
add_test(NAME Gameplay.Math COMMAND MahoMathTests WORKING_DIRECTORY "$<TARGET_FILE_DIR:MahoMathTests>")
set_tests_properties(Gameplay.Math PROPERTIES TIMEOUT 30)

include(AnimationTests.cmake)
include(NavigationTests.cmake)
include(WorldBackendsTests.cmake)
include(MotionMatchingTests.cmake)
include(GameplayReplayTests.cmake)
include(ReplicationTests.cmake)
include(MotionFeatureTests.cmake)
include(AnimationSkinTests.cmake)
include(DecisionFeatureTests.cmake)
if(MAHO_TEST_EXTERNAL_PROVIDERS)
    include(MediaFeatureTests.cmake)
endif()

# A bare world requires only the ECS module. Exercise both provider choices.
include(GameplayIsolationTests.cmake)
include(RenderSceneTests.cmake)

add_executable(MahoStreamingCoreTests StreamingCoreTests.cpp)
maho_configure_target(MahoStreamingCoreTests)
target_link_libraries(MahoStreamingCoreTests PRIVATE Maho::StreamingCore)
add_test(NAME Asset.StreamingCore COMMAND MahoStreamingCoreTests)

add_executable(MahoGPUDrivenBackendTests GPUDrivenBackendTests.cpp)
maho_configure_target(MahoGPUDrivenBackendTests)
target_link_libraries(MahoGPUDrivenBackendTests PRIVATE Maho::GPUDrivenBackend)
add_test(NAME Graphics.GPUDrivenBackend COMMAND MahoGPUDrivenBackendTests)

# The UI snapshot is independently usable by tools without either framework.
add_library(MahoUIDrawTypesContract OBJECT UIDrawTypesContract.cpp)
maho_configure_target(MahoUIDrawTypesContract)
target_link_libraries(MahoUIDrawTypesContract PRIVATE Maho::UIDrawTypes)

# Compile each preset in isolation as well as together so another preset cannot mask a missing dependency.
add_library(MahoGameplayComponentContracts OBJECT GameplayComponentContracts.cpp)
maho_configure_target(MahoGameplayComponentContracts)
target_compile_definitions(MahoGameplayComponentContracts PRIVATE MAHO_TEST_ALL_COMPONENTS)
foreach(domain IN ITEMS Scene Render Physics Navigation Animation AI Audio Script UI)
    get_target_property(component_type Maho::${domain}Component TYPE)
    if(NOT component_type STREQUAL "INTERFACE_LIBRARY")
        message(FATAL_ERROR "Maho::${domain}Component must remain a header-only contract")
    endif()
    set(isolated Maho${domain}ComponentContract)
    add_library(${isolated} OBJECT GameplayComponentContracts.cpp)
    maho_configure_target(${isolated})
    string(TOUPPER "${domain}" upper)
    target_compile_definitions(${isolated} PRIVATE MAHO_TEST_${upper}_COMPONENT)
    target_link_libraries(${isolated} PRIVATE Maho::${domain}Component)
    target_link_libraries(MahoGameplayComponentContracts PRIVATE Maho::${domain}Component)
    add_dependencies(MahoGameplayComponentContracts ${isolated})
endforeach()
unset(component_type)
unset(isolated)
unset(upper)

add_executable(MahoGameplayPruned2DTests GameplayPruned2DTests.cpp "${MAHO_ROOT}/Engine/Runtime/Private/EntryPoint.cpp")
maho_configure_target(MahoGameplayPruned2DTests)
target_link_libraries(MahoGameplayPruned2DTests PRIVATE Maho::Runtime Maho::GameplayFramework Maho::SceneSpatialBridge)
if(MAHO_PLATFORM STREQUAL "MacOS")
    target_sources(MahoGameplayPruned2DTests PRIVATE "${MAHO_ROOT}/Engine/Runtime/Private/MacOS/MacOSEntryPoint.cpp")
endif()
maho_link_plugins(MahoGameplayPruned2DTests SpatialAccel ECS)
add_test(NAME Gameplay.Pruned2D COMMAND MahoGameplayPruned2DTests WORKING_DIRECTORY "$<TARGET_FILE_DIR:MahoGameplayPruned2DTests>")
set_tests_properties(Gameplay.Pruned2D PROPERTIES TIMEOUT 60)

# Gameplay v2 full mechanism contract + concurrency + fault-injection + OpenWorld E2E tests
# Exercises the optional scene feature without a scene module or a sample dependency.
include(SceneAssetLoadTests.cmake)
add_executable(MahoSceneAssetCodecTests SceneAssetCodecTests.cpp)
maho_configure_target(MahoSceneAssetCodecTests)
target_link_libraries(MahoSceneAssetCodecTests PRIVATE Maho::Asset)
add_test(NAME Asset.SceneAssetCodec COMMAND MahoSceneAssetCodecTests)
add_executable(MahoSceneCompositionTests SceneCompositionTests.cpp)
maho_configure_target(MahoSceneCompositionTests)
target_link_libraries(MahoSceneCompositionTests PRIVATE Maho::SceneFeature)
add_test(NAME Gameplay.SceneComposition COMMAND MahoSceneCompositionTests)

foreach(case IN ITEMS SceneAssemblyStress SceneAssemblyContracts SceneAssemblyStreaming)
    add_executable(Maho${case} ${case}.cpp "${MAHO_ROOT}/Engine/Runtime/Private/EntryPoint.cpp")
    maho_configure_target(Maho${case})
    target_link_libraries(Maho${case} PRIVATE Maho::Runtime Maho::SceneFeature)
    if(MAHO_PLATFORM STREQUAL "MacOS")
        target_sources(Maho${case} PRIVATE "${MAHO_ROOT}/Engine/Runtime/Private/MacOS/MacOSEntryPoint.cpp")
    endif()
    if(case STREQUAL "SceneAssemblyStreaming")
        maho_link_plugins(Maho${case} ECS WorldPartition)
    else()
        maho_link_plugins(Maho${case} ECS)
    endif()
    add_test(NAME Gameplay.${case} COMMAND Maho${case} WORKING_DIRECTORY "$<TARGET_FILE_DIR:Maho${case}>")
    set_tests_properties(Gameplay.${case} PROPERTIES TIMEOUT 180)
endforeach()

include(PhysicsOverlapTests.cmake)
add_executable(MahoGameplayWorldTests GameplayWorldTests.cpp "${MAHO_ROOT}/Engine/Runtime/Private/EntryPoint.cpp")
maho_configure_target(MahoGameplayWorldTests)
target_link_libraries(MahoGameplayWorldTests PRIVATE Maho::Runtime Maho::SceneFeature)
if(MAHO_PLATFORM STREQUAL "MacOS")
    target_sources(MahoGameplayWorldTests PRIVATE "${MAHO_ROOT}/Engine/Runtime/Private/MacOS/MacOSEntryPoint.cpp")
endif()
maho_link_plugins(MahoGameplayWorldTests SpatialAccel WorldPartition SpatialLease ECS)
add_test(NAME Gameplay.WorldE2E COMMAND MahoGameplayWorldTests WORKING_DIRECTORY "$<TARGET_FILE_DIR:MahoGameplayWorldTests>")
set_tests_properties(Gameplay.WorldE2E PROPERTIES TIMEOUT 60)

add_executable(MahoGameplayStress GameplayStress.cpp "${MAHO_ROOT}/Engine/Runtime/Private/EntryPoint.cpp")
maho_configure_target(MahoGameplayStress)
target_link_libraries(MahoGameplayStress PRIVATE Maho::Runtime Maho::SceneFeature)
if(MAHO_PLATFORM STREQUAL "MacOS")
    target_sources(MahoGameplayStress PRIVATE "${MAHO_ROOT}/Engine/Runtime/Private/MacOS/MacOSEntryPoint.cpp")
endif()
maho_link_plugins(MahoGameplayStress SpatialAccel WorldPartition SpatialLease ECS)
add_test(NAME Gameplay.Stress COMMAND MahoGameplayStress WORKING_DIRECTORY "$<TARGET_FILE_DIR:MahoGameplayStress>")
add_test(NAME Gameplay.StressBoundaries COMMAND MahoGameplayStress --boundaries WORKING_DIRECTORY "$<TARGET_FILE_DIR:MahoGameplayStress>")
set_tests_properties(Gameplay.Stress Gameplay.StressBoundaries PROPERTIES TIMEOUT 180)

if(MAHO_TEST_EXTERNAL_PROVIDERS)
    add_executable(MahoWorldAssetTests WorldAssetTests.cpp "${MAHO_ROOT}/Engine/Runtime/Private/EntryPoint.cpp")
    maho_configure_target(MahoWorldAssetTests)
    target_link_libraries(MahoWorldAssetTests PRIVATE Maho::Runtime Maho::SceneFeature Maho::VFS Maho::Asset)
    if(MAHO_PLATFORM STREQUAL "MacOS")
        target_sources(MahoWorldAssetTests PRIVATE "${MAHO_ROOT}/Engine/Runtime/Private/MacOS/MacOSEntryPoint.cpp")
    endif()
    maho_link_plugins(MahoWorldAssetTests VFS Asset SpatialAccel ECS)
    add_test(NAME Gameplay.WorldAssets COMMAND MahoWorldAssetTests WORKING_DIRECTORY "$<TARGET_FILE_DIR:MahoWorldAssetTests>")
    set_tests_properties(Gameplay.WorldAssets PROPERTIES TIMEOUT 60)
endif()

include(MaterialXAssetTests.cmake)
include(MaterialXRenderTests.cmake)
if(MAHO_TEST_EXTERNAL_PROVIDERS AND TARGET Maho::AssetCompiler AND MAHO_ASSET_MATERIALX)
    add_executable(MahoMaterialXCompilerTests MaterialXCompilerTests.cpp
        "${MAHO_ROOT}/Engine/Runtime/Private/EntryPoint.cpp")
    maho_configure_target(MahoMaterialXCompilerTests)
    target_link_libraries(MahoMaterialXCompilerTests PRIVATE Maho::Runtime Maho::AssetCompiler)
    if(MAHO_PLATFORM STREQUAL "MacOS")
        target_sources(MahoMaterialXCompilerTests PRIVATE "${MAHO_ROOT}/Engine/Runtime/Private/MacOS/MacOSEntryPoint.cpp")
    endif()
    maho_link_plugins(MahoMaterialXCompilerTests)
    add_test(NAME Integration.MaterialXCompiler COMMAND MahoMaterialXCompilerTests
        WORKING_DIRECTORY "$<TARGET_FILE_DIR:MahoMaterialXCompilerTests>")
    set_tests_properties(Integration.MaterialXCompiler PROPERTIES TIMEOUT 120)
endif()
if(MAHO_TEST_EXTERNAL_PROVIDERS AND TARGET Maho::AssetCompiler)
    # Asset Pipeline E2E: Single-pass offline DCC -> .masset/.mpak (Texture BC7/ASTC, StaticMesh+LOD+Meshlets,
    # SkeletalMesh+Skeleton+Animation, Audio PCM pages, DataAsset, 2-level DDC) + Runtime AssetIO async streaming.
    add_executable(MahoAssetPipelineTests AssetPipelineTests.cpp "${MAHO_ROOT}/Engine/Runtime/Private/EntryPoint.cpp")
    maho_configure_target(MahoAssetPipelineTests)
    target_link_libraries(MahoAssetPipelineTests PRIVATE
        Maho::Runtime Maho::Log Maho::VFS Maho::Asset Maho::AssetCompiler Maho::SceneFeature)
    if(MAHO_PLATFORM STREQUAL "MacOS")
        target_sources(MahoAssetPipelineTests PRIVATE "${MAHO_ROOT}/Engine/Runtime/Private/MacOS/MacOSEntryPoint.cpp")
    endif()
    maho_link_plugins(MahoAssetPipelineTests Log VFS Asset ECS WorldPartition)
    add_test(NAME Integration.AssetPipeline COMMAND MahoAssetPipelineTests WORKING_DIRECTORY "$<TARGET_FILE_DIR:MahoAssetPipelineTests>")
    set_tests_properties(Integration.AssetPipeline PROPERTIES TIMEOUT 120)

    add_executable(MahoSceneCompilerTests SceneCompilerTests.cpp "${MAHO_ROOT}/Engine/Runtime/Private/EntryPoint.cpp")
    maho_configure_target(MahoSceneCompilerTests)
    target_link_libraries(MahoSceneCompilerTests PRIVATE
        Maho::Runtime Maho::VFS Maho::Asset Maho::AssetCompiler Maho::SceneFeature)
    if(MAHO_PLATFORM STREQUAL "MacOS")
        target_sources(MahoSceneCompilerTests PRIVATE "${MAHO_ROOT}/Engine/Runtime/Private/MacOS/MacOSEntryPoint.cpp")
    endif()
    maho_link_plugins(MahoSceneCompilerTests VFS Asset)
    add_test(NAME Integration.SceneCompiler COMMAND MahoSceneCompilerTests
        WORKING_DIRECTORY "$<TARGET_FILE_DIR:MahoSceneCompilerTests>")
    set_tests_properties(Integration.SceneCompiler PROPERTIES TIMEOUT 120)
endif()

# Asset plugin build-time replacement contract test (R1-4).
maho_add_plugin(NAME AlternativeAssetProvider MODULE Asset SOURCES AlternativeAssetProvider.cpp
                PRIVATE_DEPS Maho::Asset Maho::VFS)
add_executable(MahoAssetReplacementTests AssetReplacementTests.cpp "${MAHO_ROOT}/Engine/Runtime/Private/EntryPoint.cpp")
maho_configure_target(MahoAssetReplacementTests)
target_link_libraries(MahoAssetReplacementTests PRIVATE Maho::Runtime Maho::Asset)
if(MAHO_PLATFORM STREQUAL "MacOS")
    target_sources(MahoAssetReplacementTests PRIVATE "${MAHO_ROOT}/Engine/Runtime/Private/MacOS/MacOSEntryPoint.cpp")
endif()
maho_link_plugins(MahoAssetReplacementTests VFS Asset OVERRIDES Asset=AlternativeAssetProvider)
add_test(NAME Integration.AssetReplacement COMMAND MahoAssetReplacementTests WORKING_DIRECTORY "$<TARGET_FILE_DIR:MahoAssetReplacementTests>")
set_tests_properties(Integration.AssetReplacement PROPERTIES TIMEOUT 45)

if(MAHO_TEST_EXTERNAL_PROVIDERS)
    # Agent-First Observability & Introspection E2E test (TaskGraph/ThreadedServer trace, CriticalPath,
    # Spike capture, ECS<->Reflect, SpatialAccel, WorldPartition, RHI/RDG/Material/Asset, PNG health, Live IPC).
    add_executable(MahoInspectTests InspectTests.cpp "${MAHO_ROOT}/Engine/Runtime/Private/EntryPoint.cpp")
    maho_configure_target(MahoInspectTests)
    target_link_libraries(MahoInspectTests PRIVATE
        Maho::Runtime Maho::Log Maho::Reflect Maho::Inspect Maho::Asset
        Maho::RHI Maho::RDG Maho::Material Maho::ECS Maho::SpatialAccel Maho::WorldPartition)
    if(MAHO_PLATFORM STREQUAL "MacOS")
        target_sources(MahoInspectTests PRIVATE "${MAHO_ROOT}/Engine/Runtime/Private/MacOS/MacOSEntryPoint.cpp")
    endif()
    maho_link_plugins(MahoInspectTests Log Paths Config VFS Name Reflect Archive
        ShaderCompiler RHI RDG Material Asset ECS SpatialAccel WorldPartition Inspect)
    add_test(NAME Integration.Inspect COMMAND MahoInspectTests WORKING_DIRECTORY "$<TARGET_FILE_DIR:MahoInspectTests>")
    set_tests_properties(Integration.Inspect PROPERTIES TIMEOUT 90)
endif()

# Inspect plugin build-time replacement contract test (R1-4).
maho_add_plugin(NAME AlternativeInspectProvider MODULE Inspect SOURCES AlternativeInspectProvider.cpp
                PRIVATE_DEPS Maho::Inspect)
add_executable(MahoInspectReplacementTests InspectReplacementTests.cpp "${MAHO_ROOT}/Engine/Runtime/Private/EntryPoint.cpp")
maho_configure_target(MahoInspectReplacementTests)
target_link_libraries(MahoInspectReplacementTests PRIVATE Maho::Runtime Maho::Inspect)
if(MAHO_PLATFORM STREQUAL "MacOS")
    target_sources(MahoInspectReplacementTests PRIVATE "${MAHO_ROOT}/Engine/Runtime/Private/MacOS/MacOSEntryPoint.cpp")
endif()
maho_link_plugins(MahoInspectReplacementTests Inspect OVERRIDES Inspect=AlternativeInspectProvider)
add_test(NAME Integration.InspectReplacement COMMAND MahoInspectReplacementTests WORKING_DIRECTORY "$<TARGET_FILE_DIR:MahoInspectReplacementTests>")
set_tests_properties(Integration.InspectReplacement PROPERTIES TIMEOUT 45)

if(MAHO_TEST_EXTERNAL_PROVIDERS)
    # Script abstraction layer + default Lua 5.4 backend contract test (eval, 0-based marshalling,
    # bytecode, VFS require + hot-reload, host functions, object/closure handles, IReflect bridge,
    # strict sandbox, instruction & FMemory limits, multi-VM isolation).
    add_executable(MahoScriptTests ScriptTests.cpp "${MAHO_ROOT}/Engine/Runtime/Private/EntryPoint.cpp")
    maho_configure_target(MahoScriptTests)
    target_link_libraries(MahoScriptTests PRIVATE
        Maho::Runtime Maho::Log Maho::VFS Maho::Reflect Maho::Script)
    if(MAHO_PLATFORM STREQUAL "MacOS")
        target_sources(MahoScriptTests PRIVATE "${MAHO_ROOT}/Engine/Runtime/Private/MacOS/MacOSEntryPoint.cpp")
    endif()
    maho_link_plugins(MahoScriptTests Log VFS Reflect Script)
    add_test(NAME Integration.Script COMMAND MahoScriptTests WORKING_DIRECTORY "$<TARGET_FILE_DIR:MahoScriptTests>")
    set_tests_properties(Integration.Script PROPERTIES TIMEOUT 60)
    include(GameplayScriptTests.cmake)
    add_executable(MahoWoodenDoorTests WoodenDoorTests.cpp "${MAHO_ROOT}/Engine/Runtime/Private/EntryPoint.cpp")
    maho_configure_target(MahoWoodenDoorTests)
    target_link_libraries(MahoWoodenDoorTests PRIVATE Maho::Runtime Maho::SceneFeature Maho::ScriptFeature Maho::RenderFeature)
    if(MAHO_PLATFORM STREQUAL "MacOS")
        target_sources(MahoWoodenDoorTests PRIVATE "${MAHO_ROOT}/Engine/Runtime/Private/MacOS/MacOSEntryPoint.cpp")
    endif()
    maho_link_plugins(MahoWoodenDoorTests ECS Script Log VFS Reflect RenderScene)
    add_test(NAME Gameplay.WoodenDoor COMMAND MahoWoodenDoorTests WORKING_DIRECTORY "$<TARGET_FILE_DIR:MahoWoodenDoorTests>")
    set_tests_properties(Gameplay.WoodenDoor PROPERTIES TIMEOUT 60)
endif()

# Script plugin build-time replacement contract test (R1-4: swap Lua54 for an alternative language backend).
maho_add_plugin(NAME AlternativeScriptBackend MODULE Script SOURCES AlternativeScriptBackend.cpp
                PRIVATE_DEPS Maho::Script)
add_executable(MahoScriptReplacementTests ScriptReplacementTests.cpp "${MAHO_ROOT}/Engine/Runtime/Private/EntryPoint.cpp")
maho_configure_target(MahoScriptReplacementTests)
target_link_libraries(MahoScriptReplacementTests PRIVATE Maho::Runtime Maho::Script)
if(MAHO_PLATFORM STREQUAL "MacOS")
    target_sources(MahoScriptReplacementTests PRIVATE "${MAHO_ROOT}/Engine/Runtime/Private/MacOS/MacOSEntryPoint.cpp")
endif()
maho_link_plugins(MahoScriptReplacementTests Script OVERRIDES Script=AlternativeScriptBackend)
add_test(NAME Integration.ScriptReplacement COMMAND MahoScriptReplacementTests WORKING_DIRECTORY "$<TARGET_FILE_DIR:MahoScriptReplacementTests>")
set_tests_properties(Integration.ScriptReplacement PROPERTIES TIMEOUT 45)

if(MAHO_TEST_EXTERNAL_PROVIDERS)
    # Runtime Audio plugin integration test (software mixer, 2D spatialization, voice stealing, .masset AudioClip, miniaudio/null fallback).
    add_executable(MahoAudioTests AudioTests.cpp "${MAHO_ROOT}/Engine/Runtime/Private/EntryPoint.cpp")
    maho_configure_target(MahoAudioTests)
    target_link_libraries(MahoAudioTests PRIVATE Maho::Runtime Maho::Audio)
    if(MAHO_PLATFORM STREQUAL "MacOS")
        target_sources(MahoAudioTests PRIVATE "${MAHO_ROOT}/Engine/Runtime/Private/MacOS/MacOSEntryPoint.cpp")
    endif()
    maho_link_plugins(MahoAudioTests Log Audio)
    add_test(NAME Integration.Audio COMMAND MahoAudioTests WORKING_DIRECTORY "$<TARGET_FILE_DIR:MahoAudioTests>")
    set_tests_properties(Integration.Audio PROPERTIES TIMEOUT 45)

    # Core host exercise with controlled Async admission, rollback and outstanding leases.
    add_executable(MahoAudioStopTests AudioStopTests.cpp)
    maho_configure_target(MahoAudioStopTests)
    target_link_libraries(MahoAudioStopTests PRIVATE Maho::Runtime Maho::Audio)
    maho_link_plugins(MahoAudioStopTests Audio)
    add_test(NAME Integration.AudioStop COMMAND MahoAudioStopTests WORKING_DIRECTORY "$<TARGET_FILE_DIR:MahoAudioStopTests>")
    set_tests_properties(Integration.AudioStop PROPERTIES TIMEOUT 45)

    # Independent draw consumer without UI, Gameplay, Input or Window.
    add_executable(MahoUIRenderOnlyTests UIRenderOnlyTests.cpp "${MAHO_ROOT}/Engine/Runtime/Private/EntryPoint.cpp")
    maho_configure_target(MahoUIRenderOnlyTests)
    target_link_libraries(MahoUIRenderOnlyTests PRIVATE Maho::Runtime Maho::PostProcessRenderFeature Maho::OutputRenderFeature Maho::UIRenderFeature)
    if(MAHO_PLATFORM STREQUAL "MacOS")
        target_sources(MahoUIRenderOnlyTests PRIVATE "${MAHO_ROOT}/Engine/Runtime/Private/MacOS/MacOSEntryPoint.cpp")
    endif()
    maho_link_plugins(MahoUIRenderOnlyTests Log Paths Config ShaderCompiler RHI RDG)
    add_test(NAME Integration.UIRenderOnly COMMAND MahoUIRenderOnlyTests WORKING_DIRECTORY "$<TARGET_FILE_DIR:MahoUIRenderOnlyTests>")
    set_tests_properties(Integration.UIRenderOnly PROPERTIES TIMEOUT 60)

    # Consume frozen UI packets through actual RDG/RHI draws.
    add_executable(MahoUIRenderFeatureTests UIRenderFeatureTests.cpp "${MAHO_ROOT}/Engine/Runtime/Private/EntryPoint.cpp")
    maho_configure_target(MahoUIRenderFeatureTests)
    target_link_libraries(MahoUIRenderFeatureTests PRIVATE
        Maho::Runtime Maho::UIFeature Maho::Input Maho::Window Maho::RenderFramework Maho::UIRenderFeature)
    if(MAHO_PLATFORM STREQUAL "MacOS")
        target_sources(MahoUIRenderFeatureTests PRIVATE "${MAHO_ROOT}/Engine/Runtime/Private/MacOS/MacOSEntryPoint.cpp")
    endif()
    maho_link_plugins(MahoUIRenderFeatureTests Log Paths Config Window Input ECS UI ShaderCompiler RHI RDG)
    add_test(NAME Integration.UIRenderFeature COMMAND MahoUIRenderFeatureTests WORKING_DIRECTORY "$<TARGET_FILE_DIR:MahoUIRenderFeatureTests>")
    set_tests_properties(Integration.UIRenderFeature PROPERTIES TIMEOUT 60)
endif()

# Distinguish headers on the compiler's default search path from leaked provider includes.
set(implicit_headers "")
foreach(dir IN LISTS CMAKE_CXX_IMPLICIT_INCLUDE_DIRECTORIES)
    foreach(header IN ITEMS miniaudio lua imgui)
        if(EXISTS "${dir}/${header}.h")
            list(APPEND implicit_headers "MAHO_IMPLICIT_${header}")
        endif()
    endforeach()
endforeach()

# Compile each service contract without any feature, registry or backend implementation.
foreach(backend IN ITEMS RenderScene AI Animation Physics Navigation SpatialAccel SpatialLease WorldPartition Audio Script Replication)
    set(isolated Maho${backend}BackendContract)
    add_library(${isolated} OBJECT GameplayBackendContract.cpp)
    maho_configure_target(${isolated})
    target_compile_definitions(${isolated} PRIVATE MAHO_BACKEND_HEADER="${backend}/I${backend}.h" ${implicit_headers})
    target_link_libraries(${isolated} PRIVATE Maho::${backend})
endforeach()
unset(isolated)
unset(implicit_headers)
