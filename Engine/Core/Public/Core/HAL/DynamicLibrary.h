#pragma once

#include <Core/Base/Export.h>
#include <filesystem>
#include <string_view>
#include <system_error>

namespace Maho::HAL
{
// One reference to a trusted library. All borrowed symbols expire on Close().
class CORE_API FDynamicLibrary
{
public:
    using FSymbol = void (*)();
    FDynamicLibrary() = default;
    ~FDynamicLibrary();
    FDynamicLibrary(FDynamicLibrary&& other) noexcept;
    FDynamicLibrary& operator=(FDynamicLibrary&& other) noexcept;
    FDynamicLibrary(const FDynamicLibrary&) = delete;
    FDynamicLibrary& operator=(const FDynamicLibrary&) = delete;

    // Requires an absolute path and MAHO_MODULAR. Close before reopening.
    [[nodiscard]] bool Open(const std::filesystem::path& path, std::error_code& ec);
    [[nodiscard]] bool IsOpen() const noexcept { return Handle != nullptr; }
    [[nodiscard]] FSymbol FindSymbol(std::string_view name, std::error_code& ec) const;
    void Close() noexcept;

private:
    void* Handle = nullptr;
};
} // namespace Maho::HAL
