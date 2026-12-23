#include <Core/HAL/System.h>
#include <Core/Base/Platform.h>
#include <mach/mach.h>
#include <sys/sysctl.h>

namespace Maho::HAL
{
namespace
{
std::optional<std::string> ReadString(const char* key)
{
    std::size_t size = 0;
    if (sysctlbyname(key, nullptr, &size, nullptr, 0) != 0 || size < 2)
        return std::nullopt;
    std::string text(size, '\0');
    if (sysctlbyname(key, text.data(), &size, nullptr, 0) != 0 || size < 2)
        return std::nullopt;
    text.resize(size - 1); // sysctl strings include the terminator.
    return text;
}

template<class T>
std::optional<T> ReadNumber(const char* key)
{
    T value{};
    std::size_t size = sizeof value;
    if (sysctlbyname(key, &value, &size, nullptr, 0) != 0 || size != sizeof value || !value)
        return std::nullopt;
    return value;
}
} // namespace

FSystemInfo QuerySystemInfo()
{
    FSystemInfo info;
#if MAHO_PLATFORM_IOS
    info.OSName = "iOS";
    info.DeviceModel = ReadString("hw.machine");
#else
    info.OSName = "macOS";
    info.DeviceModel = ReadString("hw.model");
#endif
    info.OSVersion = ReadString("kern.osproductversion");
    info.CPUModel = ReadString("machdep.cpu.brand_string");
    info.PhysicalCores = ReadNumber<unsigned>("hw.physicalcpu");
    return info;
}

FMemoryInfo QueryMemoryInfo()
{
    FMemoryInfo info;
    info.TotalPhysicalBytes = ReadNumber<std::uint64_t>("hw.memsize");

    const auto host = mach_host_self();
    vm_size_t pageSize = 0;
    vm_statistics64_data_t vm{};
    mach_msg_type_number_t count = HOST_VM_INFO64_COUNT;
    if (host_page_size(host, &pageSize) == KERN_SUCCESS &&
        host_statistics64(host, HOST_VM_INFO64, reinterpret_cast<host_info64_t>(&vm), &count) == KERN_SUCCESS)
    {
        // System-wide estimate, distinct from a mobile app's memory limit.
        info.AvailablePhysicalBytes = (static_cast<std::uint64_t>(vm.free_count) + vm.inactive_count) * pageSize;
    }
    mach_port_deallocate(mach_task_self(), host);

    mach_task_basic_info_data_t task{};
    count = MACH_TASK_BASIC_INFO_COUNT;
    if (task_info(mach_task_self(), MACH_TASK_BASIC_INFO, reinterpret_cast<task_info_t>(&task), &count)
        == KERN_SUCCESS)
        info.ProcessResidentBytes = task.resident_size;
    return info;
}
} // namespace Maho::HAL
