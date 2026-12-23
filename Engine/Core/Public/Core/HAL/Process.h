#pragma once

#include <Core/Base/Export.h>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <span>
#include <string_view>
#include <system_error>

namespace Maho::HAL
{
// Sole owner of a direct child. Destruction and move assignment wait for any
// outstanding child. Call Terminate explicitly to stop it before leaving scope.
class CORE_API FProcess
{
public:
    FProcess() noexcept = default;
    ~FProcess();
    FProcess(FProcess&& other) noexcept;
    FProcess& operator=(FProcess&& other) noexcept;
    FProcess(const FProcess&) = delete;
    FProcess& operator=(const FProcess&) = delete;

    // Direct launch, no shell or PATH search. UTF-8 arguments exclude argv[0].
    [[nodiscard]] static FProcess Start(const std::filesystem::path& executable,
                                        std::span<const std::string_view> arguments,
                                        std::error_code& error);
    [[nodiscard]] bool IsValid() const noexcept { return Handle != 0 || Completed; }

    // Exit status is cached. WaitFor(0ms) polls. Timeout sets errc::timed_out.
    [[nodiscard]] std::optional<std::uint32_t> Wait(std::error_code& error) noexcept;
    [[nodiscard]] std::optional<std::uint32_t> WaitFor(std::chrono::milliseconds timeout,
                                                      std::error_code& error) noexcept;
    [[nodiscard]] bool Terminate(std::error_code& error) noexcept;

private:
    std::uintptr_t Handle = 0;
    std::uint32_t ExitCode = 0;
    bool Completed = false;
};
} // namespace Maho::HAL
