#pragma once

#include <filesystem>
#include <string>
#include <vector>

namespace Maho
{
class FTaskSystem;
}

namespace Maho::AIScheduler::Pool
{
struct FCommand
{
    std::filesystem::path Exe;
    std::vector<std::string> Args;
    int Timeout = 60;
};

struct FExecution
{
    std::string Id;
    std::filesystem::path Directory;
    std::string Context;
    FCommand Worker, Verifier, Regression;
    std::filesystem::path Git, Repo;
    std::string Revision;
};

// verdict and (optionally) regression each contain one UTF-8 line:
// PASS|BLOCKED|REWORK|REVIEW <TAB> reason <TAB> observation
// Both fields are required. PASS and REVIEW run configured regression. On success retain
// the verifier's reason and observation as VERIFIED. A non-passing regression
// replaces both fields. FAILED describes an execution or protocol error.
struct FOutcome
{
    std::string State, Reason, Observation;
    // Keep exactly the bytes seen by the independent checks until the owner commits.
    std::string Artifact{}, Verdict{}, Regression{};
};

// Synchronous on the CLI's task system owner thread, never the UI thread.
// Each nonempty call advances one frame. Results preserve input order.
// Each Directory must be new and absolute. The caller expands all
// arguments, including the absolute work path. Commands share the host's
// privileges and must not spawn detached children. This is not a sandbox.
[[nodiscard]] std::vector<FOutcome> ExecuteBatch(const std::vector<FExecution> &batch, FTaskSystem &tasks);
} // namespace Maho::AIScheduler::Pool
