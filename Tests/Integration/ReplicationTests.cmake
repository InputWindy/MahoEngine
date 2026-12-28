# Independent users of the clock, command journal and prediction histories.
add_executable(MahoNetworkPolicyTests NetworkPolicyTests.cpp)
maho_configure_target(MahoNetworkPolicyTests)
target_link_libraries(MahoNetworkPolicyTests PRIVATE Maho::Network Maho::ReplicationCommands Maho::ReplicationComponent)
add_test(NAME Network.Policy COMMAND MahoNetworkPolicyTests)
set_tests_properties(Network.Policy PROPERTIES TIMEOUT 30)

set(replication_dir "${MAHO_ROOT}/Plugins/Gameplay/Features/ReplicationFeature")
maho_add_plugin(NAME TestPackedReplication MODULE Replication
    SOURCES "${replication_dir}/Private/Replication/ReplicationModule.cpp" PRIVATE_DEPS Maho::Replication)
target_compile_definitions(TestPackedReplication PRIVATE MAHO_REPLICATION_PACKED_IMAGE=1)
function(maho_replication_contract target test)
    add_executable(${target} "${replication_dir}/Tests/StateTests.cpp")
    maho_configure_target(${target})
    target_link_libraries(${target} PRIVATE Maho::Replication)
    maho_link_plugins(${target} Replication ${ARGN})
    add_test(NAME ${test} COMMAND ${target} WORKING_DIRECTORY "$<TARGET_FILE_DIR:${target}>")
    set_tests_properties(${test} PROPERTIES TIMEOUT 90)
endfunction()
maho_replication_contract(MahoReplicationStateTests Gameplay.Replication.State)
maho_replication_contract(MahoPackedReplicationTests Gameplay.Replication.Packed OVERRIDES Replication=TestPackedReplication)

function(maho_replication_host target source test)
    add_executable(${target} ${source} "${MAHO_ROOT}/Engine/Runtime/Private/EntryPoint.cpp")
    maho_configure_target(${target})
    if(MAHO_PLATFORM STREQUAL "MacOS")
        target_sources(${target} PRIVATE "${MAHO_ROOT}/Engine/Runtime/Private/MacOS/MacOSEntryPoint.cpp")
    endif()
    target_link_libraries(${target} PRIVATE Maho::Runtime Maho::ReplicationFeature)
    maho_link_plugins(${target} ECS Replication ${ARGN})
    add_test(NAME ${test} COMMAND ${target} WORKING_DIRECTORY "$<TARGET_FILE_DIR:${target}>")
    set_tests_properties(${test} PROPERTIES TIMEOUT 60)
endfunction()
maho_replication_host(MahoReplicationWorldTests ReplicationWorldTests.cpp Gameplay.Replication.World)

maho_replication_host(MahoNetworkProcessTests NetworkProcessTests.cpp Gameplay.Replication.Process Network)
target_link_libraries(MahoNetworkProcessTests PRIVATE Maho::ReplicationNetwork)

maho_replication_host(MahoReplicationLinkTests ReplicationLinkTests.cpp Gameplay.Replication.Link Network)
target_link_libraries(MahoReplicationLinkTests PRIVATE Maho::ReplicationNetwork)

add_executable(MahoReplicationLoadTests ReplicationLoadTests.cpp)
maho_configure_target(MahoReplicationLoadTests)
target_link_libraries(MahoReplicationLoadTests PRIVATE Maho::Replication)
maho_link_plugins(MahoReplicationLoadTests Replication)
add_test(NAME Gameplay.Replication.Load COMMAND MahoReplicationLoadTests
    WORKING_DIRECTORY "$<TARGET_FILE_DIR:MahoReplicationLoadTests>")
set_tests_properties(Gameplay.Replication.Load PROPERTIES TIMEOUT 120)

if(MAHO_TEST_GAME_TRANSPORT)
    maho_replication_host(MahoGameTransportReplicationTests GameTransportReplicationTests.cpp
        Gameplay.Replication.GameTransport GameTransport)
    target_link_libraries(MahoGameTransportReplicationTests PRIVATE Maho::ReplicationNetwork)
    add_test(NAME Gameplay.Replication.GameTransport.Ordered COMMAND MahoGameTransportReplicationTests --ordered
        WORKING_DIRECTORY "$<TARGET_FILE_DIR:MahoGameTransportReplicationTests>")
    set_tests_properties(Gameplay.Replication.GameTransport.Ordered PROPERTIES TIMEOUT 60)
    maho_replication_host(MahoImpairedReplicationTests GameTransportReplicationTests.cpp
        Gameplay.Replication.GameTransport.Impaired GameTransport OVERRIDES GameTransport=TestImpairedGameTransport)
    target_link_libraries(MahoImpairedReplicationTests PRIVATE Maho::ReplicationNetwork)
    add_test(NAME Gameplay.Replication.GameTransport.ImpairedOrdered COMMAND MahoImpairedReplicationTests --ordered
        WORKING_DIRECTORY "$<TARGET_FILE_DIR:MahoImpairedReplicationTests>")
    set_tests_properties(Gameplay.Replication.GameTransport.ImpairedOrdered PROPERTIES TIMEOUT 60)
endif()
