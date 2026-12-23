#pragma once

#include <Core/Base/Platform.h>
#include <filesystem>
#include <system_error>
#if MAHO_PLATFORM_WINDOWS
#  include <windows.h>
#else
#  include <cerrno>
#endif

namespace Maho::HAL::Detail
{
inline std::error_code LastError() noexcept
{
#if MAHO_PLATFORM_WINDOWS
    return {static_cast<int>(::GetLastError()), std::system_category()};
#else
    return {errno, std::generic_category()};
#endif
}

inline bool InvalidPath(const std::filesystem::path& path) noexcept
{
    return path.empty() || path.native().find(std::filesystem::path::value_type{}) != path.native().npos;
}
} // namespace Maho::HAL::Detail
