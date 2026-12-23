#pragma once

#if (MAHO_PLATFORM_WINDOWS + MAHO_PLATFORM_MACOS + MAHO_PLATFORM_LINUX + MAHO_PLATFORM_ANDROID + MAHO_PLATFORM_IOS) != 1
#  error "Maho expects one target platform. Link Maho::BuildConfig through Maho::Core or Maho::Runtime."
#endif
#if (MAHO_BUILD_DEVELOPMENT + MAHO_BUILD_SHIPPING) != 1 || (MAHO_ARCH_X64 + MAHO_ARCH_ARM64) != 1
#  error "Select one Maho build configuration and CPU architecture."
#endif

#if defined(__clang__)
#  define MAHO_COMPILER_CLANG 1
#  define MAHO_COMPILER_GCC 0
#  define MAHO_COMPILER_MSVC 0
#elif defined(_MSC_VER)
#  define MAHO_COMPILER_CLANG 0
#  define MAHO_COMPILER_GCC 0
#  define MAHO_COMPILER_MSVC 1
#elif defined(__GNUC__)
#  define MAHO_COMPILER_CLANG 0
#  define MAHO_COMPILER_GCC 1
#  define MAHO_COMPILER_MSVC 0
#else
#  error "Unsupported C++ compiler"
#endif

#if defined(_MSC_VER)
#  define MAHO_FORCEINLINE __forceinline
#  define MAHO_NOINLINE __declspec(noinline)
#  define MAHO_RESTRICT __restrict
#  define MAHO_DEBUGBREAK() __debugbreak()
#else
#  include <csignal>
#  define MAHO_FORCEINLINE inline __attribute__((always_inline))
#  define MAHO_NOINLINE __attribute__((noinline))
#  define MAHO_RESTRICT __restrict__
#  define MAHO_DEBUGBREAK() ::std::raise(SIGTRAP)
#endif
