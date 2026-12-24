# Adapted from Maho2 (73e19235), copyright (c) 2026 InputWindy. See LICENSE.Maho2.txt.
add_library(MahoUIInterface INTERFACE)
add_library(Maho::UI ALIAS MahoUIInterface)
target_include_directories(MahoUIInterface INTERFACE "${CMAKE_CURRENT_SOURCE_DIR}/Public")
target_link_libraries(MahoUIInterface INTERFACE Maho::Core)

maho_add_plugin(NAME MahoUI MODULE UI DEFAULT
                SOURCES Private/UIModule.cpp
                PRIVATE_DEPS Maho::UI Maho::Log)
