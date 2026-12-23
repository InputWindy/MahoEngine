// Adapted from Maho2, copyright (c) 2026 InputWindy. See LICENSE.Maho2.txt.
#pragma once

#include <Core/Module/ServiceRegistry.h>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>
#include <version>
#if defined(__cpp_lib_format)
#  include <format>
#endif

#define MAHO_WITH_LOGGING MAHO_BUILD_DEVELOPMENT

namespace Maho
{
enum class ELogLevel : std::uint8_t
{
    Trace = 0,
    Debug,
    Info,
    Warn,
    Error,
    Critical,
};

// Select stderr for hosts that reserve stdout for a protocol, or None for file only.
enum class ELogConsoleStreamType : std::uint8_t { Stdout, Stderr, None };

struct FLogEntry
{
    std::uint64_t Sequence = 0;
    ELogLevel     Level    = ELogLevel::Info;
    std::string   Timestamp;
    std::string   Category;
    std::string   Message;
};

#if defined(__cpp_lib_format)
template<typename... Args> using TLogFormat = std::format_string<Args...>;
#else
template<typename...> using TLogFormat = std::string_view;
#endif

// All calls are thread safe. LogRaw copies its arguments. After RequestStop,
// outstanding leases can read the tail but new submissions are ignored.
// Allocation and formatting errors may propagate to the caller.
class ILog
{
protected:
    virtual ~ILog() = default;

public:
    virtual void SetLevel(ELogLevel MinLevel) noexcept = 0;
    [[nodiscard]] virtual ELogLevel GetLevel() const noexcept = 0;
    virtual void LogRaw(ELogLevel Level, std::string_view Category, std::string_view Message) = 0;
    // Wait for previously accepted lines to reach the output streams.
    virtual void Flush() = 0;
    virtual void SetConsoleStream(ELogConsoleStreamType StreamType) noexcept = 0;
    [[nodiscard]] virtual ELogConsoleStreamType GetConsoleStream() const noexcept = 0;
    // Oldest first, strictly after the supplied sequence, from the current instance.
    virtual void CopyRecentEntries(std::uint64_t AfterSequence, std::vector<FLogEntry>& OutEntries) const = 0;

    template <typename... TArgs>
    void Log(ELogLevel Level, std::string_view Category, TLogFormat<TArgs...> Fmt, TArgs&&... Args)
    {
#if MAHO_WITH_LOGGING
        if (Level < GetLevel())
        {
            return;
        }
#if defined(__cpp_lib_format)
        LogRaw(Level, Category, std::format(Fmt, std::forward<TArgs>(Args)...));
#else
        static_assert(sizeof...(Args) == 0, "This standard library lacks std::format. Use LogRaw with preformatted text.");
        LogRaw(Level, Category, Fmt);
#endif
#else
        (void)Level;
        (void)Category;
        (void)Fmt;
        ((void)Args, ...);
#endif
    }

    template <typename... TArgs>
    void Trace(std::string_view Category, TLogFormat<TArgs...> Fmt, TArgs&&... Args)
    {
        Log(ELogLevel::Trace, Category, Fmt, std::forward<TArgs>(Args)...);
    }

    template <typename... TArgs>
    void Debug(std::string_view Category, TLogFormat<TArgs...> Fmt, TArgs&&... Args)
    {
        Log(ELogLevel::Debug, Category, Fmt, std::forward<TArgs>(Args)...);
    }

    template <typename... TArgs>
    void Info(std::string_view Category, TLogFormat<TArgs...> Fmt, TArgs&&... Args)
    {
        Log(ELogLevel::Info, Category, Fmt, std::forward<TArgs>(Args)...);
    }

    template <typename... TArgs>
    void Warn(std::string_view Category, TLogFormat<TArgs...> Fmt, TArgs&&... Args)
    {
        Log(ELogLevel::Warn, Category, Fmt, std::forward<TArgs>(Args)...);
    }

    template <typename... TArgs>
    void Error(std::string_view Category, TLogFormat<TArgs...> Fmt, TArgs&&... Args)
    {
        Log(ELogLevel::Error, Category, Fmt, std::forward<TArgs>(Args)...);
    }

    template <typename... TArgs>
    void Critical(std::string_view Category, TLogFormat<TArgs...> Fmt, TArgs&&... Args)
    {
        Log(ELogLevel::Critical, Category, Fmt, std::forward<TArgs>(Args)...);
    }
};

[[nodiscard]] inline TServiceLease<ILog> GetLog(const FServiceRegistry& services = GetServiceRegistry())
{
    return services.Acquire<ILog>();
}

// Optional adapter for SetErrorSink. Only a resident host may install this
// function. Acquire a fresh lease per call, including during rollback.
inline void ForwardCoreErrorToLog(bool fatal, const char* message) noexcept
{
    try
    {
        if (auto log = GetLog())
        {
            log->LogRaw(fatal ? ELogLevel::Critical : ELogLevel::Error, "Core", message ? message : "(null)");
            if (fatal)
                log->Flush();
        }
    }
    catch (...) { /* Core already emitted its own diagnostic. */ }
}
} // namespace Maho

#if MAHO_WITH_LOGGING
#  define MAHO_LOG_INFO(...) \
        do { \
            if (auto MAHO_LogPtr = ::Maho::GetLog()) \
                MAHO_LogPtr->Info(__VA_ARGS__); \
        } while (0)
#  define MAHO_LOG_WARN(...) \
        do { \
            if (auto MAHO_LogPtr = ::Maho::GetLog()) \
                MAHO_LogPtr->Warn(__VA_ARGS__); \
        } while (0)
#  define MAHO_LOG_ERROR(...) \
        do { \
            if (auto MAHO_LogPtr = ::Maho::GetLog()) \
                MAHO_LogPtr->Error(__VA_ARGS__); \
        } while (0)
#else
#  define MAHO_LOG_INFO(...)  ((void)0)
#  define MAHO_LOG_WARN(...)  ((void)0)
#  define MAHO_LOG_ERROR(...) ((void)0)
#endif
