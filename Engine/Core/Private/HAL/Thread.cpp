#include <Core/HAL/Thread.h>
#include <Core/Base/Platform.h>

#if MAHO_PLATFORM_WINDOWS
#  include "Windows/Utf8.h"
#  include <windows.h>
#  include <bit>
#else
#  include <cerrno>
#  include <pthread.h>
#  include <string>
#  if MAHO_PLATFORM_MACOS || MAHO_PLATFORM_IOS
#    include <pthread/qos.h>
#  else
#    include <sched.h>
#    include <sys/resource.h>
#  endif
#endif

namespace Maho::HAL
{
bool SetCurrentThreadName(std::string_view name, std::error_code& ec)
{
    ec.clear();
    if (name.empty() || name.find('\0') != std::string_view::npos)
    {
        ec = std::make_error_code(std::errc::invalid_argument);
        return false;
    }
#if MAHO_PLATFORM_WINDOWS
    // Older Windows releases may lack the export. Query the already loaded
    // system module so the application can still start on those releases.
    const auto kernel = GetModuleHandleW(L"KernelBase.dll");
    using FSetDescription = HRESULT(WINAPI*)(HANDLE, PCWSTR);
    const auto setDescription = kernel ?
        std::bit_cast<FSetDescription>(GetProcAddress(kernel, "SetThreadDescription")) : nullptr;
    if (!setDescription)
    {
        ec = std::make_error_code(std::errc::not_supported);
        return false;
    }
    const auto wide = Detail::ToWide(name, ec);
    if (ec)
        return false;
    const auto status = setDescription(GetCurrentThread(), wide.c_str());
    if (FAILED(status))
        ec.assign(HRESULT_FACILITY(status) == FACILITY_WIN32 ? HRESULT_CODE(status) : status,
                  std::system_category());
#elif MAHO_PLATFORM_MACOS || MAHO_PLATFORM_IOS
    if (name.size() > 63)
        ec = std::make_error_code(std::errc::filename_too_long);
    else if (const int error = pthread_setname_np(std::string(name).c_str()))
        ec.assign(error, std::generic_category());
#else
    if (name.size() > 15)
        ec = std::make_error_code(std::errc::filename_too_long);
    else if (const int error = pthread_setname_np(pthread_self(), std::string(name).c_str()))
        ec.assign(error, std::generic_category());
#endif
    return !ec;
}

bool SetCurrentThreadPriority(EThreadPriority priority, std::error_code& ec) noexcept
{
    ec.clear();
    if (priority != EThreadPriority::Low && priority != EThreadPriority::Normal &&
        priority != EThreadPriority::High)
    {
        ec = std::make_error_code(std::errc::invalid_argument);
        return false;
    }
#if MAHO_PLATFORM_WINDOWS
    const int value = priority == EThreadPriority::Low ? THREAD_PRIORITY_BELOW_NORMAL :
                      priority == EThreadPriority::High ? THREAD_PRIORITY_ABOVE_NORMAL :
                      THREAD_PRIORITY_NORMAL;
    if (!SetThreadPriority(GetCurrentThread(), value))
        ec.assign(static_cast<int>(GetLastError()), std::system_category());
#elif MAHO_PLATFORM_MACOS || MAHO_PLATFORM_IOS
    const auto qos = priority == EThreadPriority::Low ? QOS_CLASS_UTILITY :
                     priority == EThreadPriority::High ? QOS_CLASS_USER_INITIATED :
                     QOS_CLASS_DEFAULT;
    if (const int error = pthread_set_qos_class_self_np(qos, 0))
        ec.assign(error, std::generic_category());
#else
    // Linux (including Android) applies nice values per thread.
    const int nice = priority == EThreadPriority::Low ? 5 :
                     priority == EThreadPriority::High ? -5 : 0;
    if (setpriority(PRIO_PROCESS, 0, nice) != 0)
        ec.assign(errno, std::generic_category());
#endif
    return !ec;
}

bool SetCurrentThreadAffinity(std::span<const unsigned> cpus, std::error_code& ec) noexcept
{
    ec.clear();
    if (cpus.empty())
    {
        ec = std::make_error_code(std::errc::invalid_argument);
        return false;
    }
#if MAHO_PLATFORM_WINDOWS
    DWORD_PTR mask = 0;
    for (const unsigned cpu : cpus)
    {
        if (cpu >= sizeof(mask) * 8)
        {
            ec = std::make_error_code(std::errc::invalid_argument);
            return false;
        }
        mask |= DWORD_PTR{1} << cpu;
    }
    if (!SetThreadAffinityMask(GetCurrentThread(), mask))
        ec.assign(static_cast<int>(GetLastError()), std::system_category());
#elif MAHO_PLATFORM_MACOS || MAHO_PLATFORM_IOS
    ec = std::make_error_code(std::errc::not_supported);
#else
    cpu_set_t mask;
    CPU_ZERO(&mask);
    for (const unsigned cpu : cpus)
    {
        if (cpu >= CPU_SETSIZE)
        {
            ec = std::make_error_code(std::errc::invalid_argument);
            return false;
        }
        CPU_SET(cpu, &mask);
    }
    if (sched_setaffinity(0, sizeof mask, &mask) != 0)
        ec.assign(errno, std::generic_category());
#endif
    return !ec;
}
} // namespace Maho::HAL
