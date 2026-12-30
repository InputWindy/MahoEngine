function(skirmish_add_platform target)
    target_sources(${target} PRIVATE
        "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/Display.h"
        "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/Display.cpp"
        "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/Effects.h"
        "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/Effects.cpp")
    target_include_directories(${target} PRIVATE "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/..")
    target_link_libraries(${target} PRIVATE
        Maho::Window Maho::Input Maho::Audio Maho::SpriteRenderFeature Maho::OutputRenderFeature)
endfunction()
