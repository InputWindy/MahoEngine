#include <Core/Diagnostics/Assertion.h>
#include <Core/Diagnostics/Fatal.h>
#include <Core/HAL/Debug.h>

namespace Maho
{
void ReportEnsureBreak(const char* message) noexcept
{
    ReportError(message);
    HAL::BreakIfDebuggerAttached();
}
} // namespace Maho
