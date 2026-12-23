#include <Core/Diagnostics/Exception.h>
#include <Core/Diagnostics/Fatal.h>
#include <exception>

namespace Maho
{
void InstallFatalHandlers() noexcept
{
    std::set_terminate([]() noexcept {
        if (auto current = std::current_exception())
        {
            try { std::rethrow_exception(current); }
            catch (const std::exception& ex) { ReportFatal(ex.what()); }
            catch (...) { ReportFatal("unhandled exception"); }
        }
        ReportFatal("std::terminate");
    });
}
} // namespace Maho
