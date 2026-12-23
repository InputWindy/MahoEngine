// Adapted from Maho2 Log and its dedicated writer, copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
#if defined(_MSC_VER)
#  define _CRT_SECURE_NO_WARNINGS // HAL specifies std::getenv for reads.
#endif
#include <Core/HAL/Paths.h>
#include <Core/HAL/Thread.h>
#include <Core/Module/Module.h>
#include <Log/ILog.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <filesystem>
#include <fstream>
#include <future>
#include <mutex>
#include <system_error>

namespace
{
using namespace Maho;
constexpr std::size_t KRingCapacity = 2048;

#if MAHO_WITH_LOGGING
constexpr std::uint64_t KMaxLogFileBytes = 5u * 1024u * 1024u;
constexpr int KMaxLogBackupCount = 3;

[[nodiscard]] const char* LevelTag(Maho::ELogLevel Level) noexcept
{
    switch (Level)
    {
    case Maho::ELogLevel::Trace:    return "TRACE";
    case Maho::ELogLevel::Debug:    return "DEBUG";
    case Maho::ELogLevel::Info:     return "INFO ";
    case Maho::ELogLevel::Warn:     return "WARN ";
    case Maho::ELogLevel::Error:    return "ERROR";
    case Maho::ELogLevel::Critical: return "CRIT ";
    }
    return "INFO ";
}

std::filesystem::path DefaultLogPath()
{
    std::error_code ec;
#if MAHO_PLATFORM_ANDROID || MAHO_PLATFORM_IOS
    auto root = HAL::GetApplicationDirectory(HAL::EApplicationDirectory::Data, "Maho", ec);
#else
    auto root = std::filesystem::absolute("Saved", ec);
#endif
    if (ec || root.empty())
        return {};
    return root / "Logs" / "Maho.log";
}
#endif

// UTC avoids the shared state of std::localtime and platform-specific APIs.
std::string FormatTimestampNow()
{
    using namespace std::chrono;
    const auto now = floor<milliseconds>(system_clock::now());
    const auto day = floor<days>(now);
    const year_month_day date{day};
    const hh_mm_ss time{now - day};
    char buffer[40]{};
    std::snprintf(buffer, sizeof(buffer), "%04d-%02u-%02u %02d:%02d:%02d.%03dZ",
                  int(date.year()), unsigned(date.month()), unsigned(date.day()),
                  int(time.hours().count()), int(time.minutes().count()), int(time.seconds().count()),
                  int(time.subseconds().count()));
    return buffer;
}

class FLogModule final : public IModule, public ILog
{
public:
    bool Startup(FModuleContext& context) override
    {
        if (const char* value = std::getenv("MAHO_LOG_STDERR"); value && *value && std::string_view(value) != "0")
            SetConsoleStream(ELogConsoleStreamType::Stderr);
#if MAHO_WITH_LOGGING
        LogFilePath = DefaultLogPath();
        Writer = std::async(std::launch::async, [this] { RunWriter(); });
#endif
        return context.Services.Register<ILog>(this);
    }

    void RequestStop(FModuleContext&) noexcept override
    {
        Stopping.store(true);
#if MAHO_WITH_LOGGING
        WakeWriter();
#endif
    }

    EModuleStopStatus PollStop(FModuleContext&) noexcept override
    {
#if MAHO_WITH_LOGGING
        if (Writer.valid())
        {
            if (Writer.wait_for(std::chrono::seconds::zero()) != std::future_status::ready)
                return EModuleStopStatus::Pending;
            // Release the completed async state while the image is still loaded.
            try { Writer.get(); }
            catch (...) { return EModuleStopStatus::Failed; }
        }
#endif
        return EModuleStopStatus::Ready;
    }

    void Shutdown(FModuleContext& context) override
    {
        context.Services.Unregister<ILog>(this);
    }

    void SetLevel(ELogLevel level) noexcept override { MinLevel.store(level); }
    ELogLevel GetLevel() const noexcept override { return MinLevel.load(); }
    void SetConsoleStream(ELogConsoleStreamType stream) noexcept override { ConsoleStream.store(stream); }
    ELogConsoleStreamType GetConsoleStream() const noexcept override { return ConsoleStream.load(); }

    void LogRaw(ELogLevel level, std::string_view category, std::string_view message) override
    {
        if (level < GetLevel() || Stopping.load())
            return;
        FLogEntry entry{0, level, FormatTimestampNow(), std::string(category), std::string(message)};
        {
            std::lock_guard lock(Mutex);
            if (Stopping.load())
                return;
            // Publish the sequence, snapshot and output in the same order.
            entry.Sequence = NextSequence;
            Ring.push_back(std::move(entry));
#if MAHO_WITH_LOGGING
            try { Queue.push_back(Ring.back()); }
            catch (...) { Ring.pop_back(); throw; }
#endif
            ++NextSequence;
            if (Ring.size() > KRingCapacity)
                Ring.pop_front();
        }
#if MAHO_WITH_LOGGING
        WakeWriter();
#endif
    }

    void Flush() override
    {
#if MAHO_WITH_LOGGING
        std::unique_lock lock(Mutex);
        const auto target = NextSequence - 1;
        if (Flushed >= target)
            return;
        FlushThrough = target;
        WakeWriter();
        Drained.wait(lock, [&] { return Flushed >= target || WriterFailed; });
#endif
    }

    void CopyRecentEntries(std::uint64_t after, std::vector<FLogEntry>& out) const override
    {
        out.clear();
        std::lock_guard lock(Mutex);
        for (const auto& entry : Ring)
            if (entry.Sequence > after)
                out.push_back(entry);
    }

private:
    std::atomic<ELogLevel> MinLevel{ELogLevel::Info};
    std::atomic<ELogConsoleStreamType> ConsoleStream{ELogConsoleStreamType::Stdout};
    std::atomic<bool> Stopping{false};
    mutable std::mutex Mutex;
    std::deque<FLogEntry> Ring;
    std::uint64_t NextSequence = 1;

#if MAHO_WITH_LOGGING
    // This queue contains only owned log entries. No foreign callbacks or Task dependency.
    std::deque<FLogEntry> Queue;
    std::atomic<bool> Wake{false};
    std::condition_variable Drained;
    std::uint64_t FlushThrough = 0;
    std::uint64_t Flushed = 0;
    bool WriterFailed = false;
    std::filesystem::path LogFilePath;
    std::ofstream LogFile;
    std::uint64_t CurrentFileBytes = 0;
    std::future<void> Writer;

    void WakeWriter() noexcept
    {
        Wake.store(true);
        Wake.notify_one();
    }

    void RunWriter()
    {
        try
        {
            std::error_code ec;
            (void)HAL::SetCurrentThreadName("Log", ec);
            OpenLogFileOnServer();
            std::deque<FLogEntry> batch;
            for (;;)
            {
                Wake.wait(false);
                Wake.store(false);
                bool stop;
                bool flush;
                std::uint64_t through;
                {
                    std::lock_guard lock(Mutex);
                    batch.swap(Queue);
                    through = NextSequence - 1;
                    stop = Stopping.load();
                    flush = stop || FlushThrough > Flushed;
                }
                for (const auto& entry : batch)
                    WriteEntryOnServer(entry);
                batch.clear();
                if (flush)
                {
                    if (LogFile.is_open())
                        LogFile.flush();
                    std::fflush(stdout);
                    std::fflush(stderr);
                    {
                        std::lock_guard lock(Mutex);
                        Flushed = through;
                    }
                    Drained.notify_all();
                }
                if (stop)
                    break;
            }
            CloseLogFileOnServer();
        }
        catch (...)
        {
            {
                std::lock_guard lock(Mutex);
                Stopping.store(true);
                WriterFailed = true;
            }
            Drained.notify_all();
            throw;
        }
    }

    void OpenLogFileOnServer()
    {
        CloseLogFileOnServer();
        if (LogFilePath.empty())
        {
            return;
        }

        std::error_code ErrorCode;
        const std::filesystem::path ParentDir = LogFilePath.parent_path();
        if (!ParentDir.empty())
        {
            (void)std::filesystem::create_directories(ParentDir, ErrorCode);
        }

        ErrorCode.clear();
        if (std::filesystem::exists(LogFilePath, ErrorCode) && !ErrorCode)
        {
            const std::uint64_t ExistingSize = std::filesystem::file_size(LogFilePath, ErrorCode);
            if (!ErrorCode && ExistingSize >= KMaxLogFileBytes)
            {
                RotateLogFilesOnServer();
            }
        }

        LogFile.open(LogFilePath, std::ios::binary | std::ios::app);
        if (LogFile.is_open())
        {
            ErrorCode.clear();
            const std::uint64_t Size = std::filesystem::file_size(LogFilePath, ErrorCode);
            CurrentFileBytes = ErrorCode ? 0u : Size;
        }
        else
        {
            CurrentFileBytes = 0u;
        }
    }

    void CloseLogFileOnServer()
    {
        if (LogFile.is_open())
        {
            LogFile.flush();
            LogFile.close();
        }
        CurrentFileBytes = 0u;
    }

    [[nodiscard]] std::filesystem::path MakeBackupPath(int Index) const
    {
        std::filesystem::path Backup = LogFilePath;
        Backup += ".";
        Backup += std::to_string(Index);
        return Backup;
    }

    void RotateLogFilesOnServer()
    {
        CloseLogFileOnServer();
        if (LogFilePath.empty())
        {
            return;
        }

        std::error_code ErrorCode;
        const std::filesystem::path Oldest = MakeBackupPath(KMaxLogBackupCount);
        (void)std::filesystem::remove(Oldest, ErrorCode);

        for (int Index = KMaxLogBackupCount - 1; Index >= 1; --Index)
        {
            const std::filesystem::path Source = MakeBackupPath(Index);
            const std::filesystem::path Target = MakeBackupPath(Index + 1);
            ErrorCode.clear();
            if (std::filesystem::exists(Source, ErrorCode) && !ErrorCode)
            {
                ErrorCode.clear();
                std::filesystem::rename(Source, Target, ErrorCode);
            }
        }

        ErrorCode.clear();
        if (std::filesystem::exists(LogFilePath, ErrorCode) && !ErrorCode)
        {
            ErrorCode.clear();
            std::filesystem::rename(LogFilePath, MakeBackupPath(1), ErrorCode);
        }
    }

    void WriteEntryOnServer(const Maho::FLogEntry& Entry)
    {
        const char* Tag = LevelTag(Entry.Level);

        std::string PlainLine;
        PlainLine.reserve(Entry.Timestamp.size() + Entry.Category.size() + Entry.Message.size() + 18);
        PlainLine.push_back('[');
        PlainLine.append(Entry.Timestamp);
        PlainLine.append("] [");
        PlainLine.append(Tag);
        PlainLine.append("] [");
        PlainLine.append(Entry.Category);
        PlainLine.append("] ");
        PlainLine.append(Entry.Message);
        PlainLine.push_back('\n');

        const auto stream = GetConsoleStream();
        if (stream != ELogConsoleStreamType::None)
        {
            FILE* out = stream == ELogConsoleStreamType::Stderr ? stderr : stdout;
            std::fwrite(PlainLine.data(), 1, PlainLine.size(), out);
            if (Entry.Level >= ELogLevel::Warn)
                std::fflush(out);
        }

        // Rotating file output.
        if (LogFile.is_open())
        {
            if (CurrentFileBytes + PlainLine.size() > KMaxLogFileBytes)
            {
                RotateLogFilesOnServer();
                LogFile.open(LogFilePath, std::ios::binary | std::ios::app);
                CurrentFileBytes = 0u;
            }
            if (LogFile.is_open())
            {
                LogFile.write(PlainLine.data(), static_cast<std::streamsize>(PlainLine.size()));
                CurrentFileBytes += static_cast<std::uint64_t>(PlainLine.size());
                if (Entry.Level >= Maho::ELogLevel::Error)
                {
                    LogFile.flush();
                }
            }
        }
    }
#endif
};
} // namespace

MAHO_IMPLEMENT_MODULE(FLogModule, "Log", nullptr)
