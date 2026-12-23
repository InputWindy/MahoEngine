#pragma once

#include <Core/Base/Export.h>
#include <cstddef>
#include <filesystem>
#include <span>
#include <system_error>

namespace Maho::HAL
{
enum class EMapAccess { ReadOnly, ReadWrite };

// Maps an existing regular file. The owner must prevent truncation while mapped.
// Close invalidates all borrowed spans. A valid zero-byte file has an empty span.
class CORE_API FMemoryMappedFile
{
public:
    FMemoryMappedFile() = default;
    ~FMemoryMappedFile();
    FMemoryMappedFile(FMemoryMappedFile&& other) noexcept;
    FMemoryMappedFile& operator=(FMemoryMappedFile&& other) noexcept;
    FMemoryMappedFile(const FMemoryMappedFile&) = delete;
    FMemoryMappedFile& operator=(const FMemoryMappedFile&) = delete;

    [[nodiscard]] bool Open(const std::filesystem::path& file, EMapAccess access, std::error_code& ec);
    [[nodiscard]] bool IsOpen() const noexcept { return Opened; }
    [[nodiscard]] std::span<const std::byte> Bytes() const noexcept { return {Data, Size}; }
    [[nodiscard]] std::span<std::byte> WritableBytes() noexcept
    {
        return Writable ? std::span<std::byte>(Data, Size) : std::span<std::byte>{};
    }
    // Request write-back of the mapped pages. This is not a durability barrier.
    [[nodiscard]] bool Flush(std::error_code& ec) const noexcept;
    void Close() noexcept;

private:
    std::byte* Data = nullptr;
    std::size_t Size = 0;
    bool Opened = false;
    bool Writable = false;
};
} // namespace Maho::HAL
