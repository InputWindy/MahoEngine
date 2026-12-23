#include "../PathsInternal.h"
#include <cerrno>
#include <cstdlib>
#include <pwd.h>
#include <unistd.h>
#include <vector>

namespace Maho::HAL::Detail
{
namespace
{
std::filesystem::path AbsoluteVariable(const char* name)
{
    const char* value = std::getenv(name);
    return value && value[0] == '/' ? value : "";
}

std::filesystem::path Home(std::error_code& ec)
{
    if (auto home = AbsoluteVariable("HOME"); !home.empty())
        return home;

    // Services and launchers may omit HOME.
    std::vector<char> buffer(4096);
    passwd user{};
    passwd* result = nullptr;
    for (;;)
    {
        const int status = ::getpwuid_r(::getuid(), &user, buffer.data(), buffer.size(), &result);
        if (status == ERANGE)
        {
            buffer.resize(buffer.size() * 2);
            continue;
        }
        if (status || !result || !user.pw_dir || user.pw_dir[0] != '/')
        {
            ec = std::error_code(status ? status : ENOENT, std::generic_category());
            return {};
        }
        return user.pw_dir;
    }
}
} // namespace

std::filesystem::path GetApplicationRoot(EApplicationDirectory kind, std::error_code& ec)
{
    const auto xdg = [&](const char* name, const char* fallback) {
        auto path = AbsoluteVariable(name);
        if (path.empty())
            path = Home(ec) / fallback;
        return path;
    };
    switch (kind)
    {
    case EApplicationDirectory::Data:   return xdg("XDG_DATA_HOME", ".local/share");
    case EApplicationDirectory::Cache:  return xdg("XDG_CACHE_HOME", ".cache");
    case EApplicationDirectory::Config: return xdg("XDG_CONFIG_HOME", ".config");
    }
    ec = std::make_error_code(std::errc::invalid_argument);
    return {};
}
} // namespace Maho::HAL::Detail
