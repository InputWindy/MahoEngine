#include "PoolModel.h"

#include <algorithm>
#include <charconv>
#include <chrono>
#include <fstream>
#include <limits>
#include <tuple>

namespace Maho::AIScheduler::Pool
{
void Require(bool ok, const std::string &message)
{
    if (!ok) throw std::runtime_error(message);
}
namespace
{
using std::to_string;
void CheckId(const std::string &s)
{
    auto p = s.substr(0, s.find('.'));
    bool reserved = p == "con" || p == "prn" || p == "aux" || p == "nul" ||
                    (p.size() == 4 && (p.starts_with("com") || p.starts_with("lpt")) && p[3] >= '0' && p[3] <= '9');
    Require(!s.empty() && s.size() <= 84 && s.front() >= 'a' && s.front() <= 'z' && !reserved && s.back() != '.' &&
                s.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789._-") == s.npos,
            "Invalid identifier " + s);
}
FRow Split(const std::string &s, char delim)
{
    FRow r;
    std::size_t pos = 0;
    for (;;)
    {
        auto end = s.find(delim, pos);
        r.push_back(s.substr(pos, end - pos));
        if (end == s.npos) return r;
        pos = end + 1;
    }
}
std::string Clean(std::string s)
{
    for (auto &c : s)
        if ((unsigned char)c < 32) c = ' ';
    if (s.size() > 4096)
    {
        std::size_t n = 4096;
        while (n && (static_cast<unsigned char>(s[n]) & 0xc0) == 0x80)
            --n;
        s.resize(n);
    }
    return s;
}
} // namespace
int Number(const std::string &s, int min, int max)
{
    int n = 0;
    const auto end = s.data() + s.size();
    auto r = std::from_chars(s.data(), end, n);
    Require(r.ec == std::errc{} && r.ptr == end && n >= min && n <= max, "Invalid number " + s);
    return n;
}
std::int64_t Now()
{
    using namespace std::chrono;
    return duration_cast<seconds>(system_clock::now().time_since_epoch()).count();
}
FIds Ids(const std::string &text)
{
    FIds result;
    if (text.empty() || text == "-") return result;
    for (auto &id : Split(text, ','))
    {
        CheckId(id);
        Require(result.insert(id).second, "Duplicate id " + id);
    }
    return result;
}
std::string Encode(const FRow &fields)
{
    std::string row;
    for (const auto &f : fields)
    {
        Require(std::none_of(f.begin(), f.end(), [](unsigned char c) { return c < 32; }),
                "Control character in field");
        row += f;
        row += '\t';
    }
    if (!row.empty()) row.back() = '\n';
    return row;
}
FRows ReadTable(const fs::path &path, std::size_t limit)
{
    Require(fs::is_regular_file(path) && fs::file_size(path) <= limit, "Missing or oversized file " + Utf8(path));
    std::ifstream in(path, std::ios::binary);
    return ParseTable(in);
}
FRows ParseTable(std::istream &in)
{
    FRows rows;
    for (std::string s; std::getline(in, s);)
    {
        if (rows.empty() && s.starts_with("\xef\xbb\xbf")) s.erase(0, 3);
        if (s.ends_with('\r')) s.pop_back();
        if (s.empty()) continue;
        auto f = Split(s, '\t');
        Encode(f);
        rows.emplace_back(std::move(f));
    }
    Require(!in.bad() && in.eof(), "Cannot read table");
    return rows;
}

void FPolicy::Parse(const FRows &rows)
{
    Rows = rows;
    for (auto &r : rows)
    {
        if (r[0] == "cfg" && r.size() == 3)
            Limits.emplace(r[1], Number(r[2]));
        else if (r[0] == "capacity" && r.size() == 3)
        {
            CheckId(r[1]);
            Capacity.emplace(r[1], Number(r[2], 1));
        }
        else if (r[0] == "role" && r.size() == 9)
        {
            CheckId(r[1]);
            auto &role = Roles[r[1]];
            role.Kind = r[2];
            role.Timeout = Number(r[3], 1, 86400);
            if (r[4] != "-")
            {
                role.Git = PathOf(r[4]);
                role.Repo = PathOf(r[5]);
                role.Revision = r[6];
            }
            role.Allowed = Ids(r[7]);
            role.Fingerprint = r[8];
        }
        else if (r[0] == "command" && r.size() >= 4)
            Roles.at(r[1]).Commands.emplace(r[2], FRow(r.begin() + 3, r.end()));
        else if (r[0] == "skill" && r.size() == 5)
            Roles.at(r[1]).SkillContext += Encode({"skill", r[2], r[3], r[4]});
        else if (r[0] == "jobDefault" && r.size() == 5)
            Require(Roles.at(r[1]).JobDefaults.emplace(r[2], FJobDefaults{r[3], r[4]}).second,
                    "Duplicate job defaults for " + r[2]);
        else
            Require(r[0] == "source" && r.size() == 4, "Invalid policy row");
    }
    Require(!Roles.empty() && Limits.size() == 7, "Incomplete pool policy");
    for (const auto &[id, role] : Roles)
    {
        Require(role.Commands.contains("worker") && role.Commands.contains("verify"), "Missing command in " + id);
        for (const auto &[child, defaults] : role.JobDefaults)
        {
            Require(role.Kind == "planner" && role.Allowed.contains(child) && Roles.at(child).Kind == "job",
                    "Invalid job defaults target in " + id);
            Require((defaults.Gate == "review" || defaults.Gate == "auto") && !defaults.Resources.empty(),
                    "Invalid job defaults in " + id);
            for (const auto &resource : Ids(defaults.Resources))
                Require(Capacity.contains(resource), "Unknown job resource " + resource);
        }
    }
}
FTask FTask::From(const FRow &r)
{
    Require(r.size() == 14 && r[0] == "task", "Expected 14 fields for task");
    FTask t;
    t.Id = r[1];
    t.Goal = r[2];
    t.Title = r[3];
    t.Priority = Number(r[4], 0, 999);
    t.Role = r[5];
    t.Cost = Number(r[6], 1, 1000000);
    t.Resources = r[7];
    t.Needs = r[8];
    t.Evidence = r[9];
    t.Next = r[10];
    t.Observed = r[11];
    t.Version = r[12];
    t.Gate = r[13];
    CheckId(t.Id);
    CheckId(t.Goal);
    CheckId(t.Role);
    Require((t.Gate == "auto" || t.Gate == "review") && !t.Title.empty() && !t.Version.empty(),
            "Missing title, gate or input version " + t.Id);
    for (auto &f : r)
        Require(f.size() <= 16384, "Task field too long");
    return t;
}
FRow FTask::Definition() const
{
    return {"task", Id,       Goal,    Title, to_string(Priority), Role, to_string(Cost), Resources, Needs, Evidence,
            Next,   Observed, Version, Gate};
}
FRow FTask::Runtime() const
{
    return {"runtime", Id,     State,    to_string(Attempt), to_string(Failures), to_string(Repeats),
            Signal,    Reason, Artifact, to_string(After),   to_string(Boost),    to_string(Since),
            Parent};
}
void FTask::Restore(const FRow &r)
{
    Require(r.size() == 13, "Corrupt task state");
    State = r[2];
    Attempt = Number(r[3]);
    Failures = Number(r[4]);
    Repeats = Number(r[5]);
    Signal = r[6];
    Reason = r[7];
    Artifact = r[8];
    After = std::stoll(r[9]);
    Boost = Number(r[10]);
    Since = Number(r[11]);
    Parent = r[12];
}
std::string FTask::Folder() const
{
    return "attempts/" + Id + "/" + to_string(Attempt);
}

void FPool::Restore(const FRows &rows)
{
    *this = {};
    FIds dirty;
    FRows policy;
    for (const auto &r : rows)
    {
        if (r[0] == "meta")
            Meta.emplace(r.at(1), r.at(2));
        else if (r[0] == "project")
            Projects.emplace(r.at(1), r.at(2));
        else if (r[0] == "goal")
            Goals.emplace(r.at(1), r);
        else if (r[0] == "task")
            Tasks.emplace(r.at(1), FTask::From(r));
        else if (r[0] == "runtime")
            Tasks.at(r.at(1)).Restore(r);
        else if (r[0] == "dirty")
            dirty.insert(r.at(1));
        else if (r[0] == "changed")
            ChangedSources.insert(r.at(1));
        else
            policy.push_back(r);
    }
    if (Meta.empty())
    {
        Meta = {{"version", "1"}, {"generation", "0"}, {"spent", "0"}, {"calls", "0"},    {"mode", "IDLE"},
                {"round", "0"},   {"owner", ""},       {"reason", ""}, {"generated", "0"}};
        return;
    }
    Require(Meta.at("version") == "1", "Unsupported pool schema");
    Policy.Parse(policy);
    Validate();
    if (!Meta.at("owner").empty())
        DeferredInvalidation = std::move(dirty);
    else if (!dirty.empty())
        Invalidate(dirty, "归档证据缺失或变化，需要重新校验");
}
std::string FPool::Serialize() const
{
    std::string out;
    for (auto &[k, v] : Meta)
        out += Encode({"meta", k, v});
    for (auto &[id, name] : Projects)
        out += Encode({"project", id, name});
    for (auto &[id, row] : Goals)
        out += Encode(row);
    for (auto &[id, t] : Tasks)
    {
        out += Encode(t.Definition());
        out += Encode(t.Runtime());
    }
    for (auto &r : Policy.Rows)
        out += Encode(r);
    for (auto &r : Pending)
        out += Encode(r);
    Require(out.size() <= 32u << 20, "Pool snapshot too large");
    return out;
}
void FPool::Log(const std::string &id, const std::string &type, const std::string &message)
{
    Pending.push_back({"event", id, type, Clean(message)});
}
void FPool::Validate() const
{
    Require(!Tasks.empty() && Tasks.size() <= 10000, "Expected 1..10000 tasks");
    for (auto &[id, g] : Goals)
        Require(Projects.contains(g.at(2)), "Unknown project in " + id);
    std::map<std::string, int> pending;
    std::map<std::string, FRow> dependants;
    FRow work;
    for (auto &[id, t] : Tasks)
    {
        Require(Goals.contains(t.Goal) && Policy.Roles.contains(t.Role), "Unknown goal or role in " + id);
        Require(Policy.Roles.at(t.Role).Kind != "planner" || t.Gate == "auto", "Planner requires auto gate");
        for (auto &key : Ids(t.Resources))
            Require(Policy.Capacity.contains(key), "Undeclared resource " + key);
        auto needs = Ids(t.Needs);
        pending[id] = int(needs.size());
        for (auto &dep : needs)
        {
            Require(Tasks.contains(dep), "Unknown dependency " + dep);
            dependants[dep].push_back(id);
        }
        if (needs.empty()) work.push_back(id);
    }
    for (std::size_t i = 0; i < work.size(); ++i)
        for (auto &child : dependants[work[i]])
            if (!--pending[child]) work.push_back(child);
    Require(work.size() == Tasks.size(), "Dependency cycle in pool");
}
void FPool::Sync(const FRows &catalog, const FRows &policy)
{
    FPolicy fresh;
    fresh.Parse(policy);
    FIds changed, seen;
    for (const auto &r : catalog)
    {
        Require(r.size() > 1 && seen.insert(r[1]).second, "Duplicate declaration");
        CheckId(r[1]);
        if (r[0] == "project" && r.size() == 3)
            Projects[r[1]] = r[2];
        else if (r[0] == "goal" && r.size() == 4)
            Goals[r[1]] = r;
        else
        {
            auto task = FTask::From(r);
            auto it = Tasks.find(task.Id);
            if (it != Tasks.end())
            {
                Require(it->second.Parent.empty(), "Cannot replace a planner child");
                if (it->second.Definition() == r) continue;
                task.Attempt = it->second.Attempt;
                task.Since = Get("round");
                changed.insert(task.Id);
            }
            else
                Log(task.Id, "created", task.Title);
            Tasks.insert_or_assign(task.Id, task);
        }
    }
    Require(!seen.empty(), "Empty catalog");
    for (auto &[id, t] : Tasks)
    {
        Require(fresh.Roles.contains(t.Role), "Policy no longer includes " + t.Role);
        if (t.Attempt && Policy.Roles.contains(t.Role) &&
            Policy.Roles.at(t.Role).Fingerprint != fresh.Roles.at(t.Role).Fingerprint)
            changed.insert(id);
    }
    Policy = std::move(fresh);
    ChangedSources.clear();
    Validate();
    if (!changed.empty()) Invalidate(changed, "输入或执行规则已更新");
    Meta["jobs"] = to_string(Policy.Limit("jobs"));
    Meta["limit"] = to_string(Policy.Limit("points"));
    Meta["callLimit"] = to_string(Policy.Limit("calls"));
    Log("", "sync", "已同步 " + to_string(Tasks.size()) + " 项任务");
}
void FPool::Invalidate(FIds ids, const std::string &reason)
{
    std::map<std::string, FRow> children;
    for (auto &[id, t] : Tasks)
        for (auto &dep : Ids(t.Needs))
            children[dep].push_back(id);
    FRow work(ids.begin(), ids.end());
    for (std::size_t i = 0; i < work.size(); ++i)
        for (auto &child : children[work[i]])
            if (ids.insert(child).second) work.push_back(child);
    for (auto &key : work)
    {
        auto &t = Tasks.at(key);
        bool archived = !t.Parent.empty() && (ids.contains(t.Parent) || t.State == "ARCHIVED");
        t.State = archived ? "ARCHIVED" : "STALE";
        t.Reason = archived ? "旧提案已撤销，等待重新提案" : reason;
        t.Signal.clear();
        t.Artifact.clear();
        t.Repeats = t.Failures = t.Boost = 0;
        t.After = 0;
        Log(t.Id, "invalidated", t.Reason);
    }
}
void FPool::Refresh()
{
    for (auto &[id, t] : Tasks)
    {
        if (t.State != "BACKLOG" && t.State != "READY" && t.State != "STALE" && t.State != "REWORK" &&
            t.State != "FAILED")
            continue;
        if (t.After > Now()) continue;
        std::string wait;
        for (auto &n : Ids(t.Needs))
            if (Tasks.at(n).State != "ACCEPTED")
            {
                wait = n;
                break;
            }
        if (!wait.empty())
        {
            t.State = "BACKLOG";
            t.Reason = "等待上游 " + wait;
            continue;
        }
        if (t.State != "READY")
        {
            t.State = "READY";
            t.Since = Get("round");
            if (t.Reason.starts_with("等待上游 ")) t.Reason.clear();
        }
    }
}
} // namespace Maho::AIScheduler::Pool
