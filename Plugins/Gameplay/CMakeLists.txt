# Copyright (c) 2026 Maho Engine contributors.
add_subdirectory(ECS)
add_subdirectory(GameplayFramework)

# Each domain exports its data separately from its behavior and service contracts.
function(maho_add_gameplay_component domain)
    set(target Maho${domain}Component)
    add_library(${target} INTERFACE)
    add_library(Maho::${domain}Component ALIAS ${target})
    target_include_directories(${target} INTERFACE "${CMAKE_CURRENT_SOURCE_DIR}/Public/Components")
    target_compile_features(${target} INTERFACE cxx_std_20)
    if(ARGN)
        target_link_libraries(${target} INTERFACE ${ARGN})
    endif()
endfunction()

# A backend is independently selectable. Its default implementation is loaded
# into the build only when a host requests that logical module without an override.
function(maho_add_gameplay_backend module provider directory)
    set(contract Maho${module}Interface)
    add_library(${contract} INTERFACE)
    add_library(Maho::${module} ALIAS ${contract})
    target_include_directories(${contract} INTERFACE "${CMAKE_CURRENT_SOURCE_DIR}/Public/Backend")
    target_link_libraries(${contract} INTERFACE Maho::Core ${ARGN})
    maho_defer_default(${module} ${provider} "${directory}")
endfunction()

# Consumers link only the presets that they explicitly use.
foreach(domain IN ITEMS Scene Render Physics Navigation AI Animation Audio Script UI Replication)
    add_subdirectory(Features/${domain}Feature)
endforeach()
