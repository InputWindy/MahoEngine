# Each service contract stands on its own. Neither hosts nor other plugins
# need the implementation target on their link line to use these headers.
function(maho_add_common_interface module)
    add_library(Maho${module}Interface INTERFACE)
    add_library(Maho::${module} ALIAS Maho${module}Interface)
    target_include_directories(Maho${module}Interface INTERFACE "${CMAKE_CURRENT_SOURCE_DIR}/Public")
    target_link_libraries(Maho${module}Interface INTERFACE Maho::Core)
endfunction()

add_subdirectory(Math)
add_subdirectory(Log)
add_subdirectory(Paths)
add_subdirectory(Name)
add_subdirectory(Config)
add_subdirectory(VFS)
add_subdirectory(Reflect)
add_subdirectory(Archive)
add_subdirectory(Transaction)
