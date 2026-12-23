#pragma once

#include <Core/Base/Export.h>
#include <filesystem>
#include <system_error>
#include <vector>

namespace Maho::HAL
{
enum class EFileChange { Added, Removed, Modified, Rescan };

struct FFileChange
{
    EFileChange Kind;
    std::filesystem::path Name; // relative child name, empty for Rescan
};

// Poll from one thread. Watches direct children only. Apple platforms compare
// metadata snapshots on the calling thread. Events may coalesce or be missed.
// Renames appear as removal/addition. Rescan means the native queue overflowed.
class CORE_API FDirectoryWatcher
{
public:
    FDirectoryWatcher() = default;
    ~FDirectoryWatcher();
    FDirectoryWatcher(FDirectoryWatcher&& other) noexcept;
    FDirectoryWatcher& operator=(FDirectoryWatcher&& other) noexcept;
    FDirectoryWatcher(const FDirectoryWatcher&) = delete;
    FDirectoryWatcher& operator=(const FDirectoryWatcher&) = delete;

    [[nodiscard]] bool Open(const std::filesystem::path& directory, std::error_code& ec);
    [[nodiscard]] bool IsOpen() const noexcept { return Impl != nullptr; }
    [[nodiscard]] std::vector<FFileChange> Poll(std::error_code& ec);
    void Close() noexcept;

private:
    struct FImpl;
    FImpl* Impl = nullptr;
};
} // namespace Maho::HAL
