# Copyright (c) 2026 Maho Engine contributors.
maho_add_gameplay_backend(Audio MahoAudio Private Maho::Asset)

maho_add_gameplay_component(Audio Maho::AssetTypes)

add_library(MahoAudioFeature STATIC EXCLUDE_FROM_ALL "${CMAKE_CURRENT_LIST_DIR}/Private/AudioFeature.cpp")
add_library(Maho::AudioFeature ALIAS MahoAudioFeature)
maho_configure_target(MahoAudioFeature)
set_target_properties(MahoAudioFeature PROPERTIES POSITION_INDEPENDENT_CODE ON)
target_include_directories(MahoAudioFeature PUBLIC "${CMAKE_CURRENT_LIST_DIR}/Public")
target_link_libraries(MahoAudioFeature PUBLIC Maho::GameplayFramework Maho::AudioComponent Maho::Audio PRIVATE Maho::SceneComponent)
