maho_add_common_interface(Log)
find_package(Threads REQUIRED)
maho_add_plugin(NAME MahoLog MODULE Log DEFAULT
                SOURCES Private/LogModule.cpp PRIVATE_DEPS Maho::Log Threads::Threads)
