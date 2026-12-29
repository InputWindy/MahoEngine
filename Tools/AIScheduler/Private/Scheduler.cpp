#include "Scheduler.h"
#include "Process.h"
#include <Runtime/Async/TaskSystem.h>
#include <algorithm>
#include <charconv>
#include <fstream>
#include <iostream>
#include <set>
#include <sstream>
#include <stdexcept>
#include <thread>

namespace Maho::AIScheduler
{
namespace
{
namespace fs = std::filesystem;
using namespace std::chrono_literals;

// Checkpoints contain small documents, never entire build trees or recordings.
constexpr std::uintmax_t DocumentLimit = 16 * 1024 * 1024;
std::string Read(const fs::path& path, std::uintmax_t limit = DocumentLimit)
{
    if (!fs::is_regular_file(path) || fs::is_symlink(path))
        throw std::runtime_error("Expected a regular file: " + Utf8(path));
    const auto size = fs::file_size(path);
    if (size > limit) throw std::runtime_error("Document too large: " + Utf8(path));
    std::string data(static_cast<std::size_t>(size), '\0');
    std::ifstream stream(path, std::ios::binary);
    if (!stream.read(data.data(), static_cast<std::streamsize>(size)) || stream.peek() != EOF)
        throw std::runtime_error("Cannot read a stable copy of " + Utf8(path));
    return data;
}

// Each attempt is append-only. Publish terminal state last, by same-directory rename.
void Publish(const fs::path& path, const std::string& data)
{
    const auto temp = fs::path(path).concat(".part");
    if (fs::exists(path) || fs::is_symlink(temp) || fs::is_symlink(path))
        throw std::runtime_error("Refusing to overwrite " + Utf8(path));
    std::ofstream file(temp, std::ios::binary | std::ios::trunc);
    file.exceptions(std::ios::failbit | std::ios::badbit);
    file.write(data.data(), static_cast<std::streamsize>(data.size()));
    file.close();
    fs::rename(temp, path);
}

struct FRunGuard
{
    fs::path Lock;
    explicit FRunGuard(const fs::path& root) : Lock(root / ".owner")
    {
        fs::create_directories(root);
        if (!fs::create_directory(Lock))
            throw std::runtime_error("State is in use. Check the previous owner before recovery: " + Utf8(Lock));
    }
    ~FRunGuard()
    {
        std::error_code ec;
        fs::remove(Lock, ec); // Only this owner's empty directory.
    }
};

enum class EState { Waiting, Ready, Running, Done, Review, Rejected, Failed, Interrupted, Missing };
const char* Label(EState state)
{
    switch (state)
    {
    case EState::Waiting: return "WAITING";
    case EState::Ready: return "READY";
    case EState::Running: return "RUNNING";
    case EState::Done: return "DONE";
    case EState::Review: return "REVIEW";
    case EState::Rejected: return "REJECTED";
    case EState::Failed: return "FAILED";
    case EState::Interrupted: return "INTERRUPTED";
    case EState::Missing: return "MISSING";
    }
    return "UNKNOWN";
}

struct FRecord
{
    EState State = EState::Waiting;
    fs::path Dir;
    int Attempt = 0, Failures = 0;
    std::string Message;
};
using FRecords = std::map<std::string, FRecord>;

struct FCommand
{
    fs::path Exe;
    std::vector<std::string> Args;
    std::string Snapshot;
};

void Field(std::string& out, const std::string& value)
{
    out += std::to_string(value.size()) + ":" + value;
    if (out.size() > DocumentLimit)
        throw std::runtime_error("Combined input snapshot exceeds 16 MiB. Use summary files.");
}

FCommand Prepare(const FStep& step, const FBindings& values, const FRecords& records, const fs::path& dir)
{
    FCommand cmd;
    cmd.Exe = PathOf(ExpandValue(step.Executable, values));
    if (!cmd.Exe.is_absolute() || !fs::is_regular_file(cmd.Exe))
        throw std::runtime_error("Expected an absolute executable: " + Utf8(cmd.Exe));
    auto& snapshot = cmd.Snapshot;
    Field(snapshot, "maho-flow-1");
    Field(snapshot, step.Kind);
    Field(snapshot, step.Review ? "review" : "direct");
    Field(snapshot, Utf8(cmd.Exe));
    Field(snapshot, std::to_string(fs::file_size(cmd.Exe)));
    Field(snapshot, std::to_string(fs::last_write_time(cmd.Exe).time_since_epoch().count()));
    Field(snapshot, std::to_string(step.Timeout));
    FBindings args = values;
    args["work"] = Utf8(dir / "work");
    args["out"] = Utf8(dir / "work" / "output");
    for (const auto& id : step.Needs)
    {
        const auto& need = records.at(id);
        const auto result = need.Dir / "result";
        auto contents = Read(result);
        if (contents != Read(need.Dir / "work" / "output"))
            throw std::runtime_error("Dependency changed: " + id);
        Field(snapshot, "depends");
        Field(snapshot, id);
        Field(snapshot, Utf8(result));
        Field(snapshot, contents);
        args["result:" + id] = Utf8(result);
        args["text:" + id] = std::move(contents);
    }
    for (const auto& input : step.Inputs)
    {
        const auto path = PathOf(ExpandValue(input, values));
        if (!path.is_absolute()) throw std::runtime_error("Input must be absolute: " + Utf8(path));
        Field(snapshot, "input");
        Field(snapshot, Utf8(path));
        Field(snapshot, Read(path));
    }
    for (const auto& arg : step.Args)
    {
        auto s = ExpandValue(arg, args);
        if (s.find('\0') != std::string::npos) throw std::runtime_error("Null byte in argument");
        Field(snapshot, "arg");
        Field(snapshot, s);
        cmd.Args.push_back(std::move(s));
    }
    return cmd;
}

int Latest(const fs::path& parent)
{
    int latest = 0;
    if (fs::is_symlink(parent)) throw std::runtime_error("Linked step directory");
    if (!fs::exists(parent)) return latest;
    for (const auto& item : fs::directory_iterator(parent))
    {
        const auto name = Utf8(item.path().filename());
        int n = 0;
        const auto [end, ec] = std::from_chars(name.data(), name.data() + name.size(), n);
        if (ec != std::errc() || end != name.data() + name.size() || n < 1 ||
            !item.is_directory() || item.is_symlink() || n > 100000000)
            throw std::runtime_error("Unexpected attempt directory: " + name);
        latest = std::max(latest, n);
    }
    return latest;
}

// Only expose bounded text to a viewer. The actual dependency and review
// checks always use the entire document, including the tail past this limit.
std::string Preview(const std::string& document)
{
    if (document.find('\0') != std::string::npos) return "[binary document]";
    std::size_t end = 64 * 1024;
    if (document.size() <= end) return document;
    while (end && (static_cast<unsigned char>(document[end]) & 0xc0) == 0x80) --end;
    return document.substr(0, end) + "\n[preview truncated]";
}

// Read current state in dependency order. Cached failures are not fresh retries.
FRecord Inspect(const FStep& step, const FOptions& opts, const FRecords& records,
                const fs::path& root, FStepView* view)
{
    FRecord r;
    for (const auto& key : step.Needs)
        if (records.at(key).State != EState::Done)
        {
            r.Message = "needs " + key;
            return r;
        }
    const auto parent = root / step.Id;
    r.Attempt = Latest(parent);
    r.Dir = parent / std::to_string(r.Attempt);
    r.State = EState::Ready;
    const auto& d = r.Dir;
    if (r.Attempt && !fs::exists(d / "state"))
    {
        r.State = fs::exists(d / "retry") ? EState::Ready : EState::Interrupted;
        return r;
    }
    if (step.Kind == "agent" && !opts.EnableAI && !r.Attempt) return r;
    const auto cmd = Prepare(step, opts.Bindings, records, d);
    if (!r.Attempt || fs::exists(d / "retry")) return r;
    if (Read(d / "inputs") != cmd.Snapshot)
    {
        r.Message = "inputs changed";
        return r;
    }
    const auto state = Read(d / "state");
    if (state == "failed")
    {
        r.Failures = std::stoi(Read(d / "failures"));
        r.State = r.Failures >= step.Attempts ? EState::Failed : EState::Ready;
        r.Message = Read(d / "diagnostic");
        return r;
    }
    if (state != "done") throw std::runtime_error("Unknown checkpoint state");
    const auto output = d / "work" / "output";
    const auto result = fs::exists(d / "result") && fs::exists(output) ? Read(d / "result") : std::string{};
    if (result.empty() || result != Read(output))
    {
        r.Message = "output missing or changed";
        return r;
    }
    if (step.Kind == "check" && fs::exists(d / "work" / "required-paths"))
    {
        std::istringstream paths(Read(d / "work" / "required-paths"));
        for (std::string path; std::getline(paths, path);)
        {
            if (path.ends_with('\r')) path.pop_back();
            if (!path.empty() && (!PathOf(path).is_absolute() || !fs::exists(PathOf(path))))
            {
                r.Message = "missing referenced path: " + path;
                return r;
            }
        }
    }
    r.State = EState::Done;
    if (step.Review)
    {
        r.State = EState::Review;
        if (fs::exists(d / "decision"))
        {
            const auto decision = Read(d / "decision");
            if (decision.starts_with("approve\n")) r.State = EState::Done;
            else if (decision.starts_with("reject\n")) r.State = EState::Rejected;
            else throw std::runtime_error("Invalid decision");
            if (view) view->Decision = Preview(decision);
        }
    }
    if (view)
    {
        view->Result = d / "result";
        view->Output = Preview(result);
        view->CompleteText = view->Output == result;
    }
    return r;
}

FRecord Current(const FStep& step, const FOptions& opts, const FRecords& records,
                const fs::path& root, bool occupied, FStepView* view = nullptr)
{
    FRecord r;
    try
    {
        r = Inspect(step, opts, records, root, view);
        if (occupied && r.State == EState::Interrupted) r.State = EState::Running;
    }
    catch (const std::exception& e)
    {
        r.State = EState::Missing;
        r.Message = e.what();
    }
    return r;
}

struct FRun
{
    const FStep* Step;
    fs::path Dir;
    FCommand Command;
    int Failures;
    int Code = -1;
    std::string Error;

    void Execute() noexcept
    {
        try
        {
            FWorkerProcess worker;
            if (!worker.Start(Command.Exe, Command.Args, std::chrono::seconds(Step->Timeout), Error)) return;
            for (;;)
            {
                if (auto code = worker.Poll(Error))
                {
                    Code = *code;
                    return;
                }
                std::this_thread::sleep_for(20ms);
            }
        }
        catch (const std::exception& e) { Error = e.what(); }
        catch (...) { Error = "Unhandled process exception"; }
    }
};

void ExecuteBatch(FTaskSystem& tasks, std::vector<FRun>& batch, std::uint64_t frame)
{
    (void)tasks.Advance(frame);
    try
    {
        for (auto& run : batch)
        {
            const auto handle = tasks.AddTask(run.Step->Id, [&run](FTaskBuilder& builder) {
                auto job = builder.Write(run);
                return [job] { job->Execute(); };
            });
            if (!handle.IsValid()) throw std::runtime_error("Worker submission refused");
        }
    }
    catch (...)
    {
        tasks.Wait();
        throw;
    }
    tasks.Wait();
}

void Finish(FRun& run, const FOptions& opts, const FRecords& records)
{
    const auto& dir = run.Dir;
    const auto& id = run.Step->Id;
    if (run.Code == 0)
    {
        try
        {
            const auto result = Read(dir / "work" / "output");
            if (result.empty()) throw std::runtime_error("Worker produced an empty output");
            if (Prepare(*run.Step, opts.Bindings, records, dir).Snapshot != run.Command.Snapshot)
                throw std::runtime_error("Inputs changed while running");
            Publish(dir / "result", result);
        }
        catch (const std::exception& e) { run.Error = e.what(); }
    }
    if (run.Code != 0 || !run.Error.empty())
    {
        std::string diagnostic = "exit=" + std::to_string(run.Code) + " " + run.Error;
        const auto detail = dir / "work" / "diagnostic";
        if (fs::is_regular_file(detail) && !fs::is_symlink(detail) && fs::file_size(detail) <= 65536)
            diagnostic += Read(detail);
        Publish(dir / "diagnostic", diagnostic);
        Publish(dir / "failures", std::to_string(run.Failures + 1));
        Publish(dir / "state", "failed");
        std::cerr << "FAIL " << id << " " << diagnostic << '\n';
    }
    else
    {
        Publish(dir / "state", "done");
        std::cout << (run.Step->Review ? "REVIEW " : "DONE ") << id << " " << Utf8(dir / "result") << '\n';
    }
}

void Decide(const FOptions& opts, const FRecord& r)
{
    if (r.Attempt != opts.Attempt)
        throw std::runtime_error("Attempt is not current or prerequisites are invalid");
    if (opts.Command == "rerun")
    {
        if (r.State != EState::Done) throw std::runtime_error("Rerun requires a completed step");
        Publish(r.Dir / "retry", opts.Note);
    }
    else if (opts.Command == "retry")
    {
        if (r.State != EState::Failed && r.State != EState::Rejected && r.State != EState::Interrupted)
            throw std::runtime_error("Retry needs a failed, interrupted or rejected step");
        Publish(r.Dir / "retry", opts.Note);
    }
    else
    {
        if (r.State != EState::Review)
            throw std::runtime_error("A current, pending review is required");
        Publish(r.Dir / "decision", opts.Command + "\n" + opts.Reviewer + "\n" + opts.Note + "\n");
    }
    std::cout << opts.Command << " " << opts.Step << " attempt=" << opts.Attempt << '\n';
}

void Restrict(FPlan& plan, const std::string& target)
{
    if (target.empty()) return;
    std::set<std::string> selected{target};
    for (auto it = plan.Steps.rbegin(); it != plan.Steps.rend(); ++it)
        if (selected.contains(it->Id)) selected.insert(it->Needs.begin(), it->Needs.end());
    std::erase_if(plan.Steps, [&](const FStep& step) { return !selected.contains(step.Id); });
    if (plan.Steps.empty()) throw std::runtime_error("Unknown step: " + target);
}

void PrintRecord(const FStep& step, const FRecord& r)
{
    std::cout << Label(r.State) << " " << step.Id << " attempt=" << r.Attempt;
    if (!r.Message.empty()) std::cout << " " << r.Message;
    if (r.State == EState::Done || r.State == EState::Review)
        std::cout << " " << Utf8(r.Dir / "result");
    std::cout << '\n';
}
} // namespace

FPlanView InspectPlan(const FOptions& opts)
{
    auto plan = ParsePlan(opts.Flow);
    Restrict(plan, opts.Until);
    const auto root = opts.State / plan.Id;
    if (fs::is_symlink(root)) throw std::runtime_error("Linked pipeline state directory");
    FPlanView snapshot;
    snapshot.Id = plan.Id;
    snapshot.Occupied = fs::exists(root / ".owner");
    snapshot.Steps.reserve(plan.Steps.size());
    FRecords records;
    for (const auto& step : plan.Steps)
    {
        auto& view = snapshot.Steps.emplace_back();
        view.Id = step.Id;
        view.Kind = step.Kind;
        auto r = Current(step, opts, records, root, snapshot.Occupied, &view);
        view.State = Label(r.State);
        view.Attempt = r.Attempt;
        view.Failures = r.Failures;
        view.Message = Preview(r.Message);
        records.emplace(step.Id, std::move(r));
    }
    return snapshot;
}

int ExecutePlan(const FOptions& opts, FTaskSystem& tasks)
{
    auto plan = ParsePlan(opts.Flow);
    Restrict(plan, opts.Until);
    std::cout << "PIPELINE " << plan.Id << '\n';
    if (opts.Command == "plan")
    {
        for (const auto& step : plan.Steps)
        {
            std::cout << step.Kind << " " << step.Id << " timeout=" << step.Timeout
                      << " attempts=" << step.Attempts << (step.Review ? " review" : "");
            for (const auto& key : step.Needs) std::cout << " needs:" << key;
            for (const auto& key : step.Resources) std::cout << " resource:" << key;
            std::cout << '\n';
        }
        return 0;
    }
    const auto root = opts.State / plan.Id;
    if (fs::is_symlink(root)) throw std::runtime_error("Linked pipeline state directory");
    std::optional<FRunGuard> guard;
    if (opts.Command != "status" && fs::exists(root / ".retired"))
        throw std::runtime_error("This flow has migrated to the task pool. Use pool status or the project runner.");
    if (opts.Command != "status") guard.emplace(root);
    const bool occupied = !guard && fs::exists(root / ".owner");
    if (occupied) std::cout << "BUSY or interrupted; verify the owner before recovery\n";
    int aiLeft = opts.EnableAI ? opts.MaxAgentCalls : 0;
    std::uint64_t frame = 0;
    std::set<std::string> reported;
    std::map<std::string, int> launches;
    for (;;)
    {
        FRecords records;
        std::vector<const FStep*> ready;
        bool failed = false, complete = true;
        for (const auto& step : plan.Steps)
        {
            auto& r = records[step.Id];
            r = Current(step, opts, records, root, occupied);
            if (r.State == EState::Done)
            {
                if (opts.Command == "run" && reported.insert(step.Id).second)
                    std::cout << "REUSE " << step.Id << " " << Utf8(r.Dir / "result") << '\n';
            }
            else complete = false;
            if (r.State == EState::Ready)
            {
                if (step.Kind == "agent" && !aiLeft) r.Message = "AI disabled or invocation budget reached";
                else if (launches[step.Id] >= step.Attempts)
                {
                    r.State = EState::Failed;
                    r.Message = "Input or output changed during this invocation; recheck before resuming";
                }
                else ready.push_back(&step);
            }
            if (r.State == EState::Failed || r.State == EState::Rejected ||
                r.State == EState::Missing || r.State == EState::Interrupted)
                failed = true;
            if (opts.Command == "status") PrintRecord(step, r);
        }
        if (opts.Command == "status") return 0;
        if (opts.Command != "run")
        {
            Decide(opts, records.at(opts.Step));
            return 0;
        }
        // Recheck under the write lease before *every* batch. If upstream
        // inputs changed, never rebuild and send a new, unpreviewed result.
        if (!opts.RequireDone.empty())
        {
            const auto required = records.find(opts.RequireDone);
            if (required == records.end() || required->second.State != EState::Done ||
                required->second.Attempt != opts.Attempt)
                throw std::runtime_error("Required completed attempt is no longer current: " +
                                         opts.RequireDone + " #" + std::to_string(opts.Attempt));
        }
        if (ready.empty())
        {
            for (const auto& step : plan.Steps)
                if (records.at(step.Id).State != EState::Done) PrintRecord(step, records.at(step.Id));
            return failed ? 1 : (complete ? 0 : 2);
        }
        std::stable_sort(ready.begin(), ready.end(), [](auto a, auto b) { return a->Priority > b->Priority; });
        std::set<std::string> held;
        std::vector<FRun> batch;
        for (const auto* step : ready)
        {
            if (static_cast<int>(batch.size()) == opts.Jobs) break;
            if (step->Kind == "agent" && aiLeft == 0) continue;
            if (std::any_of(step->Resources.begin(), step->Resources.end(),
                            [&](const auto& key) { return held.contains(key); })) continue;
            const auto& r = records.at(step->Id);
            const auto dir = root / step->Id / std::to_string(r.Attempt + 1);
            auto cmd = Prepare(*step, opts.Bindings, records, dir);
            batch.push_back(FRun{step, dir, std::move(cmd), r.Failures, -1, {}});
            held.insert(step->Resources.begin(), step->Resources.end());
            reported.insert(step->Id);
            ++launches[step->Id];
            if (step->Kind == "agent") --aiLeft;
        }
        for (const auto& run : batch)
        {
            if (!fs::create_directories(run.Dir / "work")) throw std::runtime_error("Attempt already exists");
            Publish(run.Dir / "inputs", run.Command.Snapshot);
            std::cout << "START " << run.Step->Id << " attempt=" << records.at(run.Step->Id).Attempt + 1
                      << std::endl;
        }
        ExecuteBatch(tasks, batch, ++frame);
        for (auto& run : batch) Finish(run, opts, records);
    }
}
} // namespace Maho::AIScheduler
