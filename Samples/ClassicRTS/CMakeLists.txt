# The project is selected by MAHO_APPLICATION_DIR. No source-tree integration.
add_executable(ClassicRTS
    Private/Main.cpp
    Private/Model/Catalog.cpp
    Private/Model/Maps.cpp
    Private/Model/Match.cpp
    Private/Model/Detection.cpp
    Private/Gameplay/Session.cpp
    Private/Gameplay/Battle.cpp
    Private/Gameplay/Recovery.cpp
    Private/Gameplay/Opening.cpp
    Private/Gameplay/Production.cpp
    Private/Gameplay/Resources.cpp
    Private/Gameplay/Transport.cpp
    Private/Gameplay/Intelligence.cpp
    Private/Gameplay/Deployment.cpp
    Private/Gameplay/Sales.cpp
    Private/Gameplay/Tactics.cpp
    Private/Gameplay/Support.cpp
    Private/Gameplay/Parasite.cpp
    Private/Gameplay/Departure.cpp
    Private/Gameplay/DeparturePath.cpp
    Private/Gameplay/Scoring.cpp
    Private/Gameplay/Traffic.cpp
    Private/Gameplay/Routes.cpp
    Private/Gameplay/Sight.cpp
    Private/UI/Controller.cpp
    Private/UI/Footer.cpp
    Private/UI/Bindings.cpp
    Private/UI/Orders.cpp
    Private/UI/Route.cpp
    Private/UI/Saves.cpp
    Private/UI/Navigation.cpp
    Private/UI/Painter.cpp
    Private/Tests/QuickStart.cpp
    Private/Tests/Smoke.cpp
    Private/Tests/Interaction.cpp
    Private/Tests/CommandInput.cpp
    Private/Tests/Footer.cpp
    Private/Tests/Bindings.cpp
    Private/Tests/Routes.cpp
    Private/Tests/Sight.cpp
    Private/Tests/Detection.cpp
    Private/Tests/Intelligence.cpp
    Private/Tests/Deployment.cpp
    Private/Tests/Sales.cpp
    Private/Tests/Hospital.cpp
    Private/Tests/Recovery.cpp
    Private/Tests/Emergency.cpp
    Private/Tests/Support.cpp
    Private/Tests/Parasite.cpp
    Private/Tests/Commander.cpp
    Private/Tests/AutoRepair.cpp
    Private/Tests/ProductionQueue.cpp
    Private/Tests/ForceReference.cpp
    Private/Tests/Traffic.cpp
    Private/Tests/Outcome.cpp
    Private/Tests/Score.cpp
    Private/Tests/Departure.cpp
    Private/Tests/Plot.cpp
    Private/Tests/Reference.cpp
    Private/Tests/Storm.cpp
    Private/Tests/Economy.cpp
    Private/Tests/Transport.cpp
    Private/Tests/Maps.cpp
    Private/Tests/OpeningReference.cpp
    Private/Tests/Picking.cpp
    Private/Tests/Saves.cpp
    Private/Tests/Navigation.cpp
    Private/Tests/Resize.cpp
    "${MAHO_ROOT}/Engine/Runtime/Private/EntryPoint.cpp")
maho_configure_target(ClassicRTS)
if(WIN32)
    set_target_properties(ClassicRTS PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY_SHIPPING "${MAHO_ROOT}/Binaries/Windows/x64/ClassicRTS")
    add_custom_command(TARGET ClassicRTS POST_BUILD
        COMMAND "${CMAKE_COMMAND}" -E copy_if_different
            "$ENV{VULKAN_SDK}/Bin/shaderc_shared.dll" "$<TARGET_FILE_DIR:ClassicRTS>" VERBATIM)
endif()
target_compile_features(ClassicRTS PRIVATE cxx_std_20)
target_link_libraries(ClassicRTS PRIVATE Maho::Runtime Maho::ScriptFeature)
include(Private/Platform/Platform.cmake)
skirmish_add_platform(ClassicRTS)
file(GLOB_RECURSE SKIRMISH_HEADERS CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/Private/*.h")
target_sources(ClassicRTS PRIVATE ${SKIRMISH_HEADERS} Content/Commander.lua)
get_target_property(SKIRMISH_SOURCES ClassicRTS SOURCES)
list(FILTER SKIRMISH_SOURCES EXCLUDE REGEX "EntryPoint\\.cpp$")
source_group(TREE "${CMAKE_CURRENT_SOURCE_DIR}" FILES ${SKIRMISH_SOURCES})
if(MSVC)
    target_compile_options(ClassicRTS PRIVATE /utf-8 /MP4)
endif()
if(MAHO_PLATFORM STREQUAL "MacOS")
    target_sources(ClassicRTS PRIVATE "${MAHO_ROOT}/Engine/Runtime/Private/MacOS/MacOSEntryPoint.cpp")
endif()
maho_link_plugins(ClassicRTS ECS Script Audio Window Input Log Paths Config VFS Reflect Archive
    RHI ShaderCompiler RDG Material)
# Only the script is part of the sample. Pass packaged content at runtime.
add_custom_target(ClassicRTSScript
    COMMAND "${CMAKE_COMMAND}" -E make_directory "$<TARGET_FILE_DIR:ClassicRTS>/Skirmish"
    COMMAND "${CMAKE_COMMAND}" -E copy_if_different
        "${CMAKE_CURRENT_SOURCE_DIR}/Content/Commander.lua"
        "$<TARGET_FILE_DIR:ClassicRTS>/Skirmish/Commander.lua"
    VERBATIM)
add_dependencies(ClassicRTS ClassicRTSScript)
