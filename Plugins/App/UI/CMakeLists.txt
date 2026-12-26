# Dear ImGui core only. No OS handlers, graphics API bindings, persistence or shell.
# Upstream v1.92.9b, f1cc2ae15e53a861a874c3034aae6798fde194ab (see Private/ThirdParty/imgui/LICENSE.imgui.txt).
set(imgui Private/ThirdParty/imgui)
maho_add_plugin(NAME MahoUI MODULE UI DEFAULT
    SOURCES Private/UIModule.cpp Private/ImGuiBackend.cpp Private/ImGuiInput.cpp
            ${imgui}/imgui.cpp ${imgui}/imgui_draw.cpp ${imgui}/imgui_tables.cpp ${imgui}/imgui_widgets.cpp
    PRIVATE_DEPS Maho::UI Maho::Log Maho::Input Maho::Window)
target_include_directories(MahoUI SYSTEM PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/${imgui}")
target_include_directories(MahoUI PRIVATE Private)
target_compile_definitions(MahoUI PRIVATE IMGUI_USER_CONFIG="MahoImGuiConfig.h"
    IMGUI_USE_WCHAR32 IMGUI_DISABLE_WIN32_FUNCTIONS IMGUI_DISABLE_DEFAULT_SHELL_FUNCTIONS
    IMGUI_DISABLE_FILE_FUNCTIONS IMGUI_DISABLE_TIME_FUNCTIONS IMGUI_DISABLE_DEMO_WINDOWS
    IMGUI_DISABLE_DEBUG_TOOLS IMGUI_DISABLE_OBSOLETE_FUNCTIONS)
set_property(TARGET MahoUI PROPERTY MAHO_RUNTIME_FILES "${CMAKE_CURRENT_SOURCE_DIR}/${imgui}/LICENSE.imgui.txt")
