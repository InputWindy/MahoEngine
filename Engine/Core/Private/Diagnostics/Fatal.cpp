#include <Core/Diagnostics/Fatal.h>
#include <Core/HAL/Debug.h>
#include <atomic>
#include <cstdlib>

namespace Maho
{
namespace
{
std::atomic<FErrorSinkFn> Sink{nullptr};
thread_local bool Reporting = false;

void Output(bool fatal, const char* message) noexcept
{
    const char* text = message ? message : "(no details)";
    HAL::WriteDiagnostic(fatal, text);
    if (Reporting)
        return;
    if (auto handler = Sink.load(std::memory_order_acquire))
    {
        Reporting = true;
        try { handler(fatal, text); }
        catch (...) { /* Retain the original diagnostic even if the sink fails. */ }
        Reporting = false;
    }
}
} // namespace

void SetErrorSink(FErrorSinkFn sink) noexcept { Sink.store(sink, std::memory_order_release); }
void ReportError(const char* message) noexcept { Output(false, message); }

[[noreturn]] void ReportFatal(const char* message) noexcept
{
    Output(true, message);
    std::abort();
}
} // namespace Maho
