#include <Core/HAL/System.h>
#include <Core/Base/Platform.h>

#if MAHO_PLATFORM_WINDOWS
#  include <windows.h>
#elif MAHO_ARCH_X64
#  include <cpuid.h>
#  include <immintrin.h>
#elif MAHO_ARCH_ARM64
#  if MAHO_PLATFORM_MACOS || MAHO_PLATFORM_IOS
#    include <sys/sysctl.h>
#  else
#    include <asm/hwcap.h>
#    include <sys/auxv.h>
#  endif
#endif

namespace Maho::HAL
{
#if MAHO_ARCH_X64 && !MAHO_PLATFORM_WINDOWS
// Only issue XGETBV after CPUID reports OSXSAVE. AVX needs both XMM and
// YMM context support, irrespective of CPU support for its instructions.
__attribute__((target("xsave"))) static bool HasAVXContext() noexcept
{
    return (_xgetbv(0) & 0x6) == 0x6;
}
#endif

FCPUFeatures QueryCPUFeatures() noexcept
{
    FCPUFeatures features;
#if MAHO_ARCH_X64
#  if MAHO_PLATFORM_WINDOWS
    features.SSE2 = IsProcessorFeaturePresent(PF_XMMI64_INSTRUCTIONS_AVAILABLE) != 0;
    features.SSE41 = IsProcessorFeaturePresent(PF_SSE4_1_INSTRUCTIONS_AVAILABLE) != 0;
    features.SSE42 = IsProcessorFeaturePresent(PF_SSE4_2_INSTRUCTIONS_AVAILABLE) != 0;
    features.AVX = IsProcessorFeaturePresent(PF_AVX_INSTRUCTIONS_AVAILABLE) != 0;
    features.AVX2 = features.AVX && IsProcessorFeaturePresent(PF_AVX2_INSTRUCTIONS_AVAILABLE);
#  else
    unsigned a, b, c, d;
    if (__get_cpuid(1, &a, &b, &c, &d))
    {
        features.SSE2 = (d & bit_SSE2) != 0;
        features.SSE41 = (c & bit_SSE4_1) != 0;
        features.SSE42 = (c & bit_SSE4_2) != 0;
        features.AVX = (c & bit_AVX) && (c & bit_OSXSAVE) && HasAVXContext();
        features.AVX2 = features.AVX && __get_cpuid_count(7, 0, &a, &b, &c, &d) && (b & bit_AVX2);
    }
#  endif
#elif MAHO_ARCH_ARM64
#  if MAHO_PLATFORM_WINDOWS
    features.NEON = IsProcessorFeaturePresent(PF_ARM_NEON_INSTRUCTIONS_AVAILABLE) != 0;
    features.ArmCRC32 = IsProcessorFeaturePresent(PF_ARM_V8_CRC32_INSTRUCTIONS_AVAILABLE) != 0;
#  elif MAHO_PLATFORM_MACOS || MAHO_PLATFORM_IOS
    features.NEON = true; // Advanced SIMD is part of the Apple arm64 ABI.
    int enabled = 0;
    std::size_t size = sizeof enabled;
    features.ArmCRC32 = sysctlbyname("hw.optional.armv8_crc32", &enabled, &size, nullptr, 0) == 0 && enabled;
#  else
    const auto capabilities = getauxval(AT_HWCAP);
    features.NEON = (capabilities & HWCAP_ASIMD) != 0;
    features.ArmCRC32 = (capabilities & HWCAP_CRC32) != 0;
#  endif
#endif
    return features;
}
} // namespace Maho::HAL
