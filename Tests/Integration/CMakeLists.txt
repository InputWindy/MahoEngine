maho_add_plugin(NAME TestProvider SOURCES Provider.cpp)
maho_add_plugin(NAME TestConsumer SOURCES Consumer.cpp)

add_executable(MahoModuleTests ModuleTests.cpp)
maho_configure_target(MahoModuleTests)
# Request in reverse order to exercise dependency resolution in both link modes.
maho_link_plugins(MahoModuleTests TestConsumer TestProvider)
add_test(NAME Integration.Modules COMMAND MahoModuleTests
         WORKING_DIRECTORY "$<TARGET_FILE_DIR:TestProvider>")
