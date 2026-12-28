# History and its image contract are usable without the default compute producer.
add_library(MahoHZBHistory STATIC EXCLUDE_FROM_ALL Private/History.cpp)
add_library(Maho::HZBHistory ALIAS MahoHZBHistory)
maho_configure_target(MahoHZBHistory)
set_target_properties(MahoHZBHistory PROPERTIES POSITION_INDEPENDENT_CODE ON)
target_include_directories(MahoHZBHistory PUBLIC Public)
target_link_libraries(MahoHZBHistory PUBLIC Maho::RDG)

add_library(MahoHZBTypes INTERFACE)
add_library(Maho::HZBTypes ALIAS MahoHZBTypes)
target_link_libraries(MahoHZBTypes INTERFACE Maho::HZBHistory)

add_library(MahoHZBRenderFeature STATIC EXCLUDE_FROM_ALL Private/ComputeHZB.cpp)
add_library(Maho::HZBRenderFeature ALIAS MahoHZBRenderFeature)
maho_configure_target(MahoHZBRenderFeature)
set_target_properties(MahoHZBRenderFeature PROPERTIES POSITION_INDEPENDENT_CODE ON)
target_include_directories(MahoHZBRenderFeature PUBLIC Public)
target_link_libraries(MahoHZBRenderFeature PUBLIC Maho::RenderFramework Maho::HZBTypes)
