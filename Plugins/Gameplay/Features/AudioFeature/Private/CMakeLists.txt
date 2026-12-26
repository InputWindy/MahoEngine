# Copyright (c) 2026 Maho Engine contributors.
# Runtime Audio Mixer & Device Output plugin (`Audio` logical module).
#
# Third-party isolation (R0-1 / R0-2 approved):
#   - `Maho::Audio` is header-only and carries zero third-party or OS SDK includes.
#   - `Maho::ThirdParty::MiniAudio` (single-header device backend) is linked PRIVATE
#     to `MahoAudio` only, analogous to Vulkan inside `MahoRHI`.

add_subdirectory(ThirdParty)

maho_add_plugin(
    NAME MahoAudio
    MODULE Audio
    DEFAULT
    SOURCES
        MiniAudio/AudioModule.cpp
    PRIVATE_DEPS
        Maho::Audio
        Maho::Runtime
        Maho::Log
        Maho::ThirdParty::MiniAudio
)

if(UNIX AND NOT APPLE AND NOT ANDROID)
    target_link_libraries(MahoAudio PRIVATE dl pthread m)
elseif(APPLE)
    find_library(MAHO_COREAUDIO_FRAMEWORK CoreAudio)
    find_library(MAHO_AUDIOTOOLBOX_FRAMEWORK AudioToolbox)
    find_library(MAHO_COREFOUNDATION_FRAMEWORK CoreFoundation)
    if(MAHO_COREAUDIO_FRAMEWORK AND MAHO_AUDIOTOOLBOX_FRAMEWORK AND MAHO_COREFOUNDATION_FRAMEWORK)
        target_link_libraries(MahoAudio PRIVATE
            ${MAHO_COREAUDIO_FRAMEWORK}
            ${MAHO_AUDIOTOOLBOX_FRAMEWORK}
            ${MAHO_COREFOUNDATION_FRAMEWORK})
    endif()
elseif(ANDROID)
    target_link_libraries(MahoAudio PRIVATE log m)
endif()

set_property(TARGET MahoAudio PROPERTY MAHO_RUNTIME_FILES
    "${CMAKE_CURRENT_SOURCE_DIR}/ThirdParty/LICENSE.miniaudio.txt")
