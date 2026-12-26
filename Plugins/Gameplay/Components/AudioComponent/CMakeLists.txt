# Copyright (c) 2026 Maho Engine contributors.
add_library(MahoAudioComponent INTERFACE)
add_library(Maho::AudioComponent ALIAS MahoAudioComponent)
target_include_directories(MahoAudioComponent INTERFACE "${CMAKE_CURRENT_SOURCE_DIR}/Public")
target_link_libraries(MahoAudioComponent INTERFACE Maho::Asset)
target_compile_features(MahoAudioComponent INTERFACE cxx_std_20)
