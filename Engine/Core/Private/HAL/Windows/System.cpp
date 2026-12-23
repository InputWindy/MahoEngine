#include <Core/HAL/System.h>
#include "Utf8.h"
#include <psapi.h>
#include <cstddef>
#include <vector>

namespace Maho::HAL
{
namespace
{
constexpr auto WindowsVersionKey = LR"(SOFTWARE\Microsoft\Windows NT\CurrentVersion)";

std::optional<std::string> RegistryString(PCWSTR key, PCWSTR value)
{
    wchar_t buffer[512]{};
    DWORD size = sizeof buffer;
    if (RegGetValueW(HKEY_LOCAL_MACHINE, key, value, RRF_RT_REG_SZ, nullptr, buffer, &size) != ERROR_SUCCESS)
        return std::nullopt;
    std::error_code ec;
    auto text = Detail::ToUtf8(buffer, ec);
    if (ec || text.empty())
        return std::nullopt;
    return text;
}

std::optional<DWORD> VersionNumber(PCWSTR value)
{
    DWORD result{};
    DWORD size = sizeof result;
    if (RegGetValueW(HKEY_LOCAL_MACHINE, WindowsVersionKey, value, RRF_RT_REG_DWORD, nullptr,
                     &result, &size) != ERROR_SUCCESS)
        return std::nullopt;
    return result;
}

std::optional<unsigned> PhysicalCores()
{
    DWORD bytes = 0;
    GetLogicalProcessorInformationEx(RelationProcessorCore, nullptr, &bytes);
    if (!bytes)
        return std::nullopt;
    std::vector<std::byte> buffer(bytes);
    using FRecord = SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX;
    if (!GetLogicalProcessorInformationEx(RelationProcessorCore,
                                         reinterpret_cast<FRecord*>(buffer.data()), &bytes))
        return std::nullopt;
    unsigned count = 0;
    for (DWORD offset = 0; offset < bytes;)
    {
        const auto* record = reinterpret_cast<const FRecord*>(buffer.data() + offset);
        if (!record->Size || record->Size > bytes - offset)
            return std::nullopt;
        ++count;
        offset += record->Size;
    }
    return count;
}
} // namespace

FSystemInfo QuerySystemInfo()
{
    FSystemInfo info;
    info.OSName = "Windows";
    if (auto build = RegistryString(WindowsVersionKey, L"CurrentBuildNumber"))
    {
        const auto major = VersionNumber(L"CurrentMajorVersionNumber");
        const auto minor = VersionNumber(L"CurrentMinorVersionNumber");
        if (major && minor)
            *build = std::to_string(*major) + "." + std::to_string(*minor) + "." + *build;
        if (const auto revision = VersionNumber(L"UBR"))
            *build += "." + std::to_string(*revision);
        info.OSVersion = *build;
    }
    info.DeviceModel = RegistryString(LR"(HARDWARE\DESCRIPTION\System\BIOS)", L"SystemProductName");
    info.CPUModel = RegistryString(LR"(HARDWARE\DESCRIPTION\System\CentralProcessor\0)", L"ProcessorNameString");
    info.PhysicalCores = PhysicalCores();
    return info;
}

FMemoryInfo QueryMemoryInfo()
{
    FMemoryInfo info;
    MEMORYSTATUSEX status{};
    status.dwLength = sizeof status;
    if (GlobalMemoryStatusEx(&status))
    {
        info.TotalPhysicalBytes = status.ullTotalPhys;
        info.AvailablePhysicalBytes = status.ullAvailPhys;
    }
    PROCESS_MEMORY_COUNTERS counters{};
    if (GetProcessMemoryInfo(GetCurrentProcess(), &counters, sizeof counters))
        info.ProcessResidentBytes = counters.WorkingSetSize;
    return info;
}
} // namespace Maho::HAL
