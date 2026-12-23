#include <Core/HAL/Debug.h>
#include <Core/Base/Platform.h>
#include <cstdio>
#if MAHO_PLATFORM_WINDOWS
#  include <windows.h>
#elif MAHO_PLATFORM_MACOS || MAHO_PLATFORM_IOS
#  include <os/log.h>
#  include <sys/types.h>
#  include <sys/sysctl.h>
#  include <unistd.h>
#else
#  include <cstring>
#  if MAHO_PLATFORM_ANDROID
#    include <android/log.h>
#  endif
#endif

namespace Maho::HAL
{
bool IsDebuggerAttached() noexcept
{
#if MAHO_PLATFORM_WINDOWS
    return ::IsDebuggerPresent() != FALSE;
#elif MAHO_PLATFORM_MACOS || MAHO_PLATFORM_IOS
    int mib[] = {CTL_KERN, KERN_PROC, KERN_PROC_PID, getpid()};
    struct kinfo_proc process{};
    size_t length = sizeof process;
    return sysctl(mib, 4, &process, &length, nullptr, 0) == 0 &&
           length == sizeof process && (process.kp_proc.p_flag & P_TRACED) != 0;
#else
    auto* status = std::fopen("/proc/self/status", "r");
    if (!status)
        return false;
    char line[256];
    int tracer = 0;
    while (std::fgets(line, sizeof line, status))
    {
        if (std::strncmp(line, "TracerPid:", 10) == 0)
        {
            std::sscanf(line + 10, "%d", &tracer);
            break;
        }
    }
    std::fclose(status);
    return tracer > 0;
#endif
}

void BreakIfDebuggerAttached() noexcept
{
    if (IsDebuggerAttached())
        MAHO_DEBUGBREAK();
}

void WriteDiagnostic(bool fatal, const char* message) noexcept
{
    const char* text = message ? message : "(no details)";
#if MAHO_PLATFORM_ANDROID
    __android_log_write(fatal ? ANDROID_LOG_FATAL : ANDROID_LOG_ERROR, "Maho", text);
#else
    std::fprintf(stderr, "Maho %s: %s\n", fatal ? "fatal" : "error", text);
    std::fflush(stderr);
#  if MAHO_PLATFORM_WINDOWS
    if (IsDebuggerAttached())
    {
        wchar_t wide[2048]{};
        ::OutputDebugStringW(fatal ? L"Maho fatal: " : L"Maho error: ");
        if (MultiByteToWideChar(CP_UTF8, 0, text, -1, wide, 2048))
            ::OutputDebugStringW(wide);
        else
            ::OutputDebugStringA(text);
        ::OutputDebugStringW(L"\n");
    }
#  elif MAHO_PLATFORM_MACOS || MAHO_PLATFORM_IOS
    os_log_with_type(OS_LOG_DEFAULT, fatal ? OS_LOG_TYPE_FAULT : OS_LOG_TYPE_ERROR,
                     "Maho: %{private}s", text);
#  endif
#endif
}
} // namespace Maho::HAL
