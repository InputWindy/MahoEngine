// Adapted from InputWindy/Maho2 (73e19235), Plugins/Common/VFS.
// Copyright (c) 2026 InputWindy. MIT license, see LICENSE.Maho2.txt.
#pragma once

#include <Core/Module/ServiceRegistry.h>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace Maho
{

/// @brief Which mechanism backs one mount point (and, for an enumerated file, which one served it).
///
/// The value travels with every `FVFSFileInfo`, so a caller can tell a packaged file from a loose one
/// without asking the plugin. `Custom` is the escape hatch for an externally supplied `IVFSBackend`.
enum class EVFSMountType : std::uint8_t
{
    Physical = 0, ///< a real directory on disk (read/write unless mounted read-only)
    Memory   = 1, ///< a process-local byte store, never touches the disk
    Pak      = 2, ///< a read-only `.mpak` archive (from a file or from an in-memory image)
    Custom   = 3, ///< an `IVFSBackend` supplied by another module
};

/// Handles belong to the issuing VFS instance. Zero means invalid.
struct FVFSMountHandle
{
    std::uint64_t Id = 0;

    [[nodiscard]] constexpr bool IsValid() const noexcept { return Id != 0; }
    [[nodiscard]] constexpr bool operator==(const FVFSMountHandle&) const noexcept = default;
    [[nodiscard]] constexpr bool operator!=(const FVFSMountHandle&) const noexcept = default;
};

/// @brief One file as the virtual file system sees it (the highest-priority provider wins).
struct FVFSFileInfo
{
    std::string   VirtualPath; ///< canonical virtual path, always `'/'`-rooted and `'/'`-separated
    std::uint64_t SizeBytes  = 0;
    bool          bReadOnly  = false;
    EVFSMountType SourceType = EVFSMountType::Physical;
    std::int32_t  Priority   = 0; ///< the priority of the mount that served this file
};

/// @brief One file to place into a `.mpak` image.
struct FVFSPakEntryInput
{
    std::string            RelativePath; ///< in-package path without a leading `'/'`, e.g. "Meshes/SM_Cube.masset"
    std::vector<std::byte> Bytes;        ///< the raw payload, stored verbatim in v1 (flags == 0)
};

/// Methods are synchronous and can be called concurrently on any thread. Do
/// not retain arguments or service leases. Report ordinary errors via return
/// values. Backends must be thread-safe and must not throw from callbacks or
/// destructors. Paths here are canonical, mount-relative and UTF-8.
///
/// A mount and each operation snapshot hold shared ownership of the backend.
/// Unmount removes the entry from subsequent snapshots. Earlier calls may
/// still invoke it or release the final reference on their calling thread.
/// Supply resident code, or coordinate provider shutdown with the host. Remove
/// mounts first, drain in-flight snapshots and destroy all backend references,
/// deleters and callbacks before unloading their code. Never rely on a
/// shared_ptr to keep a module loaded. Do not create a cycle back to VFS.
class IVFSBackend
{
public:
    virtual ~IVFSBackend() = default;

    /// @brief Which mechanism this backend is (reported through `FVFSFileInfo::SourceType`).
    [[nodiscard]] virtual EVFSMountType GetBackendType() const noexcept = 0;

    /// @brief `true` when `WriteFile` / `DeleteFile` are guaranteed to be refused.
    [[nodiscard]] virtual bool IsReadOnly() const noexcept = 0;

    /// @brief `true` when `RelativePath` names a readable file in this backend.
    [[nodiscard]] virtual bool Exists(std::string_view RelativePath) const = 0;

    /// @brief Reads the whole file into `OutBytes` (`false` when it is absent or unreadable).
    virtual bool ReadFile(std::string_view RelativePath, std::vector<std::byte>& OutBytes) const = 0;

    /// @brief Reads at most `MaxBytes` starting at `Offset` (the registry's header-only read pattern).
    /// @param OutBytes Replaced with `[Offset, min(Offset + MaxBytes, Size))`. Cleared on failure.
    /// @return `false` when the file is absent, `Offset` is past the end, or the read fails.
    virtual bool ReadFileRange(std::string_view RelativePath, std::uint64_t Offset, std::size_t MaxBytes,
        std::vector<std::byte>& OutBytes) const = 0;

    /// @brief Writes (creates or truncates) one file. Parent directories are the backend's business.
    virtual bool WriteFile(std::string_view RelativePath, std::span<const std::byte> Bytes) = 0;

    /// @brief Deletes one file (`false` when it does not exist or the backend refuses).
    virtual bool DeleteFile(std::string_view RelativePath) = 0;

    /// @brief Writes the file's size into `OutSize` (`false` when it does not exist).
    [[nodiscard]] virtual bool GetFileSize(std::string_view RelativePath, std::uint64_t& OutSize) const = 0;

    /// @brief Appends every file under `RelativeDir` to `OutRelativePaths`, as mount-relative paths.
    /// @param RelativeDir Canonical relative directory; EMPTY means "the mount root".
    /// @param bRecursive Descend into sub-directories.
    /// @param OutRelativePaths Appended to, not cleared: the caller owns the buffer.
    virtual void EnumerateFiles(std::string_view RelativeDir, bool bRecursive,
        std::vector<std::string>& OutRelativePaths) const = 0;
};

/// Synchronous, callable from any thread. Hold a service lease throughout
/// each call. During shutdown existing leases can still read and unmount,
/// but new mounts, writes, deletes and archive builds are refused.
/// Queries take a snapshot of the priority-ordered mounts.
/// Higher priority wins, then later mounts. The caller must coordinate
/// conflicting physical file accesses across mounts and external writers.
/// Use trusted physical roots. Filesystem checks cannot isolate a tree
/// that is being modified by another process.
///
/// Virtual paths accept either separator and normalize repeated separators.
/// "." and ".." segments, colons, NUL and paths over 1024 bytes are rejected.
/// "/" denotes the virtual root for mounting and listing. Use UTF-8 paths.
/// Ordinary failures return false, an invalid handle, or an empty listing.
/// Standard allocation, conversion and synchronization exceptions may
/// propagate. Handle them before releasing the lease. Keep inputs separate
/// from output buffers. Partial .mpak reads do not check the whole payload.
class IVirtualFileSystem
{
protected:
    virtual ~IVirtualFileSystem() = default;

public:
    // ── Mount table ────────────────────────────────────────────────────────────────────────

    /// @brief Mounts a real directory. The directory does not have to exist yet (a writer may create
    ///        it), but reads resolve only once it does.
    /// @param MountPoint Virtual path the directory appears at (`"/"` or `"/Game"`).
    /// @param PhysicalDir UTF-8 physical directory (a CJK path such as `...\中文目录\...` works).
    /// @param bReadOnly Refuse writes through this mount.
    virtual FVFSMountHandle MountPhysical(std::string_view MountPoint, std::string_view PhysicalDir,
        std::int32_t Priority = 0, bool bReadOnly = false) = 0;

    /// @brief Mounts an empty in-memory store: reads and writes never touch the disk.
    virtual FVFSMountHandle MountMemory(std::string_view MountPoint, std::int32_t Priority = 0) = 0;

    /// @brief Mounts a read-only `.mpak` archive from a physical file (payload stays on disk).
    /// @return An invalid handle when the file is missing, or its header / table of contents is corrupt.
    virtual FVFSMountHandle MountPak(std::string_view MountPoint, std::string_view PakPhysicalPath,
        std::int32_t Priority = 0) = 0;

    /// @brief Mounts a read-only `.mpak` archive that is ALREADY in memory (`bytes` is consumed).
    virtual FVFSMountHandle MountPakFromBytes(std::string_view MountPoint, std::vector<std::byte> PakBytes,
        std::int32_t Priority = 0) = 0;

    /// @brief Mounts an externally supplied backend (see `IVFSBackend`).
    virtual FVFSMountHandle MountBackend(std::string_view MountPoint,
        std::shared_ptr<IVFSBackend> Backend, std::int32_t Priority = 0) = 0;

    /// @brief Removes one mount (`false` for an invalid / already removed handle).
    virtual bool Unmount(FVFSMountHandle Handle) = 0;

    /// @brief Removes every mount (the table is empty afterwards).
    virtual void UnmountAll() = 0;

    /// @brief How many mount points are currently registered.
    [[nodiscard]] virtual std::size_t GetMountCount() const noexcept = 0;

    // ── Unified virtual path IO (all virtual paths are canonicalized; `..` is always refused) ──

    /// @brief `true` when the highest-priority provider has this file.
    [[nodiscard]] virtual bool Exists(std::string_view VirtualPath) const = 0;

    /// @brief Reads one whole file from the highest-priority provider that has it.
    virtual bool ReadFile(std::string_view VirtualPath, std::vector<std::byte>& OutBytes) const = 0;

    /// @brief Reads a byte range from the highest-priority provider that has the file.
    virtual bool ReadFileRange(std::string_view VirtualPath, std::uint64_t Offset, std::size_t MaxBytes,
        std::vector<std::byte>& OutBytes) const = 0;

    /// @brief Reads one file as UTF-8 / ASCII text (`false` when absent or unreadable).
    virtual bool ReadTextFile(std::string_view VirtualPath, std::string& OutText) const = 0;

    /// @brief Writes through the highest-priority WRITABLE provider.
    /// @return `false` when no writable mount matches (or the write itself fails).
    virtual bool WriteFile(std::string_view VirtualPath, std::span<const std::byte> Bytes) = 0;

    /// @brief Deletes through the highest-priority writable provider that actually has the file.
    virtual bool DeleteFile(std::string_view VirtualPath) = 0;

    /// @brief Fills `OutInfo` from the highest-priority provider that has the file.
    [[nodiscard]] virtual bool GetFileInfo(std::string_view VirtualPath, FVFSFileInfo& OutInfo) const = 0;

    /// @brief Merged, de-duplicated listing of every matching mount (high priority overwrites low).
    ///
    /// A path that several mounts provide appears ONCE, carrying the metadata of the winning mount, and
    /// the result is sorted by `VirtualPath` so a listing is reproducible and therefore assertable.
    virtual void EnumerateFiles(std::string_view VirtualDir, bool bRecursive,
        std::vector<FVFSFileInfo>& OutFiles) const = 0;

    // ── `.mpak` builder (the writer half of the Pak backend) ──────────────────────────────

    /// @brief Packs `Entries` and writes the archive to a physical destination (parents are created).
    /// @return `false` for an empty entry list, a duplicate / malformed path, or a write failure.
    virtual bool BuildPakFile(std::string_view DestinationPhysicalPath,
        std::span<const FVFSPakEntryInput> Entries) const = 0;

    /// @brief Packs `Entries` into an in-memory `.mpak` image (`false` for the same reasons).
    virtual bool BuildPakBytes(std::span<const FVFSPakEntryInput> Entries,
        std::vector<std::byte>& OutPakBytes) const = 0;
};

[[nodiscard]] inline TServiceLease<IVirtualFileSystem> GetVFS(
    const FServiceRegistry& services = GetServiceRegistry())
{
    return services.Acquire<IVirtualFileSystem>();
}

} // namespace Maho
