#include "PoolModel.h"
#include <algorithm>
#include <tuple>

namespace Maho::AIScheduler::Pool
{
using std::to_string;

// A planner may prioritize existing work or propose bounded children. It cannot
// install a command, change a gate, move a task to another goal or spend money.
void FPool::Propose(const FTask &parent, const FRows &rows)
{
    const auto &role = Policy.Roles.at(parent.Role);
    Require(role.Kind == "planner" && !rows.empty() && rows.size() <= 128, "Invalid planner response");
    int generated = Get("generated");
    FIds touched;
    for (const auto &r : rows)
    {
        if (r[0] == "focus" && r.size() == 4)
        {
            Require(Tasks.contains(r[1]) && r[1] != parent.Id && touched.insert(r[1]).second, "Invalid focus target");
            auto &t = Tasks.at(r[1]);
            Require(t.Goal == parent.Goal && !r[3].empty() && r[3].size() <= 2048, "Invalid focus scope");
            t.Boost = Number(r[2], 0, 100);
            Log(t.Id, "focus", parent.Id + " +" + r[2] + " " + r[3]);
        }
        else if (r[0] == "create" && r.size() == 6)
        {
            Require(Ids(r[1]).size() == 1 && role.Allowed.contains(r[2]) && !r[4].empty() && !r[5].empty(),
                    "Unapproved planner child");
            auto id = parent.Id + "." + r[1];
            Require(touched.insert(id).second, "Duplicate planner child");
            FJobDefaults defaults{"review", parent.Resources};
            if (auto it = role.JobDefaults.find(r[2]); it != role.JobDefaults.end()) defaults = it->second;
            auto child = FTask::From({"task", id, parent.Goal, r[3], to_string(parent.Priority), r[2],
                                      to_string(parent.Cost), defaults.Resources, parent.Id, r[4], r[5], "规划建议",
                                      parent.Version + "." + to_string(parent.Attempt), defaults.Gate});
            child.Parent = parent.Id;
            child.Since = Get("round");
            if (Tasks.contains(id))
            {
                auto &prev = Tasks.at(id);
                Require(prev.Parent == parent.Id && prev.State == "ARCHIVED",
                        "Planner cannot overwrite existing work");
                child.Attempt = prev.Attempt;
            }
            else
                Require(++generated <= Policy.Limit("maxNew"), "New task limit reached");
            Tasks[id] = std::move(child);
            Log(id, "created", parent.Id + " / " + r[3]);
        }
        else
            throw std::runtime_error("Unknown proposal, expected focus or create");
    }
    Meta["generated"] = to_string(generated);
    Validate();
}

FRow FPool::Select(int jobs, int calls, std::string &reason) const
{
    struct FChoice
    {
        std::string Id;
        int Score;
    };
    const int round = Get("round");
    std::map<std::string, int> unlocks;
    for (auto &[id, t] : Tasks)
        if (t.State == "BACKLOG")
            for (auto &need : Ids(t.Needs))
                ++unlocks[need];
    std::vector<FChoice> candidates;
    for (auto &[id, t] : Tasks)
    {
        if (t.State != "READY") continue;
        const int age = std::max(0, round - t.Since);
        // Waiting may eventually overtake a higher rank. Ties are stable, so a
        // dry plan and the next dispatch see the same ordering at equal inputs.
        int score = t.Priority + t.Boost + std::min(120, unlocks[id] * 12) + std::min(1500, age) * 2 -
                    std::min(60, t.Cost) - 10 * t.Failures;
        candidates.push_back({id, score});
    }
    std::sort(candidates.begin(), candidates.end(),
              [](auto &a, auto &b) { return a.Score == b.Score ? a.Id < b.Id : a.Score > b.Score; });
    FRow result;
    auto remaining = Policy.Capacity;
    int points = Get("limit") - Get("spent"), availableAI = Get("callLimit") - Get("calls");
    bool needsAI = false, quota = false;
    for (auto &choice : candidates)
    {
        const auto &t = Tasks.at(choice.Id);
        bool model = Policy.Roles.at(t.Role).Kind != "job";
        if (t.Cost > points || (model && availableAI <= 0))
        {
            quota = true;
            continue;
        }
        if (model && calls <= 0)
        {
            needsAI = true;
            continue;
        }
        auto resources = Ids(t.Resources);
        if (std::any_of(resources.begin(), resources.end(), [&](auto &r) { return remaining.at(r) <= 0; })) continue;
        for (auto &r : resources)
            --remaining.at(r);
        points -= t.Cost;
        if (model)
        {
            --availableAI;
            --calls;
        }
        result.push_back(t.Id);
        if (int(result.size()) >= jobs) break;
    }
    if (!result.empty())
        reason = "可执行";
    else if (needsAI)
        reason = "等待模型授权或本轮调用额度";
    else if (quota)
        reason = "剩余预算不能覆盖就绪任务";
    else
    {
        std::map<std::string, int> counts;
        for (const auto &[id, t] : Tasks)
            ++counts[t.State];
        reason.clear();
        for (auto [state, label] :
             std::initializer_list<std::pair<const char *, const char *>>{{"BLOCKED", "项受阻"},
                                                                          {"REVIEW", "项待复核"},
                                                                          {"PAUSED", "项暂停"},
                                                                          {"FAILED", "项失败待重试"},
                                                                          {"REWORK", "项待返工"},
                                                                          {"BACKLOG", "项等待依赖"}})
        {
            if (!counts[state]) continue;
            if (!reason.empty()) reason += "，";
            reason += to_string(counts[state]) + " " + label;
        }
        if (reason.empty()) reason = "任务已全部核对";
    }
    return result;
}

FExecution FPool::Prepare(const fs::path &root, FTask &t)
{
    auto &role = Policy.Roles.at(t.Role);
    Require(t.State == "READY", "Cannot run " + t.Id);
    ++t.Attempt;
    FExecution x;
    x.Id = t.Id;
    x.Directory = root / PathOf(t.Folder());
    x.Context = Encode(t.Definition());
    x.Context += Encode({"attempt", to_string(t.Attempt), to_string(Get("round")), role.Fingerprint});
    if (!t.Reason.empty()) x.Context += Encode({"previous", t.Signal, t.Reason, t.Artifact});
    for (auto &key : Ids(t.Needs))
    {
        auto &dep = Tasks.at(key);
        x.Context += Encode({"need", key, to_string(dep.Attempt), Utf8(root / PathOf(dep.Artifact)), dep.Signal});
    }
    if (role.Kind == "planner")
        for (auto &[id, item] : Tasks)
        {
            if (item.Goal != t.Goal || id == t.Id) continue;
            x.Context +=
                Encode({"candidate", id, item.Title, item.State, to_string(item.Priority), item.Reason, item.Next});
        }
    x.Context += role.SkillContext;
    Require(x.Context.size() <= 1048576, "Attempt context exceeds 1 MiB");
    x.Git = role.Git;
    x.Repo = role.Repo;
    x.Revision = role.Revision;
    FStrings vars = {{"task", t.Id},
                     {"dir", Utf8(x.Directory)},
                     {"work", Utf8(x.Directory / "work")},
                     {"context", Utf8(x.Directory / "context.tsv")},
                     {"artifact", Utf8(x.Directory / "artifact")},
                     {"verdict", Utf8(x.Directory / "verdict")},
                     {"regression", Utf8(x.Directory / "regression")},
                     {"attempt", to_string(t.Attempt)},
                     {"prompt", x.Context}};
    auto expand = [&](const FRow &cmd) {
        FCommand out;
        out.Exe = PathOf(cmd.front());
        out.Timeout = role.Timeout;
        for (auto it = cmd.begin() + 1; it != cmd.end(); ++it)
            out.Args.push_back(ExpandValue(*it, vars));
        return out;
    };
    x.Worker = expand(role.Commands.at("worker"));
    x.Verifier = expand(role.Commands.at("verify"));
    if (role.Commands.contains("regress")) x.Regression = expand(role.Commands.at("regress"));
    t.Artifact.clear();
    t.State = "RUNNING";
    t.Reason = "执行中";
    const int calls = role.Kind == "job" ? 0 : 1;
    Meta["spent"] = to_string(Get("spent") + t.Cost);
    Meta["calls"] = to_string(Get("calls") + calls);
    Pending.push_back({"start", t.Id, to_string(t.Attempt), t.Folder(), to_string(t.Cost), to_string(calls)});
    Log(t.Id, "running", "#" + to_string(t.Attempt) + " / " + t.Role + " / " + t.Resources);
    return x;
}
void FPool::Resolve(FTask &t, FOutcome r)
{
    Require(t.State == "RUNNING" || t.State == "VERIFYING", "Unexpected result for " + t.Id);
    for (auto &c : r.Reason)
        if ((unsigned char)c < 32) c = ' ';
    if (r.Reason.size() > 65536) r.Reason = "Worker diagnostic exceeded limit";
    t.Reason = r.Reason;
    if (r.State != "FAILED")
    {
        t.Artifact = t.Folder() + "/artifact";
        Log(t.Id, "verified", r.State + " / " + r.Reason);
    }
    if (r.State == "VERIFIED")
        t.State = t.Gate == "review" ? "REVIEW" : "ACCEPTED";
    else
        t.State = r.State;
    if (t.State == "FAILED" || t.State == "REWORK")
    {
        if (r.Observation.empty()) r.Observation = r.Reason;
        t.Repeats = t.Signal == r.Observation ? t.Repeats + 1 : 1;
        ++t.Failures;
        if (t.Repeats >= Policy.Limit("noProgress") || t.Failures >= Policy.Limit("attempts"))
        {
            t.State = "PAUSED";
            t.Reason = (t.Repeats >= Policy.Limit("noProgress") ? "重复结果，暂停并重新规划。" : "重试额度耗尽。") +
                       t.Reason;
        }
        else
            t.After = Now() + std::min(3600, Policy.Limit("backoff") * (1 << std::min(10, t.Failures - 1)));
    }
    else
    {
        t.After = 0;
        t.Repeats = t.Failures = 0;
    }
    t.Signal = r.Observation;
    Pending.push_back({"finish", t.Id, to_string(t.Attempt), t.State, t.Reason, t.Signal});
    Log(t.Id, t.State, "#" + to_string(t.Attempt) + " / " + t.Reason);
}

void FPool::Decide(const std::string &action, const std::string &id, int attempt, const std::string &who,
                   const std::string &note)
{
    Require(Tasks.contains(id), "No such task " + id);
    auto &t = Tasks.at(id);
    Require(t.Attempt == attempt && attempt > 0 && note.find_first_not_of(" \t") != note.npos,
            "Supply a current attempt and non-empty note");
    if (action == "approve" || action == "reject")
    {
        Require(t.State == "REVIEW" && who.find_first_not_of(" \t") != who.npos,
                "A pending review and reviewer are required");
        t.State = action == "approve" ? "ACCEPTED" : "PAUSED";
    }
    else
    {
        if (action == "rerun")
            Require(t.State == "ACCEPTED", "Only completed tasks can be rerun");
        else
            Require(t.State == "BLOCKED" || t.State == "PAUSED" || t.State == "REWORK" || t.State == "FAILED",
                    "Task is not blocked, paused, failed or pending rework");
        Invalidate({t.Id}, note);
        t.State = "BACKLOG";
    }
    t.Reason = note;
    Pending.push_back({"decision", id, to_string(attempt), action, who, note});
    Log(id, action, "#" + to_string(attempt) + " " + who + " " + note);
}
void FPool::Recover(const std::string &owner, const std::string &note)
{
    Require(!owner.empty() && Meta.at("owner") == owner && !note.empty(),
            "Recovery needs the current owner and a note");
    FIds interrupted;
    for (auto &[id, t] : Tasks)
    {
        if (t.State != "RUNNING" && t.State != "VERIFYING") continue;
        interrupted.insert(id);
        t.State = "PAUSED";
        t.Reason = "中断后等待核实。" + note;
        Pending.push_back({"finish", id, to_string(t.Attempt), "INTERRUPTED", t.Reason, ""});
        Log(id, "interrupted", t.Reason);
    }
    Meta["owner"] = "";
    Meta["mode"] = "PAUSED";
    if (!DeferredInvalidation.empty())
    {
        Invalidate(DeferredInvalidation, "中断期间归档证据有变化");
        for (auto &id : interrupted)
        {
            auto &t = Tasks.at(id);
            if (t.State != "ARCHIVED")
            {
                t.State = "PAUSED";
                t.Reason = "中断后等待核实。" + note;
            }
        }
    }
    Log("", "recovered", owner + " " + note);
}
} // namespace Maho::AIScheduler::Pool
