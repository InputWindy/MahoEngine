#include <Core/Diagnostics/Assertion.h>
#include <EntryPoint.h>
#include <Log/ILog.h>
#include <Runtime/Async/Async.h>

#include <cstdio>
#include <fstream>
#include <iterator>
#include <string>
#include <string_view>
#include <vector>

namespace
{
using namespace Maho;

class FEngineAsyncTest final : public FEngineBase
{
    // This lease is released by member destruction, even if OnStartup fails.
    TServiceLease<ILog> Log;
    bool FailStartup = false;

    bool OnParseCommandLine(int argc, const char* const* argv) override
    {
        FailStartup = argc == 2 && std::string_view(argv[1]) == "project-failure";
        return true;
    }

    bool OnStartup() override
    {
        std::puts("start");
        Log = GetLog();
        MAHO_VERIFY(Log);
        std::vector<FLogEntry> entries;
        Log->CopyRecentEntries(0, entries);
        MAHO_VERIFY(entries.size() == 1 && entries.front().Message == "plugin-start");
        return !FailStartup;
    }

    int OnRun() override
    {
        std::puts("run");
        auto& tasks = TaskSystem();
        tasks.Advance(1);
        const auto task = tasks.AddTask("WriteProjectLog", [this](FTaskBuilder&) {
            return [this] { Log->LogRaw(ELogLevel::Info, "Async", "project-run"); };
        });
        MAHO_VERIFY(task.IsValid());
        tasks.Wait(task);
        Log->Flush();
#if MAHO_WITH_LOGGING
        // Verify the live stream, before shutdown has a chance to flush it.
        std::ifstream file("Saved/Logs/Maho.log", std::ios::binary);
        const std::string output{std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
        MAHO_VERIFY(output.find("project-run") != std::string::npos);
#endif
        return 0;
    }

    void OnShutdown() override { std::puts("end"); }
};
} // namespace

MAHO_IMPLEMENT_ENGINE(FEngineAsyncTest)
