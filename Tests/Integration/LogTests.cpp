#include <Core/Diagnostics/Fatal.h>
#include <Log/ILog.h>
#include <MahoPlugins.h>

#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <future>
#include <iterator>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace
{
using namespace Maho;
namespace fs = std::filesystem;
using EStatus = EModuleOperationStatus;
const fs::path File = "Saved/Logs/Maho.log";
constexpr int Producers = 4;
constexpr int PerProducer = 32;

#define EXPECT(expr) do { if (!(expr)) { std::fprintf(stderr, "LogTests %d: %s\n", __LINE__, #expr); return false; } } while (false)

// A host-owned registration lets us exercise a failing Startup without
// depending on another plugin or the implementation of Log.
struct FReservedLog final : ILog
{
    void SetLevel(ELogLevel) noexcept override {}
    ELogLevel GetLevel() const noexcept override { return ELogLevel::Info; }
    void LogRaw(ELogLevel, std::string_view, std::string_view) override {}
    void Flush() override {}
    void SetConsoleStream(ELogConsoleStreamType) noexcept override {}
    ELogConsoleStreamType GetConsoleStream() const noexcept override { return ELogConsoleStreamType::None; }
    void CopyRecentEntries(std::uint64_t, std::vector<FLogEntry>& out) const override { out.clear(); }
};

#if MAHO_WITH_LOGGING
std::string Read(const fs::path& path)
{
    std::ifstream input(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
}
#endif

std::string Message(int id)
{
    return "concurrent-message-" + std::to_string(id) + "!";
}

bool WriteConcurrent(ILog& log, std::uint64_t& cursor)
{
    std::array<std::future<bool>, Producers> workers;
    for (int i = 0; i < Producers; ++i)
    {
        workers[i] = std::async(std::launch::async, [i]() noexcept {
            try
            {
                auto writer = GetLog();
                if (!writer)
                    return false;
                for (int j = 0; j < PerProducer; ++j)
                    writer->LogRaw(ELogLevel::Info, "Threads", Message(i * PerProducer + j));
                return true;
            }
            catch (...) { return false; }
        });
    }
    for (auto& worker : workers)
        EXPECT(worker.get());

    std::set<std::string> remaining;
    for (int i = 0; i < Producers * PerProducer; ++i)
        remaining.insert(Message(i));
    std::vector<FLogEntry> entries;
    log.CopyRecentEntries(cursor, entries);
    for (const auto& entry : entries)
    {
        EXPECT(entry.Sequence > cursor && entry.Category == "Threads");
        EXPECT(remaining.erase(entry.Message) == 1);
        cursor = entry.Sequence;
    }
    EXPECT(remaining.empty());
    return true;
}

bool Exercise(FModuleManager& manager, const fs::path& plugins, ILog& reserved)
{
    static_assert(Plugins.size() == 1);
    EXPECT(!GetLog());
    MAHO_LOG_INFO("Absent", "Log is optional");
    auto& registry = GetServiceRegistry();
    EXPECT(registry.Register<ILog>(&reserved));
    const auto conflict = manager.InstallBatch(Plugins, plugins);
    auto previous = GetLog();
    const bool retained = previous && &*previous == &reserved;
    previous.Reset();
    EXPECT(registry.Unregister<ILog>(&reserved));
    EXPECT(conflict.Status == EStatus::Failed && !manager.InstalledCount() && retained);

#if MAHO_WITH_LOGGING
    // Start just below the limit. The first accepted line must roll the file.
    constexpr auto InitialSize = 5u * 1024u * 1024u - 1;
    fs::create_directories(File.parent_path());
    std::ofstream(File, std::ios::binary) << "current";
    fs::resize_file(File, InitialSize);
    for (int i = 1; i <= 3; ++i)
        std::ofstream(File.string() + "." + std::to_string(i)) << i;
#endif

    EXPECT(manager.InstallBatch(Plugins, plugins));
    auto log = GetLog();
    EXPECT(log && log->GetLevel() == ELogLevel::Info);
    log->SetConsoleStream(ELogConsoleStreamType::None);
    EXPECT(log->GetConsoleStream() == ELogConsoleStreamType::None);
    log->SetLevel(ELogLevel::Warn);
    EXPECT(log->GetLevel() == ELogLevel::Warn);
    log->LogRaw(ELogLevel::Info, "Raw", "filtered-out");
    log->LogRaw(ELogLevel::Warn, "Raw", "accepted-raw");
    log->SetLevel(ELogLevel::Info);
#if !MAHO_WITH_LOGGING || defined(__cpp_lib_format)
    int evaluated = 0;
    MAHO_LOG_INFO("Format", "value={}", ++evaluated);
    EXPECT(evaluated == MAHO_WITH_LOGGING);
    MAHO_LOG_ERROR("Format", "error {}", 42);
#else
    MAHO_LOG_INFO("Format", "value=1");
    MAHO_LOG_ERROR("Format", "error 42");
#endif
    MAHO_LOG_WARN("Format", "warning");
    log->Flush();

    std::vector<FLogEntry> entries;
    log->CopyRecentEntries(0, entries);
    EXPECT(!entries.empty() && entries[0].Category == "Raw" && entries[0].Message == "accepted-raw");
    EXPECT(entries[0].Level == ELogLevel::Warn && !entries[0].Timestamp.empty());
#if MAHO_WITH_LOGGING
    EXPECT(entries.size() == 4);
    EXPECT(entries[1].Level == ELogLevel::Info && entries[1].Message == "value=1");
    EXPECT(entries[2].Level == ELogLevel::Error && entries[2].Message == "error 42");
    EXPECT(entries[3].Level == ELogLevel::Warn && entries[3].Message == "warning");
    EXPECT(fs::file_size("Saved/Logs/Maho.log.1") == InitialSize);
    EXPECT(Read("Saved/Logs/Maho.log.2") == "1" && Read("Saved/Logs/Maho.log.3") == "2");
    EXPECT(!fs::exists("Saved/Logs/Maho.log.4"));
    const auto flushed = Read(File);
    EXPECT(flushed.find("accepted-raw") != std::string::npos && flushed.find("warning") != std::string::npos);
    EXPECT(flushed.find("filtered-out") == std::string::npos);
#else
    EXPECT(entries.size() == 1 && !fs::exists(File));
#endif
    const auto last = entries.back().Sequence;
    log->CopyRecentEntries(last, entries);
    EXPECT(entries.empty());
    SetErrorSink(ForwardCoreErrorToLog);
    ReportError("expected Core diagnostic");
    SetErrorSink(nullptr);
    log->CopyRecentEntries(last, entries);
    EXPECT(entries.size() == 1 && entries.front().Category == "Core" &&
           entries.front().Level == ELogLevel::Error && entries.front().Message == "expected Core diagnostic");

    for (int i = 0; i <= 2048; ++i)
        log->LogRaw(ELogLevel::Info, "Ring", std::to_string(i));
    log->CopyRecentEntries(0, entries);
    EXPECT(entries.size() == 2048 && entries.front().Message == "1" && entries.back().Message == "2048");
    auto cursor = entries.back().Sequence;
    EXPECT(WriteConcurrent(*log, cursor));

    // No explicit Flush here. Stopping must drain accepted entries and close
    // submissions through both new and already-held service leases.
    log->LogRaw(ELogLevel::Info, "Exit", "accepted-before-stop");
    EXPECT(manager.BeginUninstall("Log").IsPending());
    EXPECT(!GetLog());
    log->LogRaw(ELogLevel::Error, "Exit", "rejected-after-stop");
    log->CopyRecentEntries(cursor, entries);
    EXPECT(entries.size() == 1 && entries.front().Message == "accepted-before-stop");
    log.Reset();
    EXPECT(manager.Wait() && !GetLog());
#if MAHO_WITH_LOGGING
    const auto drained = Read(File);
    EXPECT(drained.find("accepted-before-stop") != std::string::npos);
    EXPECT(drained.find("rejected-after-stop") == std::string::npos);
    for (int i = 0; i < Producers * PerProducer; ++i)
    {
        const auto message = Message(i);
        const auto at = drained.find(message);
        EXPECT(at != std::string::npos && drained.find(message, at + message.size()) == std::string::npos);
    }
#else
    EXPECT(!fs::exists(File));
#endif

    EXPECT(manager.InstallBatch(Plugins, plugins));
    log = GetLog();
    EXPECT(log);
    log->CopyRecentEntries(0, entries);
    EXPECT(entries.empty());
    log->SetConsoleStream(ELogConsoleStreamType::None);
    log->LogRaw(ELogLevel::Info, "Reload", "after-reinstall");
    log->CopyRecentEntries(0, entries);
    EXPECT(entries.size() == 1 && entries.front().Message == "after-reinstall");
    log.Reset();
    EXPECT(manager.UninstallAll() && !GetLog());
#if MAHO_WITH_LOGGING
    EXPECT(Read(File).find("after-reinstall") != std::string::npos);
#else
    EXPECT(!fs::exists(File));
#endif
    return true;
}
} // namespace

int main()
{
    using namespace Maho;
    const auto plugins = fs::current_path();
    const auto scratch = plugins /
        ("MahoLogTests-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    if (!fs::create_directory(scratch))
        return 1;
    fs::current_path(scratch);
    FReservedLog reserved;
    FModuleManager manager;
    bool passed = false;
    try { passed = Exercise(manager, plugins, reserved); }
    catch (...) { std::fprintf(stderr, "Unexpected exception in Log contract test\n"); }
    // On a failed assertion Exercise has already released all local leases.
    if (manager.GetOperationStatus() == EStatus::Pending && !manager.Wait())
        passed = false;
    if (manager.GetOperationStatus() == EStatus::Blocked || !manager.UninstallAll())
    {
        std::fprintf(stderr, "Unable to safely unload Log\n");
        std::_Exit(EXIT_FAILURE);
    }
    fs::current_path(plugins);
    fs::remove_all(scratch);
    return passed ? 0 : 1;
}
