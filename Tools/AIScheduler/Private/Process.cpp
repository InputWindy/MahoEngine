#include "Process.h"

#include <string_view>
#include <system_error>
#include <utility>

namespace Maho::AIScheduler
{
FWorkerProcess::~FWorkerProcess()
{
    Stop();
}

FWorkerProcess& FWorkerProcess::operator=(FWorkerProcess&& other) noexcept
{
    if (this != &other)
    {
        Stop();
        Child = std::move(other.Child);
        StartedAt = other.StartedAt;
        Timeout = other.Timeout;
    }
    return *this;
}

bool FWorkerProcess::Start(const std::filesystem::path& executable,
                           const std::vector<std::string>& args,
                           std::chrono::seconds timeout, std::string& error)
{
    error.clear();
    if (Child.IsValid())
    {
        error = "Worker process is already active";
        return false;
    }
    if (timeout < std::chrono::seconds::zero())
    {
        error = "Worker timeout cannot be negative";
        return false;
    }

    const std::vector<std::string_view> arguments(args.begin(), args.end());
    std::error_code ec;
    Child = HAL::FProcess::Start(executable, arguments, ec);
    if (!Child.IsValid())
    {
        error = "Failed to start worker process: " + ec.message();
        return false;
    }
    StartedAt = std::chrono::steady_clock::now();
    Timeout = timeout;
    return true;
}

std::optional<int> FWorkerProcess::Poll(std::string& error)
{
    error.clear();
    if (!Child.IsValid())
    {
        error = "No active worker process";
        return -1;
    }

    std::error_code ec;
    if (const auto code = Child.WaitFor(std::chrono::milliseconds::zero(), ec))
    {
        Child = {};
        if (!std::in_range<int>(*code))
        {
            error = "Worker exit code out of range: " + std::to_string(*code);
            return -1;
        }
        return static_cast<int>(*code);
    }
    if (ec != std::errc::timed_out)
    {
        Stop();
        error = "Failed to poll worker process: " + ec.message();
        return -1;
    }

    const auto elapsed = std::chrono::steady_clock::now() - StartedAt;
    if (std::chrono::duration_cast<std::chrono::seconds>(elapsed) < Timeout)
        return std::nullopt;

    const bool terminated = Child.Terminate(ec);
    Child = {}; // HAL waits for the child even if termination failed.
    if (!terminated)
    {
        error = "Failed to terminate timed-out worker: " + ec.message();
        return -1;
    }
    error = "Worker timed out after " + std::to_string(Timeout.count()) + " seconds";
    return 124;
}

void FWorkerProcess::Stop() noexcept
{
    if (Child.IsValid())
    {
        std::error_code ignored;
        (void)Child.Terminate(ignored);
        Child = {};
    }
}
} // namespace Maho::AIScheduler
