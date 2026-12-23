#pragma once

#include <Core/HAL/Paths.h>

namespace Maho::HAL::Detail
{
std::filesystem::path GetApplicationRoot(EApplicationDirectory kind, std::error_code& ec);
}
