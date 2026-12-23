#include <Core/HAL/System.h>
#include <Core/HAL/Thread.h>
#include <Core/Base/Platform.h>
#include <bit>
#include <cstdio>
#include <limits>
#include <thread>
#if MAHO_PLATFORM_WINDOWS
#  define NOMINMAX
#  include <windows.h>
#elif MAHO_PLATFORM_LINUX || MAHO_PLATFORM_ANDROID
#  include <sched.h>
#endif

namespace
{
#define REQUIRE(expr) do { if (!(expr)) { std::fprintf(stderr, "%d: %s\n", __LINE__, #expr); return false; } } while (false)

bool CheckSystem()
{
    const auto system = Maho::HAL::QuerySystemInfo();
    REQUIRE(!system.OSName.empty());
    REQUIRE(!system.OSVersion || !system.OSVersion->empty());
    REQUIRE(!system.CPUModel || !system.CPUModel->empty());
    REQUIRE(!system.DeviceModel || !system.DeviceModel->empty());
    REQUIRE(!system.PhysicalCores || *system.PhysicalCores > 0);
#if MAHO_PLATFORM_WINDOWS
    REQUIRE(system.OSName == "Windows" && system.OSVersion && system.PhysicalCores);
#elif MAHO_PLATFORM_LINUX
    REQUIRE(system.OSName == "Linux" && system.OSVersion);
#elif MAHO_PLATFORM_MACOS
    REQUIRE(system.OSName == "macOS" && system.PhysicalCores);
#endif
    const auto features = Maho::HAL::QueryCPUFeatures();
    REQUIRE(!features.AVX2 || features.AVX);
#if MAHO_ARCH_X64
    REQUIRE(features.SSE2 && !features.NEON);
#elif MAHO_ARCH_ARM64
    REQUIRE(!features.SSE2 && !features.AVX);
#endif
    const auto memory = Maho::HAL::QueryMemoryInfo();
    REQUIRE(memory.TotalPhysicalBytes && *memory.TotalPhysicalBytes > 0);
    REQUIRE(memory.ProcessResidentBytes && *memory.ProcessResidentBytes > 0);
    if (memory.AvailablePhysicalBytes)
        REQUIRE(*memory.AvailablePhysicalBytes <= *memory.TotalPhysicalBytes);
    return true;
}

bool CheckThread()
{
    using namespace Maho::HAL;
    std::error_code ec;
    REQUIRE(!SetCurrentThreadName(std::string_view("a\0b", 3), ec) && ec == std::errc::invalid_argument);
    REQUIRE(!SetCurrentThreadPriority(static_cast<EThreadPriority>(999), ec) && ec == std::errc::invalid_argument);
    REQUIRE(!SetCurrentThreadAffinity({}, ec) && ec == std::errc::invalid_argument);

    const bool named = SetCurrentThreadName("Maho-测试", ec);
#if MAHO_PLATFORM_WINDOWS
    REQUIRE((named && !ec) || (!named && ec == std::errc::not_supported));
#else
    REQUIRE(named && !ec);
#endif
    const bool lowered = SetCurrentThreadPriority(EThreadPriority::Low, ec);
    REQUIRE((lowered && !ec) || (!lowered && (ec == std::errc::permission_denied ||
                                             ec == std::errc::operation_not_permitted)));

    const unsigned bad[] = {std::numeric_limits<unsigned>::max()};
#if MAHO_PLATFORM_MACOS || MAHO_PLATFORM_IOS
    REQUIRE(!SetCurrentThreadAffinity(bad, ec) && ec == std::errc::not_supported);
#else
    REQUIRE(!SetCurrentThreadAffinity(bad, ec) && ec == std::errc::invalid_argument);
#  if MAHO_PLATFORM_WINDOWS
    DWORD_PTR processMask = 0, systemMask = 0;
    REQUIRE(GetProcessAffinityMask(GetCurrentProcess(), &processMask, &systemMask));
    if (processMask) // The process can span multiple processor groups.
    {
        const unsigned allowed[] = {static_cast<unsigned>(std::countr_zero(processMask))};
        REQUIRE(SetCurrentThreadAffinity(allowed, ec) && !ec);
    }
#  else
    cpu_set_t mask{};
    REQUIRE(sched_getaffinity(0, sizeof mask, &mask) == 0);
    unsigned cpu = 0;
    while (cpu < CPU_SETSIZE && !CPU_ISSET(cpu, &mask))
        ++cpu;
    REQUIRE(cpu < CPU_SETSIZE);
    const unsigned allowed[] = {cpu};
    REQUIRE(SetCurrentThreadAffinity(allowed, ec) && !ec);
    REQUIRE(sched_getaffinity(0, sizeof mask, &mask) == 0 && CPU_ISSET(cpu, &mask));
#  endif
#endif
    return true;
}
} // namespace

int main()
{
    if (!CheckSystem())
        return 1;
    // Priority and affinity changes last only for this disposable worker.
    bool passed = false;
    std::thread worker([&] { passed = CheckThread(); });
    worker.join();
    return passed ? 0 : 2;
}
