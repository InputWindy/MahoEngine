# Copyright (c) 2026 Maho Engine contributors.
if(MAHO_TEST_EXTERNAL_PROVIDERS)
    function(maho_add_media_feature_test target name)
        add_executable(${target} MediaFeatureTests.cpp "${MAHO_ROOT}/Engine/Runtime/Private/EntryPoint.cpp")
        maho_configure_target(${target})
        if(MAHO_PLATFORM STREQUAL "MacOS")
            target_sources(${target} PRIVATE "${MAHO_ROOT}/Engine/Runtime/Private/MacOS/MacOSEntryPoint.cpp")
        endif()
        target_link_libraries(${target} PRIVATE Maho::Runtime Maho::AudioFeature Maho::ScriptFeature Maho::SceneComponent)
        maho_link_plugins(${target} ECS Audio Script ${ARGN})
        add_test(NAME ${name} COMMAND ${target} WORKING_DIRECTORY "$<TARGET_FILE_DIR:${target}>")
        set_tests_properties(${name} PROPERTIES TIMEOUT 90)
    endfunction()

    maho_add_media_feature_test(MahoMediaFeatureTests Gameplay.MediaFeatures)

    # Recompile the same approved mixer under a distinct provider with its own entry point.
    # Only the build manifest changes. This is a selection test, not a second audio algorithm.
    get_target_property(media_audio_dependencies MahoAudio LINK_LIBRARIES)
    maho_add_plugin(NAME MahoAlternateGameplayAudio MODULE Audio
        SOURCES "${MAHO_ROOT}/Plugins/Gameplay/Features/AudioFeature/Backends/MiniAudio/Private/AudioModule.cpp"
        PRIVATE_DEPS ${media_audio_dependencies})
    maho_add_media_feature_test(MahoMediaFeatureReplacementTests Gameplay.MediaFeaturesReplacement
        OVERRIDES Audio=MahoAlternateGameplayAudio)
endif()
