#pragma once

#include <Core/Base/Export.h>
#include <string_view>
#include <system_error>

namespace Maho::HAL
{
// Use std::getenv for reads. Serialize writes against readers and process creation.
[[nodiscard]] CORE_API bool SetEnv(std::string_view name, std::string_view value, std::error_code& error);
[[nodiscard]] CORE_API bool UnsetEnv(std::string_view name, std::error_code& error);
} // namespace Maho::HAL
