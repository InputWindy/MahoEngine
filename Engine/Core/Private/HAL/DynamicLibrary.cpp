#include <Core/HAL/DynamicLibrary.h>
#include "NativeError.h"
#include <bit>
#include <string>
#include <utility>
#if MAHO_MODULAR && !MAHO_PLATFORM_WINDOWS
#  include <dlfcn.h>
#endif

namespace Maho::HAL
{
FDynamicLibrary::~FDynamicLibrary() { Close(); }
FDynamicLibrary::FDynamicLibrary(FDynamicLibrary&& other) noexcept
    : Handle(std::exchange(other.Handle, nullptr)) {}

FDynamicLibrary& FDynamicLibrary::operator=(FDynamicLibrary&& other) noexcept
{
    if (this != &other)
    {
        Close();
        Handle = std::exchange(other.Handle, nullptr);
    }
    return *this;
}

bool FDynamicLibrary::Open(const std::filesystem::path& path, std::error_code& ec)
{
    ec.clear();
#if !MAHO_MODULAR
    (void)path;
    ec = std::make_error_code(std::errc::not_supported);
#else
    if (IsOpen())
        ec = std::make_error_code(std::errc::device_or_resource_busy);
    else if (!path.is_absolute() || Detail::InvalidPath(path))
        ec = std::make_error_code(std::errc::invalid_argument);
    else
    {
#if MAHO_PLATFORM_WINDOWS
        Handle = LoadLibraryExW(path.c_str(), nullptr,
                                LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
        if (!Handle)
            ec = Detail::LastError();
#else
        Handle = dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL);
        if (!Handle)
        {
            // dlopen reports text via dlerror, not a portable errno value.
            const bool present = std::filesystem::exists(path, ec);
            if (!ec)
                ec = std::make_error_code(present ? std::errc::io_error : std::errc::no_such_file_or_directory);
        }
#endif
    }
#endif
    return !ec;
}

FDynamicLibrary::FSymbol FDynamicLibrary::FindSymbol(std::string_view name, std::error_code& ec) const
{
    ec.clear();
#if !MAHO_MODULAR
    (void)name;
    ec = std::make_error_code(std::errc::not_supported);
#else
    if (!Handle)
        ec = std::make_error_code(std::errc::bad_file_descriptor);
    else if (name.empty() || name.find('\0') != name.npos)
        ec = std::make_error_code(std::errc::invalid_argument);
    else
    {
        const std::string symbol(name);
#if MAHO_PLATFORM_WINDOWS
        if (auto address = GetProcAddress(static_cast<HMODULE>(Handle), symbol.c_str()))
            return std::bit_cast<FSymbol>(address);
        ec = Detail::LastError();
#else
        if (auto address = dlsym(Handle, symbol.c_str()))
            return std::bit_cast<FSymbol>(address);
        ec = std::make_error_code(std::errc::no_such_file_or_directory);
#endif
    }
#endif
    return nullptr;
}

void FDynamicLibrary::Close() noexcept
{
#if MAHO_MODULAR
    if (auto handle = std::exchange(Handle, nullptr))
    {
#if MAHO_PLATFORM_WINDOWS
        FreeLibrary(static_cast<HMODULE>(handle));
#else
        dlclose(handle);
#endif
    }
#endif
}
} // namespace Maho::HAL
