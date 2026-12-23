#pragma once

#include <Core/Base/Export.h>
#include <span>
#include <string_view>
#include <system_error>

namespace Maho::HAL
{
enum class EThreadPriority { Low, Normal, High };

// These operations affect the calling thread only. Successful calls clear ec.
// Native limits apply to the UTF-8 name. Overlong names are not truncated.
[[nodiscard]] CORE_API bool SetCurrentThreadName(std::string_view name, std::error_code& ec);
[[nodiscard]] CORE_API bool SetCurrentThreadPriority(EThreadPriority priority,
                                                     std::error_code& ec) noexcept;

// Zero-based logical CPU indices, local to the current processor group on
// Windows. Apple does not offer hard pinning and returns errc::not_supported.
[[nodiscard]] CORE_API bool SetCurrentThreadAffinity(std::span<const unsigned> cpus,
                                                     std::error_code& ec) noexcept;
} // namespace Maho::HAL
