#pragma once

#include <Core/Base/Export.h>
#include <Core/Base/Platform.h>
#include <filesystem>
#include <string_view>
#include <system_error>

#if MAHO_PLATFORM_ANDROID
struct ANativeActivity;
#endif

namespace Maho::HAL
{
enum class EApplicationDirectory { Data, Cache, Config };

// Returns the host executable, which on Android is the system process image.
[[nodiscard]] CORE_API std::filesystem::path GetExecutablePath(std::error_code& ec);

// Lookup only. Use a portable application ID such as "org.maho.minimalapp".
// On success the result is absolute but need not exist. Failure returns an empty path.
[[nodiscard]] CORE_API std::filesystem::path GetApplicationDirectory(
    EApplicationDirectory kind, std::string_view applicationId, std::error_code& ec);

#if MAHO_PLATFORM_ANDROID
namespace Detail
{
// Runtime copies the app's sandbox locations before invoking MahoMain.
CORE_API void InitializeAndroidPaths(ANativeActivity& activity);
}
#endif
} // namespace Maho::HAL
