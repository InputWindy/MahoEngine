add_library(MahoTestContracts INTERFACE)
target_include_directories(MahoTestContracts INTERFACE "${CMAKE_CURRENT_SOURCE_DIR}")
maho_add_plugin(NAME TestProvider MODULE Provider DEFAULT SOURCES Provider.cpp
                PRIVATE_DEPS MahoTestContracts)
maho_add_plugin(NAME AlternativeProvider MODULE Provider SOURCES AlternativeProvider.cpp
                PRIVATE_DEPS MahoTestContracts)
maho_add_plugin(NAME TestConsumer MODULE Consumer DEFAULT SOURCES Consumer.cpp
                PRIVATE_DEPS MahoTestContracts)

function(add_module_contract host test_name expected)
    add_executable(${host} ModuleTests.cpp)
    maho_configure_target(${host})
    target_link_libraries(${host} PRIVATE MahoTestContracts)
    # Both hosts request the same logical modules, in reverse dependency order.
    maho_link_plugins(${host} Consumer Provider ${ARGN})
    add_test(NAME ${test_name} COMMAND ${host} ${expected}
             WORKING_DIRECTORY "$<TARGET_FILE_DIR:TestConsumer>")
    set_tests_properties(${test_name} PROPERTIES TIMEOUT 30)
endfunction()

add_module_contract(MahoModuleTests Integration.Modules D)
add_module_contract(MahoAlternativeModuleTests Integration.Modules.Alternative A
                    OVERRIDES Provider=AlternativeProvider)

find_package(Threads REQUIRED)
maho_add_plugin(NAME TestLifecycleConsumer MODULE LifecycleConsumer DEFAULT
                SOURCES LifecycleConsumer.cpp PRIVATE_DEPS MahoTestContracts Threads::Threads)
add_executable(MahoLifecycleTests LifecycleTests.cpp)
maho_configure_target(MahoLifecycleTests)
target_link_libraries(MahoLifecycleTests PRIVATE MahoTestContracts Threads::Threads)
maho_link_plugins(MahoLifecycleTests LifecycleConsumer)
add_test(NAME Integration.ModuleLifecycle COMMAND MahoLifecycleTests)
add_test(NAME Integration.UnsafeShutdown COMMAND "${CMAKE_COMMAND}"
    "-DPROGRAM=$<TARGET_FILE:MahoLifecycleTests>" "-DARGUMENT=blocked"
    "-DEXPECTED=Module manager destroyed before safe shutdown"
    -P "${MAHO_ROOT}/Engine/Core/Tests/ExpectFatal.cmake")
set_tests_properties(Integration.ModuleLifecycle Integration.UnsafeShutdown PROPERTIES
    TIMEOUT 30 WORKING_DIRECTORY "$<TARGET_FILE_DIR:TestLifecycleConsumer>")
