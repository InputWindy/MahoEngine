# Adapted from Maho2 (73e19235), copyright (c) 2026 InputWindy. See LICENSE.Maho2.txt.
add_library(MahoWindowInterface INTERFACE)
add_library(Maho::Window ALIAS MahoWindowInterface)
target_include_directories(MahoWindowInterface INTERFACE "${CMAKE_CURRENT_SOURCE_DIR}/Public")
target_link_libraries(MahoWindowInterface INTERFACE Maho::Core)

maho_add_plugin(NAME MahoWindow MODULE Window DEFAULT
                SOURCES Private/WindowModule.cpp PRIVATE_DEPS Maho::Window Maho::Runtime)
