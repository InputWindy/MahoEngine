# Adapted from Maho2 (73e19235), copyright (c) 2026 InputWindy. See LICENSE.Maho2.txt.
# Pure header-only math and multi-dimensional space contract plugin (no DLL, no Core coupling).
add_library(MahoMathInterface INTERFACE)
add_library(Maho::Math ALIAS MahoMathInterface)
target_include_directories(MahoMathInterface INTERFACE "${CMAKE_CURRENT_SOURCE_DIR}/Public")
target_compile_features(MahoMathInterface INTERFACE cxx_std_20)
