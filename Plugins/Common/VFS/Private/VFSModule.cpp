// Adapted from InputWindy/Maho2 (73e19235), Plugins/Common/VFS.
// Copyright (c) 2026 InputWindy. MIT license, see LICENSE.Maho2.txt.
#include <VFS/IVFS.h>

#include <Core/Module/Module.h>
#include <Log/ILog.h>

#include "PakFormat.h"

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <limits>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace
{

// Optional service. Acquire only for this message, including during startup
// and cleanup. A logging failure must never fail IO or escape Shutdown.
void Log(Maho::FServiceRegistry& services, Maho::ELogLevel level, std::string_view text) noexcept
{
#if MAHO_WITH_LOGGING
    try
    {
        if (auto log = services.Acquire<Maho::ILog>())
            log->LogRaw(level, "VFS", text);
    }
    catch (...) {}
#else
    (void)services;
    (void)level;
    (void)text;
#endif
}

std::filesystem::path PathFromUtf8(std::string_view text)
{
    if (text.empty() || text.find('\0') != std::string_view::npos)
        return {};
    return std::filesystem::path(std::u8string(text.begin(), text.end()));
}

std::string ToGenericUtf8(const std::filesystem::path& path)
{
    const auto text = path.generic_u8string();
    return std::string(reinterpret_cast<const char*>(text.data()), text.size());
}

class FPhysicalBackend final : public Maho::IVFSBackend
{
public:
    FPhysicalBackend(std::filesystem::path root, bool readOnly)
        : Root(std::move(root)), bReadOnly(readOnly) {}

    [[nodiscard]] Maho::EVFSMountType GetBackendType() const noexcept override
    {
        return Maho::EVFSMountType::Physical;
    }

    [[nodiscard]] bool IsReadOnly() const noexcept override { return bReadOnly; }

    [[nodiscard]] bool Exists(std::string_view RelativePath) const override
    {
        std::shared_lock lock(Mutex);
        const std::filesystem::path Target = ResolveInside(RelativePath);
        if (Target.empty())
        {
            return false;
        }
        std::error_code ErrorCode;
        return std::filesystem::is_regular_file(Target, ErrorCode) && !ErrorCode;
    }

    bool ReadFile(std::string_view RelativePath, std::vector<std::byte>& OutBytes) const override
    {
        OutBytes.clear();
        std::shared_lock lock(Mutex);
        const std::filesystem::path Target = ResolveInside(RelativePath);
        if (Target.empty())
        {
            return false;
        }

        std::ifstream File(Target, std::ios::binary | std::ios::ate);
        if (!File.is_open())
        {
            return false;
        }
        const std::streamoff Size = File.tellg();
        if (Size < 0)
        {
            return false;
        }
        if (Size == 0)
        {
            return true; // a zero-byte file is a legitimate read, not a failure
        }

        OutBytes.resize(static_cast<std::size_t>(Size));
        File.seekg(0, std::ios::beg);
        File.read(reinterpret_cast<char*>(OutBytes.data()), static_cast<std::streamsize>(Size));
        if (File.fail())
        {
            OutBytes.clear();
            return false;
        }
        return true;
    }

    bool ReadFileRange(std::string_view RelativePath, std::uint64_t Offset, std::size_t MaxBytes,
        std::vector<std::byte>& OutBytes) const override
    {
        OutBytes.clear();
        std::shared_lock lock(Mutex);
        const std::filesystem::path Target = ResolveInside(RelativePath);
        if (Target.empty())
        {
            return false;
        }

        std::ifstream File(Target, std::ios::binary | std::ios::ate);
        if (!File.is_open())
        {
            return false;
        }
        const std::streamoff Size = File.tellg();
        if (Size < 0)
        {
            return false;
        }

        const std::uint64_t Total = static_cast<std::uint64_t>(Size);
        if (Offset > Total)
        {
            return false;
        }
        const std::uint64_t Available = Total - Offset;
        const std::uint64_t Wanted    = (static_cast<std::uint64_t>(MaxBytes) < Available)
            ? static_cast<std::uint64_t>(MaxBytes)
            : Available;
        if (Wanted == 0)
        {
            return true;
        }

        OutBytes.resize(static_cast<std::size_t>(Wanted));
        File.seekg(static_cast<std::streamoff>(Offset), std::ios::beg);
        if (!File)
        {
            OutBytes.clear();
            return false;
        }
        File.read(reinterpret_cast<char*>(OutBytes.data()), static_cast<std::streamsize>(Wanted));
        if (File.fail())
        {
            OutBytes.clear();
            return false;
        }
        return true;
    }

    bool WriteFile(std::string_view RelativePath, std::span<const std::byte> Bytes) override
    {
        if (bReadOnly)
        {
            return false;
        }
        std::unique_lock lock(Mutex);
        const std::filesystem::path Target = ResolveInside(RelativePath);
        if (Target.empty())
        {
            return false;
        }

        // The parent directories are created HERE (in the backend), so no caller has to know that a
        // packaged write may need to materialize a directory tree first.
        std::error_code             ErrorCode;
        const std::filesystem::path Parent = Target.parent_path();
        if (!Parent.empty() && !std::filesystem::is_directory(Parent, ErrorCode))
        {
            ErrorCode.clear();
            (void)std::filesystem::create_directories(Parent, ErrorCode);
        }

        std::ofstream File(Target, std::ios::binary | std::ios::trunc);
        if (!File.is_open())
        {
            return false;
        }
        if (!Bytes.empty())
        {
            File.write(reinterpret_cast<const char*>(Bytes.data()),
                static_cast<std::streamsize>(Bytes.size()));
        }
        File.close();
        return !File.fail();
    }

    bool DeleteFile(std::string_view RelativePath) override
    {
        if (bReadOnly)
        {
            return false;
        }
        std::unique_lock lock(Mutex);
        const std::filesystem::path Target = ResolveInside(RelativePath);
        if (Target.empty())
        {
            return false;
        }
        std::error_code ErrorCode;
        const bool      bRemoved = std::filesystem::remove(Target, ErrorCode);
        return bRemoved && !ErrorCode;
    }

    [[nodiscard]] bool GetFileSize(std::string_view RelativePath, std::uint64_t& OutSize) const override
    {
        std::shared_lock lock(Mutex);
        const std::filesystem::path Target = ResolveInside(RelativePath);
        if (Target.empty())
        {
            return false;
        }
        std::error_code ErrorCode;
        if (!std::filesystem::is_regular_file(Target, ErrorCode) || ErrorCode)
        {
            return false;
        }
        ErrorCode.clear();
        const std::uintmax_t Size = std::filesystem::file_size(Target, ErrorCode);
        if (ErrorCode)
        {
            return false;
        }
        OutSize = static_cast<std::uint64_t>(Size);
        return true;
    }

    void EnumerateFiles(std::string_view RelativeDir, bool bRecursive,
        std::vector<std::string>& OutRelativePaths) const override
    {
        std::shared_lock lock(Mutex);
        const auto Base = RelativeDir.empty() ? Root : ResolveInside(RelativeDir);
        if (Base.empty())
            return;
        std::error_code ErrorCode;
        if (!std::filesystem::is_directory(Base, ErrorCode) || ErrorCode)
        {
            return;
        }

        std::error_code WalkError;
        if (bRecursive)
        {
            std::filesystem::recursive_directory_iterator Iterator(Base, WalkError);
            const std::filesystem::recursive_directory_iterator End;
            while (Iterator != End && !WalkError)
            {
                std::error_code EntryError;
                if (!Iterator->is_symlink(EntryError) && !EntryError && Iterator->is_regular_file(EntryError) && !EntryError)
                {
                    AppendRelative(Iterator->path(), OutRelativePaths);
                }
                Iterator.increment(WalkError);
            }
        }
        else
        {
            std::filesystem::directory_iterator Iterator(Base, WalkError);
            const std::filesystem::directory_iterator End;
            while (Iterator != End && !WalkError)
            {
                std::error_code EntryError;
                if (!Iterator->is_symlink(EntryError) && !EntryError && Iterator->is_regular_file(EntryError) && !EntryError)
                {
                    AppendRelative(Iterator->path(), OutRelativePaths);
                }
                Iterator.increment(WalkError);
            }
        }
    }

private:
    /// @brief Resolves a mount-relative path inside the root, or returns an empty path.
    std::filesystem::path ResolveInside(std::string_view relative) const
    {
        std::filesystem::path target = Root;
        std::error_code ec;
        for (const auto& part : PathFromUtf8(relative))
        {
            if (part.has_root_path() || part == "." || part == "..")
                return {};
            target /= part;
            // An intermediate symlink (including a dangling one) may point
            // outside the mount. Missing directories may be created on write.
            const auto status = std::filesystem::symlink_status(target, ec);
            if (status.type() == std::filesystem::file_type::not_found)
                continue;
            if (ec || std::filesystem::is_symlink(status))
                return {};
        }
        const auto resolved = std::filesystem::weakly_canonical(target, ec);
        if (ec)
            return {};
        const auto subpath = resolved.lexically_relative(Root);
        if (subpath.empty() || *subpath.begin() == ".." || subpath == ".")
            return {};
        return target;
    }

    void AppendRelative(const std::filesystem::path& Path, std::vector<std::string>& OutRelativePaths) const
    {
        const std::filesystem::path Relative = Path.lexically_relative(Root);
        if (Relative.empty())
        {
            return;
        }
        const auto name = ToGenericUtf8(Relative);
        std::string canonical;
        if (Maho::VFSDetail::TryNormalizeRelativePath(name, canonical) && name == canonical)
            OutRelativePaths.push_back(name);
    }

    std::filesystem::path Root;
    bool bReadOnly = false;
    mutable std::shared_mutex Mutex;
};

// Memory backend

/// @brief A process-local byte store: the Patch / Mod scratch layer that never touches the disk.
class FMemoryBackend final : public Maho::IVFSBackend
{
public:
    [[nodiscard]] Maho::EVFSMountType GetBackendType() const noexcept override
    {
        return Maho::EVFSMountType::Memory;
    }

    [[nodiscard]] bool IsReadOnly() const noexcept override { return false; }

    [[nodiscard]] bool Exists(std::string_view RelativePath) const override
    {
        std::string Normalized;
        if (!Maho::VFSDetail::TryNormalizeRelativePath(RelativePath, Normalized))
        {
            return false;
        }
        std::shared_lock Lock(Mutex);
        return Files.find(Normalized) != Files.end();
    }

    bool ReadFile(std::string_view RelativePath, std::vector<std::byte>& OutBytes) const override
    {
        OutBytes.clear();
        std::string Normalized;
        if (!Maho::VFSDetail::TryNormalizeRelativePath(RelativePath, Normalized))
        {
            return false;
        }
        std::shared_lock Lock(Mutex);
        const auto       Existing = Files.find(Normalized);
        if (Existing == Files.end())
        {
            return false;
        }
        OutBytes = Existing->second;
        return true;
    }

    bool ReadFileRange(std::string_view RelativePath, std::uint64_t Offset, std::size_t MaxBytes,
        std::vector<std::byte>& OutBytes) const override
    {
        OutBytes.clear();
        std::string Normalized;
        if (!Maho::VFSDetail::TryNormalizeRelativePath(RelativePath, Normalized))
        {
            return false;
        }
        std::shared_lock Lock(Mutex);
        const auto       Existing = Files.find(Normalized);
        if (Existing == Files.end())
        {
            return false;
        }

        const std::vector<std::byte>& Stored = Existing->second;
        const std::uint64_t           Total  = static_cast<std::uint64_t>(Stored.size());
        if (Offset > Total)
        {
            return false;
        }
        const std::uint64_t Available = Total - Offset;
        const std::uint64_t Wanted    = (static_cast<std::uint64_t>(MaxBytes) < Available)
            ? static_cast<std::uint64_t>(MaxBytes)
            : Available;
        const auto Begin = Stored.begin() + static_cast<std::ptrdiff_t>(Offset);
        OutBytes.assign(Begin, Begin + static_cast<std::ptrdiff_t>(Wanted));
        return true;
    }

    bool WriteFile(std::string_view RelativePath, std::span<const std::byte> Bytes) override
    {
        std::string Normalized;
        if (!Maho::VFSDetail::TryNormalizeRelativePath(RelativePath, Normalized))
        {
            return false;
        }
        std::vector<std::byte> Copy(Bytes.begin(), Bytes.end());
        std::unique_lock       Lock(Mutex);
        Files.insert_or_assign(std::move(Normalized), std::move(Copy));
        return true;
    }

    bool DeleteFile(std::string_view RelativePath) override
    {
        std::string Normalized;
        if (!Maho::VFSDetail::TryNormalizeRelativePath(RelativePath, Normalized))
        {
            return false;
        }
        std::unique_lock Lock(Mutex);
        return Files.erase(Normalized) != 0;
    }

    [[nodiscard]] bool GetFileSize(std::string_view RelativePath, std::uint64_t& OutSize) const override
    {
        std::string Normalized;
        if (!Maho::VFSDetail::TryNormalizeRelativePath(RelativePath, Normalized))
        {
            return false;
        }
        std::shared_lock Lock(Mutex);
        const auto       Existing = Files.find(Normalized);
        if (Existing == Files.end())
        {
            return false;
        }
        OutSize = static_cast<std::uint64_t>(Existing->second.size());
        return true;
    }

    void EnumerateFiles(std::string_view RelativeDir, bool bRecursive,
        std::vector<std::string>& OutRelativePaths) const override
    {
        std::string Prefix;
        if (!RelativeDir.empty() && !Maho::VFSDetail::TryNormalizeRelativePath(RelativeDir, Prefix))
        {
            return;
        }
        if (!Prefix.empty())
        {
            Prefix.push_back('/');
        }

        std::shared_lock  Lock(Mutex);
        for (const auto& Pair : Files)
        {
            const std::string& Path = Pair.first;
            if (!Prefix.empty() && Path.compare(0, Prefix.size(), Prefix) != 0)
            {
                continue;
            }
            if (!bRecursive)
            {
                const std::string_view Remainder(Path.data() + Prefix.size(),
                    Path.size() - Prefix.size());
                if (Remainder.find('/') != std::string_view::npos)
                {
                    continue;
                }
            }
            OutRelativePaths.push_back(Path);
        }
    }

private:
    mutable std::shared_mutex                                 Mutex;
    std::unordered_map<std::string, std::vector<std::byte>>   Files;
};

// Pak backend

// File mounts keep only the index resident. Whole reads check the v1 payload
// checksum. Partial reads seek directly into the entry.
class FPakBackend final : public Maho::IVFSBackend
{
public:
    explicit FPakBackend(Maho::FServiceRegistry& services) : Services(services) {}
    /// @brief Opens and indexes an archive that lives on disk.
    /// @return `nullptr` when the file is missing, truncated, or its header / TOC is malformed.
    static std::shared_ptr<FPakBackend> OpenFile(Maho::FServiceRegistry& services, std::string_view PakPhysicalPath)
    {
        const std::filesystem::path Source = PathFromUtf8(PakPhysicalPath);
        if (Source.empty())
        {
            return nullptr;
        }

        std::ifstream File(Source, std::ios::binary | std::ios::ate);
        if (!File.is_open())
        {
            return nullptr;
        }
        const std::streamoff Size = File.tellg();
        if (Size < static_cast<std::streamoff>(Maho::VFSDetail::KPakHeaderBytes))
        {
            return nullptr;
        }
        const std::uint64_t TotalBytes = static_cast<std::uint64_t>(Size);

        std::vector<std::byte> HeaderBytes(Maho::VFSDetail::KPakHeaderBytes);
        File.seekg(0, std::ios::beg);
        File.read(reinterpret_cast<char*>(HeaderBytes.data()),
            static_cast<std::streamsize>(HeaderBytes.size()));
        if (File.fail())
        {
            return nullptr;
        }

        Maho::VFSDetail::FPakHeader Header;
        if (!Maho::VFSDetail::ParsePakHeader(
                std::span<const std::byte>(HeaderBytes.data(), HeaderBytes.size()), Header, TotalBytes))
        {
            return nullptr;
        }

        std::vector<std::byte> TocBytes(static_cast<std::size_t>(Header.TocBytes));
        File.seekg(static_cast<std::streamoff>(Header.TocOffset), std::ios::beg);
        if (!File)
        {
            return nullptr;
        }
        if (!TocBytes.empty())
        {
            File.read(reinterpret_cast<char*>(TocBytes.data()), static_cast<std::streamsize>(TocBytes.size()));
            if (File.fail())
            {
                return nullptr;
            }
        }

        auto Backend = std::make_shared<FPakBackend>(services);
        Backend->PakPathUtf8 = std::string(PakPhysicalPath);
        Backend->PakFileBytes = TotalBytes;
        if (!Maho::VFSDetail::ParsePakToc(std::span<const std::byte>(TocBytes.data(), TocBytes.size()),
                Header.TocOffset, Header.EntryCount, Backend->Entries))
        {
            return nullptr;
        }
        Backend->bFromBytes = false;
        return Backend;
    }

    /// @brief Indexes an archive image the caller already holds (`Bytes` is consumed by the mount).
    static std::shared_ptr<FPakBackend> OpenBytes(Maho::FServiceRegistry& services, std::vector<std::byte> Bytes)
    {
        Maho::VFSDetail::FPakHeader Header;
        auto Backend = std::make_shared<FPakBackend>(services);
        if (!Maho::VFSDetail::ParsePakImage(std::span<const std::byte>(Bytes.data(), Bytes.size()), Header,
                Backend->Entries))
        {
            return nullptr;
        }
        Backend->PakFileBytes = static_cast<std::uint64_t>(Bytes.size());
        Backend->PakBytes     = std::move(Bytes);
        Backend->bFromBytes   = true;
        return Backend;
    }

    [[nodiscard]] Maho::EVFSMountType GetBackendType() const noexcept override
    {
        return Maho::EVFSMountType::Pak;
    }

    [[nodiscard]] bool IsReadOnly() const noexcept override { return true; }

    [[nodiscard]] bool Exists(std::string_view RelativePath) const override
    {
        std::string Normalized;
        if (!Maho::VFSDetail::TryNormalizeRelativePath(RelativePath, Normalized))
        {
            return false;
        }
        return Entries.find(Normalized) != Entries.end();
    }

    bool ReadFile(std::string_view RelativePath, std::vector<std::byte>& OutBytes) const override
    {
        OutBytes.clear();
        const Maho::VFSDetail::FPakEntry* Entry = FindEntry(RelativePath);
        if (Entry == nullptr)
        {
            return false;
        }

        std::vector<std::byte> Payload;
        if (!ReadEntryBytes(*Entry, 0, Entry->DataSize, Payload))
        {
            return false;
        }

        // Integrity: one flipped byte anywhere in the payload makes this read refuse instead of handing
        // a silently corrupt asset to a codec that would then "decode" garbage.
        const std::uint64_t Actual = Maho::VFSDetail::Fnv1a64(
            std::span<const std::byte>(Payload.data(), Payload.size()));
        if (Actual != Entry->Checksum)
        {
            Log(Services, Maho::ELogLevel::Warn, "Archive entry checksum mismatch");
            return false;
        }

        OutBytes = std::move(Payload);
        return true;
    }

    bool ReadFileRange(std::string_view RelativePath, std::uint64_t Offset, std::size_t MaxBytes,
        std::vector<std::byte>& OutBytes) const override
    {
        OutBytes.clear();
        const Maho::VFSDetail::FPakEntry* Entry = FindEntry(RelativePath);
        if (Entry == nullptr || Offset > Entry->DataSize)
        {
            return false;
        }

        const std::uint64_t Available = Entry->DataSize - Offset;
        const std::uint64_t Wanted    = (static_cast<std::uint64_t>(MaxBytes) < Available)
            ? static_cast<std::uint64_t>(MaxBytes)
            : Available;
        if (!ReadEntryBytes(*Entry, Offset, Wanted, OutBytes))
        {
            return false;
        }

        // A range that happens to cover the WHOLE entry can be verified for free, so it is: the header
        // scans `Asset::ScanContentRoot` does stay cheap, and a caller that asks for everything still
        // gets the tamper check.
        if (Wanted == Entry->DataSize)
        {
            const std::uint64_t Actual = Maho::VFSDetail::Fnv1a64(
                std::span<const std::byte>(OutBytes.data(), OutBytes.size()));
            if (Actual != Entry->Checksum)
            {
                OutBytes.clear();
                return false;
            }
        }
        return true;
    }

    bool WriteFile(std::string_view RelativePath, std::span<const std::byte> Bytes) override
    {
        (void)RelativePath;
        (void)Bytes;
        return false; // an archive is immutable by contract; a Patch is a higher-priority mount
    }

    bool DeleteFile(std::string_view RelativePath) override
    {
        (void)RelativePath;
        return false;
    }

    [[nodiscard]] bool GetFileSize(std::string_view RelativePath, std::uint64_t& OutSize) const override
    {
        const Maho::VFSDetail::FPakEntry* Entry = FindEntry(RelativePath);
        if (Entry == nullptr)
        {
            return false;
        }
        OutSize = Entry->DataSize;
        return true;
    }

    void EnumerateFiles(std::string_view RelativeDir, bool bRecursive,
        std::vector<std::string>& OutRelativePaths) const override
    {
        std::string Prefix;
        if (!RelativeDir.empty() && !Maho::VFSDetail::TryNormalizeRelativePath(RelativeDir, Prefix))
        {
            return;
        }
        if (!Prefix.empty())
        {
            Prefix.push_back('/');
        }

        for (const auto& Pair : Entries)
        {
            const std::string& Path = Pair.first;
            if (!Prefix.empty() && Path.compare(0, Prefix.size(), Prefix) != 0)
            {
                continue;
            }
            if (!bRecursive)
            {
                const std::string_view Remainder(Path.data() + Prefix.size(),
                    Path.size() - Prefix.size());
                if (Remainder.find('/') != std::string_view::npos)
                {
                    continue;
                }
            }
            OutRelativePaths.push_back(Path);
        }
    }

private:
    [[nodiscard]] const Maho::VFSDetail::FPakEntry* FindEntry(std::string_view RelativePath) const
    {
        std::string Normalized;
        if (!Maho::VFSDetail::TryNormalizeRelativePath(RelativePath, Normalized))
        {
            return nullptr;
        }
        const auto Existing = Entries.find(Normalized);
        return (Existing == Entries.end()) ? nullptr : &Existing->second;
    }

    /// @brief Copies `[OffsetWithin, OffsetWithin + Count)` of one entry's payload into `OutBytes`.
    bool ReadEntryBytes(const Maho::VFSDetail::FPakEntry& Entry, std::uint64_t OffsetWithin,
        std::uint64_t Count, std::vector<std::byte>& OutBytes) const
    {
        OutBytes.clear();
        if (Count == 0)
        {
            return true;
        }
        if (Count > static_cast<std::uint64_t>((std::numeric_limits<std::size_t>::max)()))
        {
            return false;
        }
        const std::uint64_t Begin = Entry.DataOffset + OffsetWithin;
        if (Begin > PakFileBytes || Count > PakFileBytes - Begin)
        {
            return false;
        }

        if (bFromBytes)
        {
            const auto First = PakBytes.begin() + static_cast<std::ptrdiff_t>(Begin);
            OutBytes.assign(First, First + static_cast<std::ptrdiff_t>(Count));
            return true;
        }

        std::ifstream File(PathFromUtf8(PakPathUtf8), std::ios::binary);
        if (!File.is_open())
        {
            return false;
        }
        File.seekg(static_cast<std::streamoff>(Begin), std::ios::beg);
        if (!File)
        {
            return false;
        }
        OutBytes.resize(static_cast<std::size_t>(Count));
        File.read(reinterpret_cast<char*>(OutBytes.data()), static_cast<std::streamsize>(Count));
        if (File.fail())
        {
            OutBytes.clear();
            return false;
        }
        return true;
    }

    Maho::FServiceRegistry& Services;
    std::unordered_map<std::string, Maho::VFSDetail::FPakEntry> Entries;
    std::string           PakPathUtf8;  ///< empty for an in-memory archive
    std::vector<std::byte> PakBytes;    ///< the image, when the archive was mounted from bytes
    std::uint64_t         PakFileBytes = 0; ///< the archive's total size (both storage forms)
    bool                  bFromBytes   = false;
};

// The module

/// @brief One mount point in the table (priority + creation order decide who wins).
struct FMountRecord
{
    std::uint64_t                      Id = 0;
    std::string                        MountPoint; ///< canonical: "/" or "/a/b"
    std::shared_ptr<Maho::IVFSBackend> Backend;
    std::int32_t                       Priority = 0;
    std::uint64_t                      Sequence = 0; ///< mount order, so "later wins" is reproducible
};

class FVFSModule final
    : public Maho::IModule
    , public Maho::IVirtualFileSystem
{
public:
    // IModule
    bool Startup(Maho::FModuleContext& Context) override
    {
        Services = &Context.Services;
        if (!Services->Register<Maho::IVirtualFileSystem>(this))
        {
            Log(*Services, Maho::ELogLevel::Error, "IVirtualFileSystem registration failed");
            return false;
        }
        Log(*Services, Maho::ELogLevel::Info, "Virtual file system ready");
        return true;
    }

    void RequestStop(Maho::FModuleContext&) noexcept override
    {
        Stopping.store(true);
    }

    void Shutdown(Maho::FModuleContext& Context) noexcept override
    {
        // Core has drained all service leases and will revoke our registration.
        Mounts.clear();
        Log(Context.Services, Maho::ELogLevel::Info, "Virtual file system stopped");
    }

    Maho::FVFSMountHandle MountPhysical(std::string_view MountPoint, std::string_view PhysicalDir,
        std::int32_t Priority, bool bReadOnly) override
    {
        std::error_code ec;
        const auto directory = PathFromUtf8(PhysicalDir);
        if (directory.empty())
            return {};
        auto root = std::filesystem::absolute(directory, ec);
        if (ec)
            return {};
        root = std::filesystem::weakly_canonical(root, ec);
        if (ec || root.empty())
            return {};
        return AddMount(MountPoint, std::make_shared<FPhysicalBackend>(std::move(root), bReadOnly), Priority);
    }

    Maho::FVFSMountHandle MountMemory(std::string_view MountPoint, std::int32_t Priority) override
    {
        return AddMount(MountPoint, std::make_shared<FMemoryBackend>(), Priority);
    }

    Maho::FVFSMountHandle MountPak(std::string_view MountPoint, std::string_view PakPhysicalPath,
        std::int32_t Priority) override
    {
        if (Stopping.load())
            return {};
        auto Backend = FPakBackend::OpenFile(*Services, PakPhysicalPath);
        if (Backend == nullptr)
        {
            Log(*Services, Maho::ELogLevel::Error, "Could not open archive");
            return {};
        }
        return AddMount(MountPoint, std::move(Backend), Priority);
    }

    Maho::FVFSMountHandle MountPakFromBytes(std::string_view MountPoint, std::vector<std::byte> PakBytes,
        std::int32_t Priority) override
    {
        auto Backend = FPakBackend::OpenBytes(*Services, std::move(PakBytes));
        if (Backend == nullptr)
        {
            Log(*Services, Maho::ELogLevel::Error, "Invalid archive image");
            return {};
        }
        return AddMount(MountPoint, std::move(Backend), Priority);
    }

    Maho::FVFSMountHandle MountBackend(std::string_view MountPoint,
        std::shared_ptr<Maho::IVFSBackend> Backend, std::int32_t Priority) override
    {
        if (Backend == nullptr)
        {
            return {};
        }
        return AddMount(MountPoint, std::move(Backend), Priority);
    }

    bool Unmount(Maho::FVFSMountHandle Handle) override
    {
        if (!Handle.IsValid())
        {
            return false;
        }
        std::shared_ptr<Maho::IVFSBackend> retired;
        std::unique_lock Lock(Mutex);
        const auto       Existing = std::find_if(Mounts.begin(), Mounts.end(),
            [Handle](const FMountRecord& Record) { return Record.Id == Handle.Id; });
        if (Existing == Mounts.end())
        {
            return false;
        }
        retired = std::move(Existing->Backend); // destroy outside the table lock
        Mounts.erase(Existing);
        return true;
    }

    void UnmountAll() override
    {
        std::vector<FMountRecord> retired;
        std::unique_lock lock(Mutex);
        retired.swap(Mounts);
    }

    [[nodiscard]] std::size_t GetMountCount() const noexcept override
    {
        try
        {
            std::shared_lock lock(Mutex);
            return Mounts.size();
        }
        catch (...) { return 0; }
    }

    // IVirtualFileSystem: unified virtual path IO
    [[nodiscard]] bool Exists(std::string_view VirtualPath) const override
    {
        std::string Normalized;
        if (!Maho::VFSDetail::TryNormalizeVirtualPath(VirtualPath, Normalized))
        {
            return false;
        }
        for (const FMountRecord& Mount : SnapshotMounts())
        {
            const std::string Relative = RelativeToMount(Mount, Normalized);
            if (!Relative.empty() && Mount.Backend->Exists(Relative))
            {
                return true;
            }
        }
        return false;
    }

    bool ReadFile(std::string_view VirtualPath, std::vector<std::byte>& OutBytes) const override
    {
        OutBytes.clear();
        std::string Normalized;
        if (!Maho::VFSDetail::TryNormalizeVirtualPath(VirtualPath, Normalized))
        {
            return false;
        }
        for (const FMountRecord& Mount : SnapshotMounts())
        {
            const std::string Relative = RelativeToMount(Mount, Normalized);
            if (!Relative.empty() && Mount.Backend->ReadFile(Relative, OutBytes))
            {
                return true;
            }
        }
        return false;
    }

    bool ReadFileRange(std::string_view VirtualPath, std::uint64_t Offset, std::size_t MaxBytes,
        std::vector<std::byte>& OutBytes) const override
    {
        OutBytes.clear();
        std::string Normalized;
        if (!Maho::VFSDetail::TryNormalizeVirtualPath(VirtualPath, Normalized))
        {
            return false;
        }
        for (const FMountRecord& Mount : SnapshotMounts())
        {
            const std::string Relative = RelativeToMount(Mount, Normalized);
            if (!Relative.empty() && Mount.Backend->ReadFileRange(Relative, Offset, MaxBytes, OutBytes))
            {
                return true;
            }
        }
        return false;
    }

    bool ReadTextFile(std::string_view VirtualPath, std::string& OutText) const override
    {
        OutText.clear();
        std::vector<std::byte> Bytes;
        if (!ReadFile(VirtualPath, Bytes))
        {
            return false;
        }
        if (!Bytes.empty())
            OutText.assign(reinterpret_cast<const char*>(Bytes.data()), Bytes.size());
        return true;
    }

    bool WriteFile(std::string_view VirtualPath, std::span<const std::byte> Bytes) override
    {
        if (Stopping.load())
            return false;
        std::string Normalized;
        if (!Maho::VFSDetail::TryNormalizeVirtualPath(VirtualPath, Normalized))
        {
            return false;
        }

        // The FIRST writable mount that matches wins -- whether or not the file already exists there.
        // That is the Patch semantics: a write lands in the topmost writable layer, not in whichever
        // layer happens to contain the old copy.
        for (const FMountRecord& Mount : SnapshotMounts())
        {
            const std::string Relative = RelativeToMount(Mount, Normalized);
            if (Relative.empty() || Mount.Backend->IsReadOnly())
            {
                continue;
            }
            if (Mount.Backend->WriteFile(Relative, Bytes))
            {
                return true;
            }
        }
        return false;
    }

    bool DeleteFile(std::string_view VirtualPath) override
    {
        if (Stopping.load())
            return false;
        std::string Normalized;
        if (!Maho::VFSDetail::TryNormalizeVirtualPath(VirtualPath, Normalized))
        {
            return false;
        }
        for (const FMountRecord& Mount : SnapshotMounts())
        {
            const std::string Relative = RelativeToMount(Mount, Normalized);
            if (Relative.empty() || Mount.Backend->IsReadOnly() || !Mount.Backend->Exists(Relative))
            {
                continue;
            }
            if (Mount.Backend->DeleteFile(Relative))
            {
                return true;
            }
        }
        return false;
    }

    [[nodiscard]] bool GetFileInfo(std::string_view VirtualPath,
        Maho::FVFSFileInfo& OutInfo) const override
    {
        OutInfo = Maho::FVFSFileInfo{};
        std::string Normalized;
        if (!Maho::VFSDetail::TryNormalizeVirtualPath(VirtualPath, Normalized))
        {
            return false;
        }
        for (const FMountRecord& Mount : SnapshotMounts())
        {
            const std::string Relative = RelativeToMount(Mount, Normalized);
            std::uint64_t     Size     = 0;
            if (Relative.empty() || !Mount.Backend->GetFileSize(Relative, Size))
            {
                continue;
            }
            OutInfo.VirtualPath = Normalized;
            OutInfo.SizeBytes   = Size;
            OutInfo.bReadOnly   = Mount.Backend->IsReadOnly();
            OutInfo.SourceType  = Mount.Backend->GetBackendType();
            OutInfo.Priority    = Mount.Priority;
            return true;
        }
        return false;
    }

    void EnumerateFiles(std::string_view VirtualDir, bool bRecursive,
        std::vector<Maho::FVFSFileInfo>& OutFiles) const override
    {
        OutFiles.clear();
        std::string Dir;
        if (!Maho::VFSDetail::TryNormalizeMountPoint(VirtualDir, Dir))
        {
            return;
        }

        // Highest priority first, so the FIRST provider of a path is also the one whose metadata the
        // listing reports; `Seen` is what turns "N mounts may have this file" into one entry.
        std::unordered_set<std::string> Seen;
        for (const FMountRecord& Mount : SnapshotMounts())
        {
            if (!Maho::VFSDetail::IsSameOrUnder(Dir, Mount.MountPoint)
                && !Maho::VFSDetail::IsSameOrUnder(Mount.MountPoint, Dir))
            {
                continue; // no overlap at all between this mount and the requested directory
            }

            std::string RelativeDir;
            if (Dir.size() > Mount.MountPoint.size())
            {
                RelativeDir = (Mount.MountPoint == "/") ? Dir.substr(1) : Dir.substr(Mount.MountPoint.size() + 1);
            }

            std::vector<std::string> RelativePaths;
            Mount.Backend->EnumerateFiles(RelativeDir, bRecursive, RelativePaths);
            for (const std::string& RelativePath : RelativePaths)
            {
                std::string canonical;
                if (!Maho::VFSDetail::TryNormalizeRelativePath(RelativePath, canonical) || canonical != RelativePath)
                    continue;
                const std::string VirtualPath = Maho::VFSDetail::JoinVirtualPath(Mount.MountPoint, RelativePath);
                if (VirtualPath.size() > Maho::VFSDetail::KPakMaxPathBytes || Dir == VirtualPath
                    || !Maho::VFSDetail::IsSameOrUnder(Dir, VirtualPath)
                    || (!bRecursive && VirtualPath.find('/', Dir == "/" ? 1 : Dir.size() + 1) != std::string::npos))
                {
                    continue;
                }
                if (!Seen.insert(VirtualPath).second)
                {
                    continue; // a higher-priority mount already listed it
                }

                std::uint64_t Size = 0;
                (void)Mount.Backend->GetFileSize(RelativePath, Size);

                Maho::FVFSFileInfo Info;
                Info.VirtualPath = VirtualPath;
                Info.SizeBytes   = Size;
                Info.bReadOnly   = Mount.Backend->IsReadOnly();
                Info.SourceType  = Mount.Backend->GetBackendType();
                Info.Priority    = Mount.Priority;
                OutFiles.push_back(std::move(Info));
            }
        }

        std::sort(OutFiles.begin(), OutFiles.end(),
            [](const Maho::FVFSFileInfo& Left, const Maho::FVFSFileInfo& Right)
            { return Left.VirtualPath < Right.VirtualPath; });
    }

    // IVirtualFileSystem: `.mpak` builder
    bool BuildPakFile(std::string_view DestinationPhysicalPath,
        std::span<const Maho::FVFSPakEntryInput> Entries) const override
    {
        std::vector<std::byte> Image;
        if (!BuildPakBytes(Entries, Image))
        {
            return false;
        }

        const std::filesystem::path Destination = PathFromUtf8(DestinationPhysicalPath);
        if (Destination.empty())
        {
            return false;
        }

        std::error_code             ErrorCode;
        const std::filesystem::path Parent = Destination.parent_path();
        if (!Parent.empty() && !std::filesystem::is_directory(Parent, ErrorCode))
        {
            ErrorCode.clear();
            (void)std::filesystem::create_directories(Parent, ErrorCode);
        }

        std::ofstream File(Destination, std::ios::binary | std::ios::trunc);
        if (!File.is_open())
        {
            Log(*Services, Maho::ELogLevel::Error, "Could not create archive");
            return false;
        }
        File.write(reinterpret_cast<const char*>(Image.data()), static_cast<std::streamsize>(Image.size()));
        File.close();
        if (File.fail())
        {
            return false;
        }
        Log(*Services, Maho::ELogLevel::Info, "Archive written");
        return true;
    }

    [[nodiscard]] bool BuildPakBytes(std::span<const Maho::FVFSPakEntryInput> Entries,
        std::vector<std::byte>& OutPakBytes) const override
    {
        if (Stopping.load())
        {
            OutPakBytes.clear();
            return false;
        }
        if (!Maho::VFSDetail::BuildPakImage(Entries, OutPakBytes))
        {
            OutPakBytes.clear();
            Log(*Services, Maho::ELogLevel::Error, "Invalid archive entry set");
            return false;
        }
        return true;
    }

private:
    /// @brief Copies the mount table (each entry pins its backend), leaving the lock immediately.
    [[nodiscard]] std::vector<FMountRecord> SnapshotMounts() const
    {
        std::shared_lock Lock(Mutex);
        return Mounts;
    }

    /// @brief Appends one mount and re-sorts (high priority first, later mount first at equal priority).
    [[nodiscard]] Maho::FVFSMountHandle AddMount(std::string_view MountPoint,
        std::shared_ptr<Maho::IVFSBackend> Backend, std::int32_t Priority)
    {
        std::string NormalizedPoint;
        if (Backend == nullptr || !Maho::VFSDetail::TryNormalizeMountPoint(MountPoint, NormalizedPoint))
        {
            Log(*Services, Maho::ELogLevel::Error, "Invalid mount point");
            return {};
        }

        FMountRecord Record;
        std::unique_lock Lock(Mutex);
        if (Stopping.load() || NextMountId == 0)
            return {};
        Record.Id         = NextMountId++;
        Record.MountPoint = std::move(NormalizedPoint);
        Record.Backend    = std::move(Backend);
        Record.Priority   = Priority;
        Record.Sequence   = NextMountSequence++;
        const std::uint64_t Id = Record.Id;
        Mounts.push_back(std::move(Record));

        std::stable_sort(Mounts.begin(), Mounts.end(),
            [](const FMountRecord& Left, const FMountRecord& Right)
            {
                if (Left.Priority != Right.Priority)
                {
                    return Left.Priority > Right.Priority;
                }
                return Left.Sequence > Right.Sequence;
            });
        return Maho::FVFSMountHandle{ Id };
    }

    /// @brief The mount-relative form of `VirtualPath` under `Mount`, or `""` when it does not apply.
    [[nodiscard]] static std::string RelativeToMount(const FMountRecord& Mount,
        std::string_view VirtualPath)
    {
        const std::string& Point = Mount.MountPoint;
        if (Point == "/")
        {
            return std::string(VirtualPath.substr(1));
        }
        if (VirtualPath.size() <= Point.size() || VirtualPath.compare(0, Point.size(), Point) != 0
            || VirtualPath[Point.size()] != '/')
        {
            return {};
        }
        return std::string(VirtualPath.substr(Point.size() + 1));
    }

    Maho::FServiceRegistry* Services = nullptr;
    std::atomic<bool> Stopping{false};
    mutable std::shared_mutex   Mutex;
    std::vector<FMountRecord>   Mounts; ///< kept sorted: [0] is the highest-priority provider
    std::uint64_t               NextMountId       = 1;
    std::uint64_t               NextMountSequence = 1;
};



} // namespace

MAHO_IMPLEMENT_MODULE(FVFSModule, "VFS", nullptr)
