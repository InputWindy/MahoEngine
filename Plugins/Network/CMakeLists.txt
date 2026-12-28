# Copyright (c) 2026 Maho Engine contributors.
add_library(MahoNetworkInterface INTERFACE)
add_library(Maho::Network ALIAS MahoNetworkInterface)
target_include_directories(MahoNetworkInterface INTERFACE "${CMAKE_CURRENT_SOURCE_DIR}/Public")
target_link_libraries(MahoNetworkInterface INTERFACE Maho::Core)

# Selecting GameTransport is independent of using the native Network module.
# A replacement provider never discovers or downloads the Valve SDK.
maho_defer_default(GameTransport MahoGameTransport Private/GameNetworkingSockets)
option(MAHO_TEST_GAME_TRANSPORT "Test the optional GameNetworkingSockets provider" OFF)

set(network_sources Private/NetworkModule.cpp Private/Endpoint.cpp Private/Stream.cpp)
maho_add_plugin(NAME MahoNetwork MODULE Network DEFAULT
                SOURCES ${network_sources} PRIVATE_DEPS Maho::Network)
set_target_properties(MahoNetwork PROPERTIES EXCLUDE_FROM_ALL YES)

if(BUILD_TESTING AND NOT MAHO_MOBILE)
    # Alternate wire-compatible provider. Never coalesces adjacent frames.
    maho_add_plugin(NAME MahoDirectNetwork MODULE Network
                    SOURCES ${network_sources} PRIVATE_DEPS Maho::Network)
    target_compile_definitions(MahoDirectNetwork PRIVATE MAHO_NETWORK_SINGLE_SEND=1)

    function(maho_network_contract host test_name)
        add_executable(${host} Tests/NetworkTests.cpp)
        maho_configure_target(${host})
        target_link_libraries(${host} PRIVATE Maho::Network)
        maho_link_plugins(${host} Network ${ARGN})
        add_test(NAME ${test_name} COMMAND ${host}
                 WORKING_DIRECTORY "$<TARGET_FILE_DIR:${host}>")
        set_tests_properties(${test_name} PROPERTIES TIMEOUT 45)
    endfunction()
    maho_network_contract(MahoNetworkTests Network.Transport)
    maho_network_contract(MahoDirectNetworkTests Network.Transport.Direct OVERRIDES Network=MahoDirectNetwork)
    target_compile_definitions(MahoDirectNetworkTests PRIVATE MAHO_EXPECT_SENDS=256)
    target_compile_definitions(MahoNetworkTests PRIVATE MAHO_EXPECT_SENDS=4)
    if(MAHO_TEST_GAME_TRANSPORT)
        add_executable(MahoGameTransportTests Tests/GameTransportTests.cpp)
        maho_configure_target(MahoGameTransportTests)
        target_link_libraries(MahoGameTransportTests PRIVATE Maho::Network)
        maho_link_plugins(MahoGameTransportTests GameTransport)
        add_test(NAME Network.GameTransport COMMAND MahoGameTransportTests
                 WORKING_DIRECTORY "$<TARGET_FILE_DIR:MahoGameTransportTests>")
        set_tests_properties(Network.GameTransport PROPERTIES TIMEOUT 60)
    endif()
endif()
