#pragma once
#include "Pool.h"
#include "PoolExecutor.h"
#include "Scheduler.h"

#include <cstdint>
#include <set>
#include <stdexcept>

namespace Maho::AIScheduler::Pool
{
using FRow = std::vector<std::string>;
using FRows = std::vector<FRow>;
using FStrings = std::map<std::string, std::string>;
using FIds = std::set<std::string>;
namespace fs = std::filesystem;

void Require(bool ok, const std::string &message);
int Number(const std::string &text, int min = 0, int max = 1000000000);
std::int64_t Now();
std::string Encode(const FRow &fields);
FRows ReadTable(const fs::path &path, std::size_t limit = 32u << 20);
FRows ParseTable(std::istream &input);
FIds Ids(const std::string &text);

struct FJobDefaults
{
    std::string Gate, Resources;
};

struct FRole
{
    std::string Kind, Revision, Fingerprint;
    fs::path Git, Repo;
    int Timeout = 0;
    FIds Allowed;
    std::map<std::string, FJobDefaults> JobDefaults;
    std::string SkillContext;
    std::map<std::string, FRow> Commands;
};

struct FPolicy
{
    FRows Rows;
    std::map<std::string, int> Limits, Capacity;
    std::map<std::string, FRole> Roles;
    void Parse(const FRows &rows);
    int Limit(const std::string &key) const { return Limits.at(key); }
};

struct FTask
{
    std::string Id, Goal, Title, Role, Resources, Needs, Evidence, Next, Observed, Version, Gate;
    int Priority = 0, Cost = 1;
    std::string State = "BACKLOG", Signal, Reason, Artifact, Parent;
    int Attempt = 0, Failures = 0, Repeats = 0, Boost = 0, Since = 0;
    std::int64_t After = 0;
    static FTask From(const FRow &row);
    FRow Definition() const;
    FRow Runtime() const;
    void Restore(const FRow &state);
    std::string Folder() const;
};

struct FPool
{
    FPolicy Policy;
    FStrings Meta, Projects;
    std::map<std::string, FRow> Goals;
    std::map<std::string, FTask> Tasks;
    FRows Pending;
    FIds ChangedSources;
    FIds DeferredInvalidation;
    void Restore(const FRows &rows);
    std::string Serialize() const;
    void Log(const std::string &id, const std::string &type, const std::string &message);
    void Validate() const;
    void Sync(const FRows &catalog, const FRows &policy);
    void Invalidate(FIds ids, const std::string &reason);
    void Refresh();
    void Propose(const FTask &parent, const FRows &proposals);
    void Resolve(FTask &task, FOutcome outcome);
    void Recover(const std::string &owner, const std::string &note);
    void Decide(const std::string &action, const std::string &id, int attempt, const std::string &who,
                const std::string &note);
    FRow Select(int jobs, int calls, std::string &reason) const;
    FExecution Prepare(const fs::path &root, FTask &task);
    int Get(const std::string &key) const { return Number(Meta.at(key)); }
};
} // namespace Maho::AIScheduler::Pool
