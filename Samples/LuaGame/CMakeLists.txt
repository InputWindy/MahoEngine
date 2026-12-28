# Copyright (c) 2026 Maho Engine contributors.
add_executable(MahoLuaGame Private/Game.cpp Private/Display.cpp
    "${MAHO_ROOT}/Engine/Runtime/Private/EntryPoint.cpp")
maho_configure_target(MahoLuaGame)
target_link_libraries(MahoLuaGame PRIVATE
    Maho::Runtime Maho::ScriptFeature Maho::Window Maho::Input
    Maho::SpriteRenderFeature Maho::OutputRenderFeature)
if(MAHO_PLATFORM STREQUAL "MacOS")
    target_sources(MahoLuaGame PRIVATE "${MAHO_ROOT}/Engine/Runtime/Private/MacOS/MacOSEntryPoint.cpp")
endif()
maho_link_plugins(MahoLuaGame ECS Script Window Input Log Paths Config VFS Reflect Archive
    RHI ShaderCompiler RDG Material)

# A script-only build refreshes the installed copy without recompiling the host.
add_custom_target(MahoLuaGameContent
    COMMAND "${CMAKE_COMMAND}" -E make_directory "$<TARGET_FILE_DIR:MahoLuaGame>/LuaGame"
    COMMAND "${CMAKE_COMMAND}" -E copy_if_different "${CMAKE_CURRENT_SOURCE_DIR}/Scripts/Game.lua"
        "$<TARGET_FILE_DIR:MahoLuaGame>/LuaGame/Game.lua"
    VERBATIM)
add_dependencies(MahoLuaGame MahoLuaGameContent)
if(BUILD_TESTING)
    add_test(NAME Gameplay.LuaGame COMMAND MahoLuaGame --smoke
        WORKING_DIRECTORY "$<TARGET_FILE_DIR:MahoLuaGame>")
    set_tests_properties(Gameplay.LuaGame PROPERTIES TIMEOUT 60)
    add_test(NAME Gameplay.LuaGame.Window COMMAND MahoLuaGame --window-smoke
        WORKING_DIRECTORY "$<TARGET_FILE_DIR:MahoLuaGame>")
    set_tests_properties(Gameplay.LuaGame.Window PROPERTIES
        TIMEOUT 90 RESOURCE_LOCK GraphicsPC SKIP_RETURN_CODE 77)
endif()
