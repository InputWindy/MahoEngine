#include <Core/HAL/MemoryMappedFile.h>
#include "NativeError.h"
#include <utility>
#if !MAHO_PLATFORM_WINDOWS
#  include <fcntl.h>
#  include <sys/mman.h>
#  include <sys/stat.h>
#  include <unistd.h>
#endif

namespace Maho::HAL
{
FMemoryMappedFile::~FMemoryMappedFile() { Close(); }

FMemoryMappedFile::FMemoryMappedFile(FMemoryMappedFile&& other) noexcept
{
    *this = std::move(other);
}

FMemoryMappedFile& FMemoryMappedFile::operator=(FMemoryMappedFile&& other) noexcept
{
    if (this != &other)
    {
        Close();
        Data = std::exchange(other.Data, nullptr);
        Size = std::exchange(other.Size, 0);
        Opened = std::exchange(other.Opened, false);
        Writable = std::exchange(other.Writable, false);
    }
    return *this;
}

bool FMemoryMappedFile::Open(const std::filesystem::path& file, EMapAccess access, std::error_code& ec)
{
    ec.clear();
    if (Opened)
        ec = std::make_error_code(std::errc::device_or_resource_busy);
    else if (Detail::InvalidPath(file) || (access != EMapAccess::ReadOnly && access != EMapAccess::ReadWrite))
        ec = std::make_error_code(std::errc::invalid_argument);
    if (ec)
        return false;

    const bool writable = access == EMapAccess::ReadWrite;
    // Query size from the same open file that backs the mapping.
    std::size_t length = 0;
    void* view = nullptr;
#if MAHO_PLATFORM_WINDOWS
    HANDLE handle = CreateFileW(file.c_str(), writable ? GENERIC_READ | GENERIC_WRITE : GENERIC_READ,
                                FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                                OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (handle == INVALID_HANDLE_VALUE)
    {
        ec = Detail::LastError();
        return false;
    }
    LARGE_INTEGER size{};
    if (GetFileType(handle) != FILE_TYPE_DISK)
        ec = std::make_error_code(std::errc::invalid_argument);
    else if (!GetFileSizeEx(handle, &size))
        ec = Detail::LastError();
    else if (size.QuadPart > 0)
    {
        length = static_cast<std::size_t>(size.QuadPart);
        HANDLE mapping = CreateFileMappingW(handle, nullptr, writable ? PAGE_READWRITE : PAGE_READONLY, 0, 0, nullptr);
        if (!mapping)
            ec = Detail::LastError();
        else
        {
            view = MapViewOfFile(mapping, writable ? FILE_MAP_WRITE : FILE_MAP_READ, 0, 0, length);
            if (!view)
                ec = Detail::LastError();
            CloseHandle(mapping);
        }
    }
    CloseHandle(handle);
#else
    const int fd = open(file.c_str(), (writable ? O_RDWR : O_RDONLY) | O_CLOEXEC | O_NONBLOCK);
    if (fd < 0)
    {
        ec = Detail::LastError();
        return false;
    }
    struct stat info{};
    if (fstat(fd, &info) != 0)
        ec = Detail::LastError();
    else if (!S_ISREG(info.st_mode))
        ec = std::make_error_code(std::errc::invalid_argument);
    else if (info.st_size > 0)
    {
        length = static_cast<std::size_t>(info.st_size);
        view = mmap(nullptr, length, writable ? PROT_READ | PROT_WRITE : PROT_READ, MAP_SHARED, fd, 0);
        if (view == MAP_FAILED)
            ec = Detail::LastError();
    }
    close(fd);
#endif
    if (ec)
        return false;
    Data = static_cast<std::byte*>(view);
    Size = length;
    Writable = writable;
    Opened = true;
    return true;
}

bool FMemoryMappedFile::Flush(std::error_code& ec) const noexcept
{
    ec.clear();
    if (!Opened)
        ec = std::make_error_code(std::errc::bad_file_descriptor);
    else if (Writable && Size)
    {
#if MAHO_PLATFORM_WINDOWS
        if (!FlushViewOfFile(Data, Size))
#else
        if (msync(Data, Size, MS_SYNC) != 0)
#endif
            ec = Detail::LastError();
    }
    return !ec;
}

void FMemoryMappedFile::Close() noexcept
{
    if (Size)
    {
#if MAHO_PLATFORM_WINDOWS
        UnmapViewOfFile(Data);
#else
        munmap(Data, Size);
#endif
    }
    Data = nullptr;
    Size = 0;
    Opened = Writable = false;
}
} // namespace Maho::HAL
