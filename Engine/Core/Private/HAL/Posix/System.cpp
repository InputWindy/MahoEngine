#include <Core/HAL/System.h>
#include <Core/Base/Platform.h>
#include <filesystem>
#include <fstream>
#include <set>
#include <string_view>
#include <sys/utsname.h>
#include <unistd.h>
#if MAHO_PLATFORM_ANDROID
#  include <sys/system_properties.h>
#endif

namespace Maho::HAL
{
namespace
{
std::optional<std::string> ReadLine(const std::filesystem::path& path)
{
    std::string line;
    if (!std::getline(std::ifstream(path), line, '\0') || line.empty())
        return std::nullopt;
    line.erase(line.find_last_not_of(" \t\n\r") + 1);
    if (line.empty())
        return std::nullopt;
    return line;
}

std::optional<std::string> ProcessorModel()
{
    std::ifstream cpu("/proc/cpuinfo");
    std::string line;
    while (std::getline(cpu, line))
    {
        if (!line.starts_with("model name"))
            continue;
        const auto colon = line.find(':');
        if (colon == std::string::npos)
            continue;
        const auto start = line.find_first_not_of(" \t", colon + 1);
        if (start != std::string::npos)
            return line.substr(start);
    }
    return std::nullopt;
}

// Siblings share a physical core. Their CPU lists are unique across sockets.
// Do not mistake a partial topology or a denied sysfs read for the core count.
std::optional<unsigned> PhysicalCores()
{
    std::set<std::string> cores;
    std::error_code ec;
    using FIterator = std::filesystem::directory_iterator;
    FIterator it("/sys/devices/system/cpu", ec);
    for (; !ec && it != FIterator{}; it.increment(ec))
    {
        const auto name = it->path().filename().string();
        if (!name.starts_with("cpu") || name.size() < 4 || name.find_first_not_of("0123456789", 3) != name.npos)
            continue;
        if (ReadLine(it->path() / "online") == "0")
            continue;
        const auto topology = it->path() / "topology";
        auto siblings = ReadLine(topology / "core_cpus_list");
        if (!siblings)
            siblings = ReadLine(topology / "thread_siblings_list");
        if (!siblings)
            return std::nullopt;
        cores.insert(*siblings);
    }
    if (ec || cores.empty())
        return std::nullopt;
    return static_cast<unsigned>(cores.size());
}

#if MAHO_PLATFORM_ANDROID
std::optional<std::string> Property(const char* name)
{
    const auto* property = __system_property_find(name);
    if (!property)
        return std::nullopt;
    std::optional<std::string> result;
    __system_property_read_callback(property,
        [](void* out, const char*, const char* value, std::uint32_t) noexcept {
            if (value && *value)
            {
                try { static_cast<std::optional<std::string>*>(out)->emplace(value); }
                catch (...) {} // Keep the optional empty at the Android callback boundary.
            }
        }, &result);
    return result;
}
#endif
} // namespace

FSystemInfo QuerySystemInfo()
{
    FSystemInfo info;
#if MAHO_PLATFORM_ANDROID
    info.OSName = "Android";
    info.OSVersion = Property("ro.build.version.release");
    info.DeviceModel = Property("ro.product.model");
    info.CPUModel = Property("ro.soc.model");
#else
    info.OSName = "Linux";
    utsname system{};
    if (uname(&system) == 0)
        info.OSVersion = system.release;
    info.DeviceModel = ReadLine("/sys/class/dmi/id/product_name");
    if (!info.DeviceModel)
        info.DeviceModel = ReadLine("/proc/device-tree/model");
#endif
    if (!info.CPUModel)
        info.CPUModel = ProcessorModel();
    info.PhysicalCores = PhysicalCores();
    return info;
}

FMemoryInfo QueryMemoryInfo()
{
    FMemoryInfo info;
    std::ifstream memory("/proc/meminfo");
    std::string field;
    std::uint64_t amount;
    while (memory >> field >> amount)
    {
        if (field == "MemTotal:")
            info.TotalPhysicalBytes = amount * 1024;
        else if (field == "MemAvailable:")
            info.AvailablePhysicalBytes = amount * 1024;
        if (info.TotalPhysicalBytes && info.AvailablePhysicalBytes)
            break;
        std::getline(memory, field);
    }

    const long pageSize = sysconf(_SC_PAGESIZE);
    if (pageSize > 0)
    {
        if (!info.TotalPhysicalBytes)
        {
            const long pages = sysconf(_SC_PHYS_PAGES);
            if (pages > 0)
                info.TotalPhysicalBytes = static_cast<std::uint64_t>(pages) * pageSize;
        }
        std::ifstream process("/proc/self/statm");
        std::uint64_t totalPages, residentPages;
        if (process >> totalPages >> residentPages)
            info.ProcessResidentBytes = residentPages * pageSize;
    }
    return info;
}
} // namespace Maho::HAL
