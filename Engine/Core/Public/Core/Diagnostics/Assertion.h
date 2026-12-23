#pragma once

#include <Core/Base/Platform.h>
#include <Core/Diagnostics/Fatal.h>
#include <atomic>
#include <cstdio>

// Maho2 contract: CHECK / ENSURE may discard the entire expression in Shipping.
// VERIFY always evaluates it exactly once. Use C++ static_assert at compile time.
namespace Maho
{
CORE_API void ReportEnsureBreak(const char* message) noexcept;

namespace Detail
{
inline void CheckFailure(bool fatal, bool debugBreak, const char* expression,
                         const char* file, int line, const char* detail = "") noexcept
{
    char message[1536]{};
    std::snprintf(message, sizeof message, "%s:%d: %s %s", file, line, expression, detail);
    if (fatal)
        ReportFatal(message);
    if (debugBreak)
        ReportEnsureBreak(message);
    else
        ReportError(message);
}
} // namespace Detail
} // namespace Maho

#define MAHO_VERIFY(expr) do {                                                        \
    if (!(expr)) ::Maho::Detail::CheckFailure(true, false, "VERIFY(" #expr ")",       \
                                               __FILE__, __LINE__);                    \
} while (false)
#if MAHO_DO_CHECK
#  define MAHO_CHECK(expr) do {                                                       \
    if (!(expr)) ::Maho::Detail::CheckFailure(true, false, "CHECK(" #expr ")",        \
                                               __FILE__, __LINE__);                    \
} while (false)
#  define MAHO_CHECKF(expr, ...) do {                                                 \
    if (!(expr)) {                                                                    \
        char mahoDetail_[768]{};                                                      \
        std::snprintf(mahoDetail_, sizeof mahoDetail_, __VA_ARGS__);                    \
        ::Maho::Detail::CheckFailure(true, false, #expr, __FILE__, __LINE__, mahoDetail_); \
    }                                                                                 \
} while (false)
#else
#  define MAHO_CHECK(expr) ((void)0)
#  define MAHO_CHECKF(expr, ...) ((void)0)
#endif

#if MAHO_DO_ENSURE
#  define MAHO_ENSURE(expr) do {                                                      \
    static std::atomic_flag mahoOnce_{};                                               \
    if (!(expr) && !mahoOnce_.test_and_set(std::memory_order_relaxed))                 \
        ::Maho::Detail::CheckFailure(false, false, "ENSURE(" #expr ")", __FILE__, __LINE__); \
} while (false)
#  define MAHO_ENSURE_BREAK(expr, ...) do {                                           \
    static std::atomic_flag mahoOnce_{};                                               \
    if (!(expr) && !mahoOnce_.test_and_set(std::memory_order_relaxed)) {               \
        char mahoDetail_[768]{};                                                      \
        std::snprintf(mahoDetail_, sizeof mahoDetail_, __VA_ARGS__);                    \
        ::Maho::Detail::CheckFailure(false, true, #expr, __FILE__, __LINE__, mahoDetail_); \
    }                                                                                 \
} while (false)
#else
#  define MAHO_ENSURE(expr) ((void)0)
#  define MAHO_ENSURE_BREAK(expr, ...) ((void)0)
#endif
