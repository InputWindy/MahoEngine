maho_add_plugin(NAME SegmentedAI MODULE AI
    SOURCES "${MAHO_ROOT}/Plugins/Gameplay/Features/AIFeature/Backends/AI/Private/AIModule.cpp"
    PRIVATE_DEPS Maho::AI)
target_compile_definitions(SegmentedAI PRIVATE MAHO_AI_SEGMENTED_STORAGE=1)

function(add_ai_contract host name)
    add_executable(${host} AITests.cpp "${MAHO_ROOT}/Engine/Runtime/Private/EntryPoint.cpp")
    maho_configure_target(${host})
    target_link_libraries(${host} PRIVATE Maho::Runtime Maho::AI)
    if(MAHO_PLATFORM STREQUAL "MacOS")
        target_sources(${host} PRIVATE "${MAHO_ROOT}/Engine/Runtime/Private/MacOS/MacOSEntryPoint.cpp")
    endif()
    maho_link_plugins(${host} AI ${ARGN})
    add_test(NAME ${name} COMMAND ${host} WORKING_DIRECTORY "$<TARGET_FILE_DIR:${host}>")
    set_tests_properties(${name} PROPERTIES TIMEOUT 30)
endfunction()

add_ai_contract(MahoAITests Integration.AI)
add_ai_contract(MahoSegmentedAITests Integration.AI.Alternative OVERRIDES AI=SegmentedAI)
