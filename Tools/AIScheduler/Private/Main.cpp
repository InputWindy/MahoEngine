#include "Scheduler.h"
#include "Pool.h"
#include <EntryPoint.h>
#include <charconv>
#include <fstream>
#include <iostream>
#include <set>
#include <stdexcept>

namespace Maho::AIScheduler
{
namespace
{
constexpr auto Usage = R"(MahoAIScheduler <command> <file.flow> [options]
  pool --help                   persistent task pool and supervised scheduling
  plan                          validate and print dependencies, no workers
  run                           schedule eligible steps until idle
  status                        inspect the current attempts, no writes
  approve|reject                resolve a manual review
  retry                         reopen an interrupted, rejected or failed attempt
  rerun                         invalidate one completed step and its dependents
Options:
  --state DIR                   state root (required except for plan)
  --bind KEY=value              input binding, repeatable, uppercase names
  --vars FILE                   UTF-8 KEY=value file, one per line
  --until ID                    only select this step and its prerequisites
  --require-done ID --attempt N run only while this completed attempt stays current
  --jobs N                      maximum parallel workers (1..16, default 1)
  --enable-ai                   allow agent steps for this invocation
  --max-agent-calls N           per-run hard limit on agent starts (default 4)
  --step ID --attempt N --note TEXT [--reviewer NAME]   decision details
Exit: 0 success, 2 waiting for a decision or AI, 1 failure.
)";

int Number(std::string_view text, int maximum)
{
    int value = 0;
    const auto [ptr, ec] = std::from_chars(text.data(), text.data() + text.size(), value);
    if (ec != std::errc() || ptr != text.data() + text.size() || value < 1 || value > maximum)
        throw std::runtime_error("Invalid positive number: " + std::string(text));
    return value;
}

void AddBinding(FBindings& bindings, const std::string& value)
{
    const auto pos = value.find('=');
    const auto name = value.substr(0, pos);
    if (pos == std::string::npos || pos + 1 == value.size() || name.empty() ||
        value.find_first_of("\r\n\0", 0, 3) != std::string::npos ||
        name.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZ_0123456789") != std::string::npos ||
        !bindings.emplace(name, value.substr(pos + 1)).second)
        throw std::runtime_error("Expected a unique UPPER_NAME=value binding");
}

void LoadBindings(FBindings& bindings, const std::string& file)
{
    std::ifstream input(PathOf(file), std::ios::binary);
    if (!input) throw std::runtime_error("Cannot open bindings file: " + file);
    for (std::string row; std::getline(input, row);)
    {
        if (row.starts_with("\xef\xbb\xbf")) row.erase(0, 3);
        if (row.ends_with('\r')) row.pop_back();
        if (row.empty() || row.starts_with('#')) continue;
        AddBinding(bindings, row);
    }
    if (input.bad()) throw std::runtime_error("Error reading bindings file");
}

FOptions Parse(int argc, const char* const* argv)
{
    if (argc < 3) throw std::runtime_error("Expected a command and a pipeline path.");
    FOptions options;
    options.Command = argv[1];
    options.Flow = std::filesystem::canonical(PathOf(argv[2]));
    const auto& cmd = options.Command;
    const bool review = cmd == "approve" || cmd == "reject";
    const bool decision = review || cmd == "retry" || cmd == "rerun";
    if (!decision && cmd != "run" && cmd != "plan" && cmd != "status")
        throw std::runtime_error("Unknown command: " + cmd);
    std::set<std::string> seen;
    for (int i = 3; i < argc; ++i)
    {
        const std::string key(argv[i]);
        if (key != "--bind" && !seen.insert(key).second) throw std::runtime_error("Duplicate " + key);
        if (key == "--enable-ai" && cmd == "run") { options.EnableAI = true; continue; }
        if (++i == argc) throw std::runtime_error("Missing value for " + key);
        const std::string value(argv[i]);
        if (value.empty() || value.find_first_of("\r\n") != std::string::npos)
            throw std::runtime_error("Invalid value for " + key);
        if (key == "--state") options.State = std::filesystem::absolute(PathOf(value)).lexically_normal();
        else if (key == "--bind") AddBinding(options.Bindings, value);
        else if (key == "--vars") LoadBindings(options.Bindings, value);
        else if (key == "--jobs" && cmd == "run") options.Jobs = Number(value, 16);
        else if (key == "--max-agent-calls" && cmd == "run") options.MaxAgentCalls = Number(value, 1000);
        else if (key == "--until" && !decision) options.Until = value;
        else if (key == "--step" && decision) options.Step = value;
        else if (key == "--require-done" && cmd == "run") options.RequireDone = value;
        else if (key == "--attempt" && (decision || cmd == "run")) options.Attempt = Number(value, 100000000);
        else if (key == "--reviewer" && review) options.Reviewer = value;
        else if (key == "--note" && decision) options.Note = value;
        else throw std::runtime_error("Unexpected argument: " + key);
    }
    if (cmd != "plan" && options.State.empty()) throw std::runtime_error("Supply --state DIR");
    if (cmd == "run" && options.RequireDone.empty() != (options.Attempt == 0))
        throw std::runtime_error("Supply --require-done ID and --attempt N together");
    if (decision && (options.Step.empty() || options.Attempt == 0 ||
                     options.Note.find_first_not_of(" \t") == std::string::npos ||
                     (review && options.Reviewer.find_first_not_of(" \t") == std::string::npos)))
        throw std::runtime_error("Supply --step, --attempt, --note, and --reviewer for reviews");
    if (decision) options.Until = options.Step;
    options.Bindings["here"] = Utf8(options.Flow.parent_path());
    return options;
}

class FSchedulerApp final : public FEngineBase
{
    FOptions Options;
    bool IsPool = false;
    std::vector<std::string> PoolArgs;
    int ParseCode = 0;
    bool OnParseCommandLine(int argc, const char* const* argv) override
    {
        if (argc == 1 || std::string_view(argv[1]) == "--help") std::cout << Usage;
        else if (std::string_view(argv[1]) == "pool")
        {
            IsPool = true;
            PoolArgs.assign(argv + 2, argv + argc);
            if (!PoolArgs.empty() && (PoolArgs.front() == "run" || PoolArgs.front() == "watch"))
            {
                Options.Jobs = 16;
                for (std::size_t i = 1; i + 1 < PoolArgs.size(); ++i)
                    if (PoolArgs[i] == "--jobs")
                    {
                        try { Options.Jobs = Number(PoolArgs[i + 1], 16); }
                        catch (const std::exception& e) { std::cerr << e.what() << '\n'; ParseCode = 1; }
                    }
            }
        }
        else
        {
            try { Options = Parse(argc, argv); }
            catch (const std::exception& e) { std::cerr << e.what() << '\n'; ParseCode = 1; }
        }
        return true;
    }
    unsigned GetWorkerCount() const noexcept override { return static_cast<unsigned>(Options.Jobs); }
    bool OnStartup() override { return true; }
    int OnRun() override
    {
        if (ParseCode || (!IsPool && Options.Command.empty())) return ParseCode;
        try { return IsPool ? Pool::RunPool(PoolArgs, TaskSystem()) : ExecutePlan(Options, TaskSystem()); }
        catch (const std::exception& e) { std::cerr << "ERROR " << e.what() << '\n'; return 1; }
    }
    void OnShutdown() override {}
};
} // namespace
} // namespace Maho::AIScheduler

MAHO_IMPLEMENT_ENGINE(Maho::AIScheduler::FSchedulerApp)
