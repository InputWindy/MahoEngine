#include <Core/HAL/Environment.h>
#include <Core/Base/Platform.h>
#include <cerrno>
#include <cstdlib>
#include <string>
#if MAHO_PLATFORM_WINDOWS
#  include "Windows/Utf8.h"
#endif

namespace Maho::HAL
{
namespace
{
bool ChangeEnv(std::string_view name, std::string_view value, bool remove, std::error_code& error)
{
    if (name.empty() || name.find('=') != name.npos ||
        name.find('\0') != name.npos || value.find('\0') != value.npos)
    {
        error = std::make_error_code(std::errc::invalid_argument);
        return false;
    }
#if MAHO_PLATFORM_WINDOWS
    // The Microsoft CRT treats an empty value as removal. Never erase a
    // variable when the caller requested an empty string instead.
    if (!remove && value.empty())
    {
        error = std::make_error_code(std::errc::not_supported);
        return false;
    }
    const auto key = Detail::ToWide(name, error);
    if (error)
        return false;
    const auto data = Detail::ToWide(value, error);
    if (error)
        return false;
    if (key.size() >= _MAX_ENV || data.size() >= _MAX_ENV)
    {
        error = std::make_error_code(std::errc::value_too_large);
        return false;
    }
    // Keeps the CRT's getenv view and the OS environment synchronized.
    const int result = _wputenv_s(key.c_str(), data.c_str());
#else
    const std::string key(name);
    const int result = (remove ? ::unsetenv(key.c_str()) :
        ::setenv(key.c_str(), std::string(value).c_str(), 1)) == 0 ? 0 : errno;
#endif
    if (result == 0)
        error.clear();
    else
        error.assign(result, std::generic_category());
    return !error;
}
} // namespace

bool SetEnv(std::string_view name, std::string_view value, std::error_code& error)
{
    return ChangeEnv(name, value, false, error);
}

bool UnsetEnv(std::string_view name, std::error_code& error)
{
    return ChangeEnv(name, {}, true, error);
}
} // namespace Maho::HAL
