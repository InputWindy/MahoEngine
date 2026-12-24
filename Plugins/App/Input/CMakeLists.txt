# Adapted from Maho2 (73e19235), copyright (c) 2026 InputWindy. See LICENSE.Maho2.txt.
add_library(MahoInputInterface INTERFACE)
add_library(Maho::Input ALIAS MahoInputInterface)
target_include_directories(MahoInputInterface INTERFACE "${CMAKE_CURRENT_SOURCE_DIR}/Public")
target_link_libraries(MahoInputInterface INTERFACE Maho::Core)

maho_add_plugin(NAME MahoInput MODULE Input DEFAULT
                SOURCES Private/InputModule.cpp PRIVATE_DEPS Maho::Input)
