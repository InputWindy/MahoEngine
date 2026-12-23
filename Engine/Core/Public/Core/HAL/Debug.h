#pragma once

#include <Core/Base/Export.h>

namespace Maho::HAL
{
// Unknown attachment state is treated as detached.
[[nodiscard]] CORE_API bool IsDebuggerAttached() noexcept;
CORE_API void BreakIfDebuggerAttached() noexcept;
// The native diagnostic channel, without calling the application's error sink.
CORE_API void WriteDiagnostic(bool fatal, const char* message) noexcept;
} // namespace Maho::HAL
