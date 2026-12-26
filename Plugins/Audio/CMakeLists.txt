# Copyright (c) 2026 Maho Engine contributors.
# Runtime Audio Mixer & Device Output plugin (`Audio` logical module).
#
# Third-party isolation (R0-1 / R0-2 approved):
#   - `Maho::Audio` is header-only and carries zero third-party or OS SDK includes.
#   - `Maho::ThirdParty::MiniAudio` (MIT-0 single-header device backend) is linked PRIVATE
#     to `MahoAudio` only, analogous to Vulkan inside `MahoRHI`.

include(MahoThirdParty)
maho_ensure_miniaudio()

add_library(MahoAudioInterface INTERFACE)
add_library(Maho::Audio ALIAS MahoAudioInterface)
target_include_directories(MahoAudioInterface INTERFACE "${CMAKE_CURRENT_SOURCE_DIR}/Public")
target_link_libraries(MahoAudioInterface INTERFACE Maho::Core Maho::Asset)

maho_add_plugin(
    NAME MahoAudio
    MODULE Audio
    DEFAULT
    SOURCES
        Private/AudioModule.cpp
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
