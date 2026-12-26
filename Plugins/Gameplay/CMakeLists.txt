# Copyright (c) 2026 Maho Engine contributors.
add_subdirectory(ECS)
add_subdirectory(GameplayFramework)

# Each domain exports its data separately from its behavior and service contracts.
function(maho_add_gameplay_component domain)
    set(target Maho${domain}Component)
    add_library(${target} INTERFACE)
    add_library(Maho::${domain}Component ALIAS ${target})
    target_include_directories(${target} INTERFACE "${CMAKE_CURRENT_SOURCE_DIR}/Components")
    target_compile_features(${target} INTERFACE cxx_std_20)
    target_link_libraries(${target} INTERFACE ${ARGN})
endfunction()

# Consumers link only the presets that they explicitly use.
foreach(domain IN ITEMS Scene Physics Navigation AI Animation Audio Script)
    add_subdirectory(Features/${domain}Feature)
endforeach()
