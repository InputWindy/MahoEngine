#include <Core/HAL/DirectoryWatcher.h>
#include "NativeError.h"
#include <cstddef>
#include <memory>
#include <string>
#include <utility>
#if MAHO_PLATFORM_LINUX || MAHO_PLATFORM_ANDROID
#  include <sys/inotify.h>
#  include <unistd.h>
#elif MAHO_PLATFORM_MACOS || MAHO_PLATFORM_IOS
#  include <map>
#endif

namespace Maho::HAL
{
namespace fs = std::filesystem;

struct FDirectoryWatcher::FImpl
{
#if MAHO_PLATFORM_WINDOWS
    HANDLE Directory = INVALID_HANDLE_VALUE;
    OVERLAPPED Request{};
    alignas(DWORD) std::byte Buffer[32768]{};
    bool Pending = false;

    ~FImpl()
    {
        if (Pending)
        {
            // Cancellation is asynchronous. Keep both the buffer and request alive.
            CancelIoEx(Directory, &Request);
            DWORD ignored = 0;
            GetOverlappedResult(Directory, &Request, &ignored, TRUE);
        }
        if (Request.hEvent)
            CloseHandle(Request.hEvent);
        if (Directory != INVALID_HANDLE_VALUE)
            CloseHandle(Directory);
    }

    void Arm(std::error_code& ec)
    {
        constexpr DWORD mask = FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_DIR_NAME |
                               FILE_NOTIFY_CHANGE_LAST_WRITE | FILE_NOTIFY_CHANGE_SIZE;
        const HANDLE event = Request.hEvent;
        Request = {};
        Request.hEvent = event;
        ResetEvent(event);
        Pending = ReadDirectoryChangesW(Directory, Buffer, sizeof Buffer, FALSE,
                                         mask, nullptr, &Request, nullptr) != FALSE;
        if (!Pending)
            ec = Detail::LastError();
    }

    void Start(const fs::path& path, std::error_code& ec)
    {
        Directory = CreateFileW(path.c_str(), FILE_LIST_DIRECTORY,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
            FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OVERLAPPED, nullptr);
        if (Directory == INVALID_HANDLE_VALUE)
        {
            ec = Detail::LastError();
            return;
        }
        Request.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (!Request.hEvent)
            ec = Detail::LastError();
        else
            Arm(ec);
    }

    void Read(std::vector<FFileChange>& changes, std::error_code& ec)
    {
        DWORD bytes = 0;
        if (!GetOverlappedResult(Directory, &Request, &bytes, FALSE))
        {
            const auto status = GetLastError();
            if (status == ERROR_IO_INCOMPLETE)
                return;
            Pending = false;
            if (status != ERROR_NOTIFY_ENUM_DIR)
            {
                ec = {static_cast<int>(status), std::system_category()};
                return;
            }
            bytes = 0;
        }
        Pending = false;
        if (bytes == 0)
            changes.push_back({EFileChange::Rescan, {}});
        for (DWORD offset = 0; offset < bytes;)
        {
            auto* event = reinterpret_cast<const FILE_NOTIFY_INFORMATION*>(Buffer + offset);
            EFileChange kind = EFileChange::Modified;
            if (event->Action == FILE_ACTION_ADDED || event->Action == FILE_ACTION_RENAMED_NEW_NAME)
                kind = EFileChange::Added;
            if (event->Action == FILE_ACTION_REMOVED || event->Action == FILE_ACTION_RENAMED_OLD_NAME)
                kind = EFileChange::Removed;
            changes.push_back({kind, std::wstring(event->FileName, event->FileNameLength / sizeof(wchar_t))});
            if (!event->NextEntryOffset)
                break;
            offset += event->NextEntryOffset;
        }
        Arm(ec);
        if (ec.value() == ERROR_NOTIFY_ENUM_DIR)
        {
            changes.push_back({EFileChange::Rescan, {}});
            ec.clear();
            Arm(ec); // Retry once. A persistent error invalidates the watch.
        }
    }
#elif MAHO_PLATFORM_LINUX || MAHO_PLATFORM_ANDROID
    int Queue = -1;

    ~FImpl() { if (Queue >= 0) close(Queue); }

    void Start(const fs::path& path, std::error_code& ec)
    {
        constexpr auto mask = IN_CREATE | IN_MOVED_TO | IN_DELETE | IN_MOVED_FROM |
                              IN_MODIFY | IN_CLOSE_WRITE | IN_ATTRIB | IN_DELETE_SELF | IN_MOVE_SELF | IN_ONLYDIR;
        Queue = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
        if (Queue < 0 || inotify_add_watch(Queue, path.c_str(), mask) < 0)
            ec = Detail::LastError();
    }

    void Read(std::vector<FFileChange>& changes, std::error_code& ec)
    {
        alignas(inotify_event) std::byte buffer[16384];
        ssize_t bytes;
        do { bytes = read(Queue, buffer, sizeof buffer); } while (bytes < 0 && errno == EINTR);
        if (bytes < 0)
        {
            if (errno != EAGAIN)
                ec = Detail::LastError();
            return;
        }
        for (ssize_t offset = 0; offset < bytes;)
        {
            const auto* event = reinterpret_cast<const inotify_event*>(buffer + offset);
            offset += sizeof(inotify_event) + event->len;
            if (event->mask & (IN_IGNORED | IN_UNMOUNT | IN_DELETE_SELF | IN_MOVE_SELF))
            {
                ec = std::make_error_code(std::errc::no_such_file_or_directory);
                return;
            }
            if (event->mask & IN_Q_OVERFLOW)
                changes.push_back({EFileChange::Rescan, {}});
            else if (event->len)
            {
                EFileChange kind = EFileChange::Modified;
                if (event->mask & (IN_CREATE | IN_MOVED_TO))
                    kind = EFileChange::Added;
                if (event->mask & (IN_DELETE | IN_MOVED_FROM))
                    kind = EFileChange::Removed;
                changes.push_back({kind, event->name});
            }
        }
    }
#else
    // A directory-only kqueue watch cannot report writes to existing children.
    // Snapshot direct children on demand without a run loop or per-file descriptors.
    struct FStamp
    {
        fs::file_type Type;
        fs::file_time_type Time{};
        std::uintmax_t Size{};
        fs::path Link{};
        bool operator==(const FStamp&) const = default;
    };
    using FSnapshot = std::map<fs::path, FStamp>;
    fs::path Directory;
    FSnapshot Previous;

    FSnapshot Snapshot(std::error_code& ec) const
    {
        FSnapshot result;
        for (fs::directory_iterator it(Directory, ec), end; !ec && it != end; it.increment(ec))
        {
            FStamp stamp{it->symlink_status(ec).type()};
            if (!ec && stamp.Type == fs::file_type::regular)
            {
                stamp.Size = it->file_size(ec);
                if (!ec)
                    stamp.Time = it->last_write_time(ec);
            }
            else if (!ec && stamp.Type == fs::file_type::symlink)
                stamp.Link = fs::read_symlink(it->path(), ec);
            if (ec == std::errc::no_such_file_or_directory)
            {
                ec.clear();
                continue;
            }
            if (ec)
                return {};
            result.emplace(it->path().filename(), stamp);
        }
        return result;
    }

    void Start(const fs::path& path, std::error_code& ec)
    {
        Directory = fs::absolute(path, ec);
        if (!ec)
            Previous = Snapshot(ec);
    }

    void Read(std::vector<FFileChange>& changes, std::error_code& ec)
    {
        auto current = Snapshot(ec);
        if (ec)
            return;
        for (const auto& [name, stamp] : Previous)
            if (!current.contains(name))
                changes.push_back({EFileChange::Removed, name});
        for (const auto& [name, stamp] : current)
        {
            auto old = Previous.find(name);
            if (old == Previous.end())
                changes.push_back({EFileChange::Added, name});
            else if (old->second != stamp)
                changes.push_back({EFileChange::Modified, name});
        }
        Previous = std::move(current);
    }
#endif
};

FDirectoryWatcher::~FDirectoryWatcher() { Close(); }
FDirectoryWatcher::FDirectoryWatcher(FDirectoryWatcher&& other) noexcept
    : Impl(std::exchange(other.Impl, nullptr)) {}

FDirectoryWatcher& FDirectoryWatcher::operator=(FDirectoryWatcher&& other) noexcept
{
    if (this != &other)
    {
        Close();
        Impl = std::exchange(other.Impl, nullptr);
    }
    return *this;
}

bool FDirectoryWatcher::Open(const fs::path& directory, std::error_code& ec)
{
    ec.clear();
    if (IsOpen())
        ec = std::make_error_code(std::errc::device_or_resource_busy);
    else if (Detail::InvalidPath(directory))
        ec = std::make_error_code(std::errc::invalid_argument);
    else if (!fs::is_directory(directory, ec) && !ec)
        ec = std::make_error_code(std::errc::not_a_directory);
    if (ec)
        return false;
    auto watcher = std::make_unique<FImpl>();
    watcher->Start(directory, ec);
    if (ec)
        return false;
    Impl = watcher.release();
    return true;
}

std::vector<FFileChange> FDirectoryWatcher::Poll(std::error_code& ec)
{
    ec.clear();
    std::vector<FFileChange> changes;
    if (Impl)
    {
        Impl->Read(changes, ec);
        if (ec)
            Close();
    }
    else
        ec = std::make_error_code(std::errc::bad_file_descriptor);
    return changes;
}

void FDirectoryWatcher::Close() noexcept { delete std::exchange(Impl, nullptr); }
} // namespace Maho::HAL
