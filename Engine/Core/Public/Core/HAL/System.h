#pragma once

#include <Core/Base/Export.h>
#include <cstdint>
#include <optional>
#include <string>

namespace Maho::HAL
{
// Missing properties remain empty when access is restricted or the OS cannot
// report them. The physical core count is distinct from hardware_concurrency().
struct FSystemInfo
{
    std::string OSName;
    std::optional<std::string> OSVersion;
    std::optional<std::string> DeviceModel;
    std::optional<std::string> CPUModel;
    std::optional<unsigned> PhysicalCores;
};

// Conservative runtime dispatch flags for the current architecture.
struct FCPUFeatures
{
    bool SSE2 = false;
    bool SSE41 = false;
    bool SSE42 = false;
    bool AVX = false;
    bool AVX2 = false;
    bool NEON = false;
    bool ArmCRC32 = false;
};

struct FMemoryInfo
{
    std::optional<std::uint64_t> TotalPhysicalBytes;
    std::optional<std::uint64_t> AvailablePhysicalBytes;
    std::optional<std::uint64_t> ProcessResidentBytes;
};

[[nodiscard]] CORE_API FSystemInfo QuerySystemInfo();
[[nodiscard]] CORE_API FCPUFeatures QueryCPUFeatures() noexcept;
[[nodiscard]] CORE_API FMemoryInfo QueryMemoryInfo();
} // namespace Maho::HAL
