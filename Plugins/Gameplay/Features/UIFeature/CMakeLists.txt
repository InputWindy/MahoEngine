# Draw consumers only see the immutable CPU geometry contract.
add_library(MahoUIDrawTypes INTERFACE)
add_library(Maho::UIDrawTypes ALIAS MahoUIDrawTypes)
target_compile_features(MahoUIDrawTypes INTERFACE cxx_std_20)
target_include_directories(MahoUIDrawTypes INTERFACE "${CMAKE_CURRENT_SOURCE_DIR}/Public/DrawTypes")

# UI front end is compiled into the consumer. The selected backend is the only UI module.
add_library(MahoUITypes INTERFACE)
add_library(Maho::UITypes ALIAS MahoUITypes)
target_include_directories(MahoUITypes INTERFACE "${CMAKE_CURRENT_SOURCE_DIR}/Public/Types")
target_link_libraries(MahoUITypes INTERFACE Maho::UIDrawTypes)

add_library(MahoUIBackend INTERFACE)
add_library(Maho::UIBackend ALIAS MahoUIBackend)
target_include_directories(MahoUIBackend INTERFACE "${CMAKE_CURRENT_SOURCE_DIR}/Public/Backend")
target_link_libraries(MahoUIBackend INTERFACE Maho::UITypes Maho::Core)
maho_defer_default(UI MahoUI Private)

add_library(MahoUIContext STATIC EXCLUDE_FROM_ALL Private/UI.cpp)
add_library(Maho::UI ALIAS MahoUIContext)
maho_configure_target(MahoUIContext)
target_include_directories(MahoUIContext PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/Public/Context")
target_link_libraries(MahoUIContext PUBLIC Maho::UIBackend)

maho_add_gameplay_component(UI)
add_library(MahoUIFeature STATIC EXCLUDE_FROM_ALL Private/UIFeature.cpp)
add_library(Maho::UIFeature ALIAS MahoUIFeature)
maho_configure_target(MahoUIFeature)
target_include_directories(MahoUIFeature PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/Public")
target_link_libraries(MahoUIFeature PUBLIC Maho::GameplayFramework Maho::UIComponent Maho::UI)
