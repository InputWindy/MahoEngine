#pragma once

#include <Core/Base/Export.h>

namespace Maho
{
// The sink must remain valid while diagnostics can reach it.
using FErrorSinkFn = void (*)(bool fatal, const char* message);
CORE_API void SetErrorSink(FErrorSinkFn sink) noexcept;
CORE_API void ReportError(const char* message) noexcept;
[[noreturn]] CORE_API void ReportFatal(const char* message) noexcept;
} // namespace Maho
