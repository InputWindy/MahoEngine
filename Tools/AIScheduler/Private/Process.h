#pragma once

#include <Core/HAL/Process.h>
#include <chrono>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace Maho::AIScheduler
{
// Single-threaded owner of one direct child. The HAL cannot stop descendants.
// Workers must not leave independent child processes running.
class FWorkerProcess
{
public:
    FWorkerProcess() noexcept = default;
    ~FWorkerProcess();
    FWorkerProcess(const FWorkerProcess&) = delete;
    FWorkerProcess& operator=(const FWorkerProcess&) = delete;
    FWorkerProcess(FWorkerProcess&&) noexcept = default;
    FWorkerProcess& operator=(FWorkerProcess&& other) noexcept;

    // Direct executable path, UTF-8 arguments excluding argv[0]. No shell or PATH search.
    [[nodiscard]] bool Start(const std::filesystem::path& executable,
                             const std::vector<std::string>& args,
                             std::chrono::seconds timeout, std::string& error);

    // Poll without waiting for normal completion. A result consumes the child.
    // On expiry, HAL terminates and reaps synchronously before we return 124.
    // A process management failure returns -1 with a diagnostic.
    [[nodiscard]] std::optional<int> Poll(std::string& error);
    void Stop() noexcept;

private:
    HAL::FProcess Child;
    std::chrono::steady_clock::time_point StartedAt{};
    std::chrono::seconds Timeout{};
};
} // namespace Maho::AIScheduler
