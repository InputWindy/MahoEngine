#include <Core/HAL/Process.h>
#include <Core/Base/Platform.h>
#include "NativeError.h"
#include <algorithm>
#include <string>
#include <thread>
#include <utility>
#include <vector>
#if MAHO_PLATFORM_WINDOWS
#  include "Windows/Utf8.h"
#elif MAHO_PLATFORM_LINUX || MAHO_PLATFORM_MACOS || MAHO_PLATFORM_ANDROID
#  include <cerrno>
#  include <signal.h>
#  include <spawn.h>
#  include <sys/wait.h>
#  include <unistd.h>
#  if MAHO_PLATFORM_MACOS
#    include <crt_externs.h>
#    include <fcntl.h>
#  elif MAHO_PLATFORM_ANDROID && __ANDROID_API__ < 28
#    include <bit>
#    include <dlfcn.h>
#  endif
#endif

namespace Maho::HAL
{
using Milliseconds = std::chrono::milliseconds;

#if MAHO_PLATFORM_WINDOWS
namespace
{
// Microsoft CRT argv rules: double trailing backslashes and the ones
// immediately before a literal quote. Quoting every argument preserves "".
void AppendArgument(std::wstring& line, std::wstring_view argument)
{
    line += L" \"";
    std::size_t slashes = 0;
    for (const auto ch : argument)
    {
        if (ch == L'\\')
        {
            ++slashes;
            continue;
        }
        line.append(ch == L'"' ? 2 * slashes + 1 : slashes, L'\\');
        slashes = 0;
        line += ch;
    }
    line.append(2 * slashes, L'\\');
    line += L'"';
}

} // namespace
#endif

FProcess::~FProcess()
{
    if (Handle)
    {
        std::error_code ignored;
        (void)Wait(ignored);
    }
}

FProcess::FProcess(FProcess&& other) noexcept
    : Handle(std::exchange(other.Handle, 0)), ExitCode(other.ExitCode),
      Completed(std::exchange(other.Completed, false)) {}

FProcess& FProcess::operator=(FProcess&& other) noexcept
{
    if (this != &other)
    {
        FProcess previous(std::move(*this));
        Handle = std::exchange(other.Handle, 0);
        ExitCode = other.ExitCode;
        Completed = std::exchange(other.Completed, false);
    }
    return *this;
}

FProcess FProcess::Start(const std::filesystem::path& executable,
                         std::span<const std::string_view> arguments,
                         std::error_code& error)
{
#if MAHO_PLATFORM_IOS
    (void)executable;
    (void)arguments;
    error = std::make_error_code(std::errc::not_supported);
    return {};
#else
    error.clear();
    if (Detail::InvalidPath(executable) ||
        std::any_of(arguments.begin(), arguments.end(), [](auto s) { return s.find('\0') != s.npos; }))
    {
        error = std::make_error_code(std::errc::invalid_argument);
        return {};
    }
    const auto path = std::filesystem::absolute(executable, error);
    if (error)
        return {};

    FProcess process;
#if MAHO_PLATFORM_WINDOWS
    std::wstring line = L"\"" + path.native() + L"\"";
    for (auto argument : arguments)
    {
        const auto wide = Detail::ToWide(argument, error);
        if (error)
            return {};
        AppendArgument(line, wide);
    }
    if (line.size() >= 32767)
    {
        error = std::make_error_code(std::errc::argument_list_too_long);
        return {};
    }
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION child{};
    if (!::CreateProcessW(path.c_str(), line.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW,
                          nullptr, nullptr, &startup, &child))
    {
        error = Detail::LastError();
        return {};
    }
    ::CloseHandle(child.hThread);
    process.Handle = reinterpret_cast<std::uintptr_t>(child.hProcess);
#else
    // string_view arguments may be slices without a terminating NUL.
    std::vector<std::string> storage;
    storage.reserve(arguments.size() + 1);
    storage.emplace_back(path.native());
    for (auto argument : arguments)
        storage.emplace_back(argument);
    std::vector<char*> argv;
    argv.reserve(storage.size() + 1);
    for (auto& argument : storage)
        argv.push_back(argument.data());
    argv.push_back(nullptr);
#  if MAHO_PLATFORM_MACOS
    auto env = *_NSGetEnviron();
#  else
    auto env = ::environ;
#  endif
    pid_t pid{};
#  if MAHO_PLATFORM_ANDROID && __ANDROID_API__ < 28
    // API 26 and 27 lack posix_spawn. Only look up the system function on
    // newer devices, without adding a hard dependency at application startup.
    using FSpawn = int (*)(pid_t*, const char*, const posix_spawn_file_actions_t*,
                           const posix_spawnattr_t*, char* const*, char* const*);
    const auto spawn = std::bit_cast<FSpawn>(::dlsym(RTLD_DEFAULT, "posix_spawn"));
    if (!spawn)
    {
        error = std::make_error_code(std::errc::not_supported);
        return {};
    }
#  else
    const auto spawn = ::posix_spawn;
#  endif
#  if MAHO_PLATFORM_MACOS
    // Darwin sets FD_CLOEXEC after socket/accept. A concurrent spawn must
    // not keep a transient socket (or either wake descriptor) alive. Preserve
    // only the standard streams that were explicitly open for inheritance.
    posix_spawnattr_t attributes{};
    int result = ::posix_spawnattr_init(&attributes);
    if (result == 0)
    {
        result = ::posix_spawnattr_setflags(&attributes, POSIX_SPAWN_CLOEXEC_DEFAULT);
        posix_spawn_file_actions_t actions{};
        if (result == 0 && (result = ::posix_spawn_file_actions_init(&actions)) == 0)
        {
            for (int fd : {STDIN_FILENO, STDOUT_FILENO, STDERR_FILENO})
            {
                const int flags = ::fcntl(fd, F_GETFD);
                if (flags < 0 && errno == EBADF) continue;
                if (flags < 0) { result = errno; break; }
                if (!(flags & FD_CLOEXEC))
                {
                    result = ::posix_spawn_file_actions_addinherit_np(&actions, fd);
                    if (result) break;
                }
            }
            if (!result) result = spawn(&pid, path.c_str(), &actions, &attributes, argv.data(), env);
            ::posix_spawn_file_actions_destroy(&actions);
        }
        ::posix_spawnattr_destroy(&attributes);
    }
#  else
    const int result = spawn(&pid, path.c_str(), nullptr, nullptr, argv.data(), env);
#  endif
    if (result != 0)
    {
        error = std::error_code(result, std::generic_category());
        return {};
    }
    process.Handle = static_cast<std::uintptr_t>(pid);
#endif
    return process;
#endif
}

std::optional<std::uint32_t> FProcess::Wait(std::error_code& error) noexcept
{
    return WaitFor((Milliseconds::max)(), error);
}

std::optional<std::uint32_t> FProcess::WaitFor(Milliseconds timeout, std::error_code& error) noexcept
{
#if MAHO_PLATFORM_IOS
    (void)timeout;
    error = std::make_error_code(std::errc::not_supported);
    return std::nullopt;
#else
    if (!IsValid() || timeout < Milliseconds::zero())
    {
        error = std::make_error_code(std::errc::invalid_argument);
        return std::nullopt;
    }
    error.clear();
    if (Completed)
        return ExitCode;
    const bool forever = timeout == (Milliseconds::max)();
    const auto start = std::chrono::steady_clock::now();
    auto remaining = timeout;
    for (;;)
    {
#if MAHO_PLATFORM_WINDOWS
        const auto child = reinterpret_cast<HANDLE>(Handle);
        const DWORD delay = forever ? INFINITE :
            static_cast<DWORD>((std::min)(remaining, Milliseconds{INFINITE - 1}).count());
        const auto result = ::WaitForSingleObject(child, delay);
        if (result != WAIT_TIMEOUT)
        {
            DWORD code = 0;
            if (result == WAIT_OBJECT_0 && ::GetExitCodeProcess(child, &code))
            {
                Completed = true;
                ExitCode = code;
            }
            else
                error = Detail::LastError();
            ::CloseHandle(child);
            Handle = 0;
            break;
        }
#else
        int status{};
        const auto result = ::waitpid(static_cast<pid_t>(Handle), &status, forever ? 0 : WNOHANG);
        if (result < 0 && errno != EINTR)
        {
            error = std::error_code(errno, std::generic_category());
            Handle = 0;
            break;
        }
        if (result > 0 && (WIFEXITED(status) || WIFSIGNALED(status)))
        {
            ExitCode = static_cast<std::uint32_t>(WIFEXITED(status) ? WEXITSTATUS(status) :
                                                  128 + WTERMSIG(status));
            Completed = true;
            Handle = 0;
            break;
        }
        if (forever)
            continue;
#endif
        const auto elapsed = std::chrono::duration_cast<Milliseconds>(std::chrono::steady_clock::now() - start);
        if (elapsed >= timeout)
        {
            error = std::make_error_code(std::errc::timed_out);
            return std::nullopt;
        }
        remaining = timeout - elapsed;
#if !MAHO_PLATFORM_WINDOWS
        // waitpid has no timed wait. Bound the poll interval and keep the child owned on timeout.
        std::this_thread::sleep_for(std::min(remaining, Milliseconds{2}));
#endif
    }
    if (error)
        return std::nullopt;
    return ExitCode;
#endif
}

bool FProcess::Terminate(std::error_code& error) noexcept
{
    if (WaitFor(Milliseconds::zero(), error))
        return true;
    if (error != std::errc::timed_out)
        return false;

#if MAHO_PLATFORM_WINDOWS
    if (!::TerminateProcess(reinterpret_cast<HANDLE>(Handle), 1))
    {
        const auto failure = Detail::LastError();
        // An exit between the poll and TerminateProcess may produce ACCESS_DENIED.
        if (WaitFor(Milliseconds::zero(), error))
            return true;
        error = failure;
        return false;
    }
#elif MAHO_PLATFORM_LINUX || MAHO_PLATFORM_MACOS || MAHO_PLATFORM_ANDROID
    if (::kill(static_cast<pid_t>(Handle), SIGKILL) != 0 && errno != ESRCH)
    {
        error = std::error_code(errno, std::generic_category());
        return false;
    }
#endif
    return Wait(error).has_value();
}
} // namespace Maho::HAL
