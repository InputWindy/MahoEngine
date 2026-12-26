# Copyright (c) 2026 Maho Engine contributors.
# A second implementation using uniform-cost search shares the public contract.
maho_add_plugin(NAME AlternativeNavigationProvider MODULE Navigation
    SOURCES "${MAHO_ROOT}/Plugins/Gameplay/Features/NavigationFeature/Backends/Navigation/Private/NavigationModule.cpp"
    PRIVATE_DEPS Maho::Navigation)
target_compile_definitions(AlternativeNavigationProvider PRIVATE MAHO_NAVIGATION_UNIFORM_COST=1)

function(maho_add_navigation_test target test_name)
    add_executable(${target} NavigationTests.cpp "${MAHO_ROOT}/Engine/Runtime/Private/EntryPoint.cpp")
    maho_configure_target(${target})
    target_link_libraries(${target} PRIVATE Maho::Runtime Maho::Navigation)
    if(MAHO_PLATFORM STREQUAL "MacOS")
        target_sources(${target} PRIVATE "${MAHO_ROOT}/Engine/Runtime/Private/MacOS/MacOSEntryPoint.cpp")
    endif()
    maho_link_plugins(${target} Navigation ${ARGN})
    add_test(NAME ${test_name} COMMAND ${target} WORKING_DIRECTORY "$<TARGET_FILE_DIR:${target}>")
    set_tests_properties(${test_name} PROPERTIES TIMEOUT 60)
endfunction()

maho_add_navigation_test(MahoNavigationTests Gameplay.Navigation)
maho_add_navigation_test(MahoNavigationReplacementTests Gameplay.NavigationReplacement
    OVERRIDES Navigation=AlternativeNavigationProvider)
