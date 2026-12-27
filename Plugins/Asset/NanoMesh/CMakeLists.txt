# Adapted from Maho2 NanoMesh (73e19235e358), copyright (c) 2026 InputWindy.
# MIT license, see LICENSE.Maho2.txt.
add_library(MahoNanoMeshTypes INTERFACE)
add_library(Maho::NanoMeshTypes ALIAS MahoNanoMeshTypes)
target_include_directories(MahoNanoMeshTypes INTERFACE "${CMAKE_CURRENT_SOURCE_DIR}/Public")
target_link_libraries(MahoNanoMeshTypes INTERFACE Maho::Asset Maho::Math)

# The caller chooses any INanoMeshBuilder at composition time. The default
# provider has no registration, global storage or graphics dependency.
add_library(MahoNanoMesh STATIC EXCLUDE_FROM_ALL Private/NanoMesh.cpp)
add_library(Maho::NanoMesh ALIAS MahoNanoMesh)
maho_configure_target(MahoNanoMesh)
set_target_properties(MahoNanoMesh PROPERTIES POSITION_INDEPENDENT_CODE ON)
target_link_libraries(MahoNanoMesh PUBLIC Maho::NanoMeshTypes PRIVATE Maho::Runtime)
