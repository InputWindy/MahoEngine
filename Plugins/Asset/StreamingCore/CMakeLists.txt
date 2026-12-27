# Adapted from Maho2 StreamingCore (73e19235e358). See LICENSE.Maho2.txt.
add_library(MahoStreamingCore INTERFACE)
add_library(Maho::StreamingCore ALIAS MahoStreamingCore)
target_include_directories(MahoStreamingCore INTERFACE "${CMAKE_CURRENT_SOURCE_DIR}/Public")

# GPU transport is optional. Offline page planning has no graphics dependencies.
add_library(MahoStreamingGPU INTERFACE)
add_library(Maho::StreamingGPU ALIAS MahoStreamingGPU)
target_link_libraries(MahoStreamingGPU INTERFACE Maho::StreamingCore Maho::RDG)
