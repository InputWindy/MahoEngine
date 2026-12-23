#pragma once

#include <Core/Base/Export.h>

namespace Maho
{
// Opt in to routing std::terminate through Core's fatal diagnostics.
CORE_API void InstallFatalHandlers() noexcept;
} // namespace Maho
