#include "PathsInternal.h"
#include <string>

namespace Maho::HAL
{
namespace
{
bool IsApplicationId(std::string_view id)
{
    if (id.empty() || id.size() > 255 || id.front() == '.' || id.back() == '.' ||
        id.find("..") != id.npos ||
        id.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_.") != id.npos)
        return false;

    // Keep identifiers portable. Win32 device names remain reserved with an extension.
    const auto stem = id.substr(0, id.find('.'));
    if (stem.size() != 3 && stem.size() != 4)
        return true;
    std::string name(stem);
    for (char& c : name)
        if (c >= 'a' && c <= 'z')
            c = static_cast<char>(c - 'a' + 'A');
    if (name == "CON" || name == "PRN" || name == "AUX" || name == "NUL")
        return false;
    return !(name.size() == 4 && name[3] >= '1' && name[3] <= '9' &&
             (name.starts_with("COM") || name.starts_with("LPT")));
}
} // namespace

#if MAHO_PLATFORM_LINUX || MAHO_PLATFORM_ANDROID
std::filesystem::path GetExecutablePath(std::error_code& ec)
{
    auto executable = std::filesystem::read_symlink("/proc/self/exe", ec);
    if (!ec && !executable.is_absolute())
        ec = std::make_error_code(std::errc::no_such_file_or_directory);
    return ec ? std::filesystem::path{} : executable;
}
#endif

std::filesystem::path GetApplicationDirectory(
    EApplicationDirectory kind, std::string_view applicationId, std::error_code& ec)
{
    using enum EApplicationDirectory;
    if ((kind != Data && kind != Cache && kind != Config) || !IsApplicationId(applicationId))
    {
        ec = std::make_error_code(std::errc::invalid_argument);
        return {};
    }
    ec.clear();
    auto path = Detail::GetApplicationRoot(kind, ec);
    if (ec)
        return {};
    if (!path.is_absolute())
    {
        ec = std::make_error_code(std::errc::no_such_file_or_directory);
        return {};
    }
    path /= applicationId;
#if !MAHO_PLATFORM_LINUX
    // Data and configuration share one OS-provided storage root.
    if (kind == Data)
        path /= "Data";
    if (kind == Config)
        path /= "Config";
#endif
#if MAHO_PLATFORM_WINDOWS
    if (kind == Cache)
        path /= "Cache";
#endif
    return path;
}
} // namespace Maho::HAL
