#include "PoolModel.h"
#include "Process.h"

#include <algorithm>
#include <chrono>
#include <fstream>
#include <iostream>
#include <sstream>
#include <thread>

namespace Maho::AIScheduler::Pool
{
namespace
{
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;
using std::to_string;
constexpr auto Help = R"(MahoAIScheduler pool <command> --state DIR [--python ABSOLUTE_PYTHON]
  sync      --catalog FILE --policy FILE [--vars FILE]   merge trusted input; no workers
  status | history --task ID | publish                   counters / audit / rebuild board
  plan | run | watch [--jobs N] [--rounds N] [--seconds N] [--idle-seconds N]
                     [--enable-ai --max-agent-calls N]    model calls default to zero
  pause | resume                                         drain batch / allow scheduling
  retry | rerun --task ID --attempt N --note TEXT         invalidate and re-open
  approve | reject --task ID --attempt N --note TEXT --reviewer NAME
  recover --owner TOKEN --note TEXT                      only after checking workers stopped
One writer per state root. Run starts one batch by default. Watch polls boundedly.
Exit: 0 complete/success, 2 work remains or needs intervention, 1 invalid request or error.
)";

struct FArgs
{
    std::string Command;
    FStrings Values;
    std::string Get(const std::string &key, std::string fallback = "") const
    {
        auto it = Values.find(key);
        return it == Values.end() ? fallback : it->second;
    }
    std::string Need(const std::string &key) const
    {
        auto v = Get(key);
        Require(!v.empty(), "Missing --" + key);
        return v;
    }
    explicit FArgs(const FRow &args)
    {
        Command = args.front();
        FIds allowed{"state", "python"};
        if (Command == "sync")
            allowed.insert({"catalog", "policy", "vars"});
        else if (Command == "run" || Command == "watch" || Command == "plan")
            allowed.insert({"jobs", "rounds", "seconds", "idle-seconds", "max-agent-calls", "enable-ai"});
        else if (Command == "recover")
            allowed.insert({"owner", "note"});
        else if (Command == "history")
            allowed.insert("task");
        else if (Command == "approve" || Command == "reject" || Command == "retry" || Command == "rerun")
            allowed.insert({"task", "attempt", "note", "reviewer"});
        else
            Require(Command == "status" || Command == "publish" || Command == "pause" || Command == "resume",
                    "Unknown pool command");
        for (std::size_t i = 1; i < args.size(); ++i)
        {
            auto arg = args[i];
            Require(arg.starts_with("--") && allowed.contains(arg.substr(2)), "Unexpected argument: " + arg);
            auto key = arg.substr(2);
            if (key != "enable-ai")
                Require(++i < args.size() && !args[i].empty() && !args[i].starts_with("--"), "Missing " + arg);
            Require(Values.emplace(key, args[i]).second, "Repeated " + arg);
        }
        Require(Values.contains("enable-ai") == Values.contains("max-agent-calls"),
                "Model calls require both --enable-ai and --max-agent-calls");
    }
};

struct FSnapshotChanged : std::runtime_error
{
    using std::runtime_error::runtime_error;
};

// The helper is a synchronous persistence codec using Python's standard
// sqlite3. No open SQLite transaction or application lock is held across jobs.
class FStore
{
    fs::path Python, Staging;
    const fs::path Script = PathOf(MAHO_POOL_STORE);
    static void PrintFile(const fs::path &path)
    {
        std::ifstream file(path, std::ios::binary);
        if (file) std::cout << file.rdbuf();
    }

  public:
    fs::path Root;
    explicit FStore(const FArgs &args)
    {
        Python = PathOf(args.Get("python", MAHO_POOL_PYTHON));
        Require(Python.is_absolute() && fs::is_regular_file(Python),
                "Pool requires --python <absolute Python 3.11+>");
        Require(fs::is_regular_file(Script), "Cannot locate " + Utf8(Script));
        auto base = fs::absolute(PathOf(args.Need("state"))) / "pool";
        if (args.Command == "sync") fs::create_directories(base);
        Require(fs::is_directory(base) && !fs::is_symlink(base), "Run pool sync first");
        Root = fs::canonical(base);
        auto stamp = to_string(Clock::now().time_since_epoch().count());
        for (int n = 0; n < 100; ++n)
        {
            Staging = Root / (".session-" + stamp + "-" + to_string(n));
            if (fs::create_directory(Staging)) return;
        }
        throw std::runtime_error("Cannot reserve a private exchange directory");
    }
    ~FStore()
    {
        std::error_code ec;
        for (auto file : {"in", "out", "receipts"})
            fs::remove(Staging / file, ec);
        fs::remove(Staging, ec);
    }
    fs::path Call(const std::string &action, FRow options = {})
    {
        auto out = Staging / "out";
        fs::remove(out);
        FRow args{"-X", "utf8", "-B", Utf8(Script), action, Utf8(Root), Utf8(out)};
        args.insert(args.end(), options.begin(), options.end());
        FWorkerProcess process;
        std::string error;
        if (!process.Start(Python, args, 60s, error)) throw std::runtime_error(error);
        for (;;)
        {
            auto code = process.Poll(error);
            if (!code)
            {
                std::this_thread::sleep_for(5ms);
                continue;
            }
            if (*code != 0)
            {
                PrintFile(out);
                if (action == "commit" && *code == 3) throw FSnapshotChanged("Inputs changed before commit");
                throw std::runtime_error("Store " + action + " failed: " + to_string(*code) + " " + error);
            }
            return out;
        }
    }
    void Capture(FPool &p, const std::vector<FExecution> &jobs, const std::vector<FOutcome> &outcomes)
    {
        std::ofstream out(Staging / "receipts", std::ios::binary | std::ios::trunc);
        out.exceptions(std::ios::badbit | std::ios::failbit);
        for (std::size_t i = 0; i < jobs.size(); ++i)
        {
            const auto &r = outcomes.at(i);
            if (r.State == "FAILED") continue;
            FRow row{"receipt", jobs[i].Id};
            for (const auto *value : {&jobs[i].Context, &r.Artifact, &r.Verdict, &r.Regression})
            {
                row.push_back(to_string(value->size()));
                out << *value;
            }
            p.Pending.push_back(std::move(row));
        }
        out.close();
    }
    void Report(const FArgs &args)
    {
        PrintFile(Call(args.Command, args.Command == "history" ? FRow{args.Need("task")} : FRow{}));
    }
    void Save(FPool &pool)
    {
        auto file = Staging / "in";
        std::ofstream f(file, std::ios::binary | std::ios::trunc);
        f.exceptions(std::ios::badbit | std::ios::failbit);
        f << pool.Serialize();
        f.close();
        auto warning = Call("commit", {Utf8(file)});
        if (fs::exists(warning)) PrintFile(warning);
        pool.Pending.clear();
        pool.Meta["generation"] = to_string(pool.Get("generation") + 1);
    }
    bool Pausing() const { return fs::exists(Root / "pause.request"); }
    void Checkpoint(FPool &pool, std::string mode, std::string why)
    {
        pool.Meta["mode"] = mode;
        pool.Meta["reason"] = why;
        pool.Log("", "checkpoint", mode + " / " + why);
        Save(pool);
    }
};

void RequireFree(const FPool &p)
{
    auto owner = p.Meta.at("owner");
    Require(owner.empty(), "Pool leased by " + owner + ". Check status before attempting recovery.");
}

std::string Mode(const FPool &p)
{
    if (std::all_of(p.Tasks.begin(), p.Tasks.end(), [](const auto &pair) {
            return pair.second.State == "ACCEPTED" || pair.second.State == "ARCHIVED";
        }))
        return "COMPLETE";
    std::string why;
    if (!p.Select(1, 1, why).empty()) return "IDLE";
    return why == "剩余预算不能覆盖就绪任务" ? "EXHAUSTED" : "WAITING";
}

void FinishBatch(FPool &p, const FRow &ids, std::vector<FOutcome> &rows)
{
    for (std::size_t i = 0; i < ids.size(); ++i)
    {
        auto result = std::move(rows.at(i));
        const auto &id = ids[i];
        auto &task = p.Tasks.at(id);
        if (result.State == "REVIEW" && p.Policy.Roles.at(task.Role).Kind == "planner")
            result = {"REWORK", "Planner proposals need a passing validation", "planner-review"};
        if (result.State == "VERIFIED" && p.Policy.Roles.at(task.Role).Kind == "planner")
        {
            // Apply the complete proposal atomically. Even a malformed final row
            // must not leave earlier children or priority changes in the plan.
            try
            {
                Require(task.Gate == "auto", "Planners require an automatic independent validation gate");
                auto scratch = p;
                Require(result.Artifact.size() <= 1u << 20, "Plan too large");
                std::istringstream input(std::move(result.Artifact));
                scratch.Propose(scratch.Tasks.at(id), ParseTable(input));
                p = std::move(scratch);
            }
            catch (const std::exception &e)
            {
                result = {"REWORK", std::string("Invalid plan: ") + e.what(), "invalid-plan"};
            }
        }
        p.Resolve(p.Tasks.at(id), std::move(result));
    }
    p.Meta["owner"] = "";
    p.Refresh();
}

int Run(const FArgs &args, FStore &store, FTaskSystem &tasks)
{
    const bool watch = args.Command == "watch", dry = args.Command == "plan";
    int rounds = Number(args.Get("rounds", watch ? "100" : "1"), 1, 1000000);
    int jobs = Number(args.Get("jobs", "16"), 1, 16);
    int calls = Number(args.Get("max-agent-calls", "0"), args.Values.contains("enable-ai") ? 1 : 0, 100000);
    auto start = Clock::now(), lastWork = start;
    auto hard = start + std::chrono::seconds(Number(args.Get("seconds", "3600"), 1, 86400));
    auto idle = std::chrono::seconds(Number(args.Get("idle-seconds", "30"), 1, 86400));
    bool waiting = false;
    while (true)
    {
        FPool p;
        p.Restore(ReadTable(store.Call("load")));
        RequireFree(p);
        Require(!p.Tasks.empty(), "No tasks. Run sync.");
        if (!p.ChangedSources.empty())
        {
            if (!dry) store.Checkpoint(p, "PAUSED", "执行器或输入文件已更改，重新同步后再恢复");
            throw std::runtime_error("Policy input changed; sync before running: " + *p.ChangedSources.begin());
        }
        if (store.Pausing() || p.Meta["mode"] == "PAUSED")
        {
            if (!dry && p.Meta["mode"] != "PAUSED") store.Checkpoint(p, "PAUSED", "已在批次边界暂停");
            std::cout << "PAUSED\n";
            return 2;
        }
        p.Refresh();
        std::string reason;
        auto ids = p.Select(std::min(jobs, p.Policy.Limit("jobs")), calls, reason);
        if (dry)
        {
            std::cout << "PLAN " << reason << '\n';
            for (auto &id : ids)
            {
                auto &t = p.Tasks.at(id);
                std::cout << id << " role=" << t.Role << " priority=" << t.Priority << " boost=" << t.Boost
                          << " cost=" << t.Cost << " resources=" << t.Resources << '\n';
            }
            return 0;
        }
        auto mode = Mode(p);
        bool timedOut = Clock::now() >= hard;
        if (ids.empty() || timedOut)
        {
            if (timedOut)
                reason = "已到运行时间上限";
            else if (mode == "COMPLETE")
                reason = "任务已全部核对";
            else if (mode == "IDLE")
                mode = "WAITING";
            if (!waiting || p.Meta["mode"] != mode || p.Meta["reason"] != reason || !p.Pending.empty())
                store.Checkpoint(p, mode, reason);
            if (mode == "COMPLETE") return 0;
            if (!watch || mode == "EXHAUSTED" || timedOut || Clock::now() - lastWork >= idle) return 2;
            waiting = true;
            std::this_thread::sleep_for(500ms);
            continue;
        }
        waiting = false;
        p.Meta["round"] = to_string(p.Get("round") + 1);
        p.Meta["owner"] = "batch-" + p.Meta.at("generation") + "-" + p.Meta.at("round");
        const auto owner = p.Meta.at("owner");
        std::vector<FExecution> batch;
        for (auto &id : ids)
        {
            auto &t = p.Tasks.at(id);
            if (p.Policy.Roles.at(t.Role).Kind != "job") --calls;
            batch.push_back(p.Prepare(store.Root, t));
        }
        // The commit atomically reserves the resources, attempts, AI calls and
        // project budget BEFORE any external code can run. A stale writer loses.
        store.Checkpoint(p, "RUNNING", "调度 " + to_string(ids.size()) + " 项任务");
        std::cout << "BATCH " << p.Meta["owner"];
        for (auto &id : ids)
            std::cout << " " << id;
        std::cout << std::endl;
        auto outcomes = ExecuteBatch(batch, tasks);
        store.Capture(p, batch, outcomes);
        FinishBatch(p, ids, outcomes);
        mode = store.Pausing() ? "PAUSED" : Mode(p);
        try
        {
            store.Checkpoint(p, mode, mode == "PAUSED" ? "已在批次边界暂停" : "已完成第 " + p.Meta["round"] + " 批");
        }
        catch (const FSnapshotChanged &)
        {
            // The batch fully drained. Roll it back to interrupted, keep the
            // evidence and debit, and do not apply stale proposals.
            p.Restore(ReadTable(store.Call("load")));
            p.Recover(owner, "验收期间证据或执行规则发生变化");
            store.Checkpoint(p, "PAUSED", "待核实变更并重新同步");
            throw;
        }
        for (auto &id : ids)
            std::cout << p.Tasks.at(id).State << " " << id << '\n';
        if (mode == "COMPLETE") return 0;
        if (!--rounds || mode == "PAUSED") return 2;
        lastWork = Clock::now();
    }
}
} // namespace

int RunPool(const std::vector<std::string> &args, FTaskSystem &tasks)
{
    if (args.empty() || args.front() == "--help")
    {
        std::cout << Help;
        return 0;
    }
    FArgs opts(args);
    FStore store(opts);
    auto &cmd = opts.Command;
    if (cmd == "status" || cmd == "history")
    {
        store.Report(opts);
        return 0;
    }
    if (cmd == "publish")
    {
        store.Call("publish");
        return 0;
    }
    if (cmd == "plan" || cmd == "run" || cmd == "watch") return Run(opts, store, tasks);
    FPool pool;
    pool.Restore(ReadTable(store.Call(cmd == "sync" ? "init" : "load")));
    if (cmd == "pause")
    {
        fs::create_directory(store.Root / "pause.request");
        if (pool.Meta["owner"].empty()) store.Checkpoint(pool, "PAUSED", "操作员暂停");
        std::cout << "Pause requested; running jobs will drain.\n";
        return 0;
    }
    if (cmd == "recover")
    {
        pool.Recover(opts.Need("owner"), opts.Need("note"));
        store.Checkpoint(pool, "PAUSED", "待核实中断任务");
        return 0;
    }
    RequireFree(pool);
    if (cmd == "sync")
    {
        auto policy = ReadTable(store.Call("policy", {opts.Need("policy"), opts.Get("vars", "-")}));
        pool.Sync(ReadTable(PathOf(opts.Need("catalog"))), policy);
    }
    else if (cmd == "resume")
    {
        Require(pool.ChangedSources.empty(), "Sync changed policy inputs before resuming");
        fs::remove(store.Root / "pause.request");
        pool.Meta["mode"] = "IDLE";
    }
    else
    {
        Require(pool.ChangedSources.empty(), "Sync changed policy inputs before a decision");
        pool.Decide(cmd, opts.Need("task"), Number(opts.Need("attempt"), 1), opts.Get("reviewer"), opts.Need("note"));
    }
    pool.Refresh();
    auto mode = store.Pausing() || pool.Meta["mode"] == "PAUSED" ? "PAUSED" : Mode(pool);
    store.Checkpoint(pool, mode, "已处理 " + cmd);
    std::cout << "POOL " << mode << " tasks=" << pool.Tasks.size() << " generation=" << pool.Meta.at("generation")
              << '\n';
    return 0;
}
} // namespace Maho::AIScheduler::Pool
