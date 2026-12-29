#include "PoolExecutor.h"
#include "Process.h"
#include "Scheduler.h"
#include <Runtime/Async/TaskSystem.h>

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <stdexcept>
#include <string_view>
#include <thread>
#include <utility>

namespace Maho::AIScheduler::Pool
{
namespace
{
namespace fs = std::filesystem;
using namespace std::chrono_literals;
constexpr std::uintmax_t ArtifactLimit = 16 * 1024 * 1024;
constexpr std::uintmax_t VerdictLimit = 64 * 1024;

void Validate(const FCommand &command, std::string_view stage)
{
    if (!command.Exe.is_absolute() || !fs::is_regular_file(command.Exe) || command.Timeout < 1)
        throw std::runtime_error(std::string(stage) + ": expected an absolute executable and positive timeout");
}

void Launch(const FCommand &command)
{
    FWorkerProcess process;
    std::string error;
    if (!process.Start(command.Exe, command.Args, std::chrono::seconds(command.Timeout), error))
        throw std::runtime_error(error);
    for (;;)
    {
        if (auto code = process.Poll(error))
        {
            if (*code != 0 || !error.empty()) throw std::runtime_error("exit=" + std::to_string(*code) + " " + error);
            return;
        }
        std::this_thread::sleep_for(20ms);
    }
}

void RequireAbsent(const fs::path &path)
{
    if (fs::symlink_status(path).type() != fs::file_type::not_found)
        throw std::runtime_error("Unexpected existing path: " + Utf8(path));
}

std::string Read(const fs::path &path, std::uintmax_t limit)
{
    if (!fs::is_regular_file(fs::symlink_status(path)) || fs::hard_link_count(path) != 1)
        throw std::runtime_error("Expected a private regular file: " + Utf8(path));
    const auto size = fs::file_size(path);
    if (size > limit) throw std::runtime_error("File too large: " + Utf8(path));
    std::string bytes(static_cast<std::size_t>(size), '\0');
    std::ifstream stream(path, std::ios::binary);
    if (!stream.read(bytes.data(), static_cast<std::streamsize>(size)) || stream.peek() != EOF)
        throw std::runtime_error("Unstable or unreadable file: " + Utf8(path));
    return bytes;
}

// Reject malformed UTF-8, surrogate encodings and overlong sequences. The TSV
// protocol permits printable text and field separators on exactly one line.
bool ValidLine(std::string_view text)
{
    for (std::size_t i = 0; i < text.size();)
    {
        const auto lead = static_cast<unsigned char>(text[i++]);
        if ((lead < 0x20 && lead != '\t') || lead == 0x7F) return false;
        if (lead < 0x80) continue;
        if (lead < 0xC2 || lead > 0xF4) return false;
        const std::size_t count = lead < 0xE0 ? 1 : lead < 0xF0 ? 2 : 3;
        if (text.size() - i < count) return false;
        const auto second = static_cast<unsigned char>(text[i]);
        if ((lead == 0xE0 && second < 0xA0) || (lead == 0xED && second > 0x9F) || (lead == 0xF0 && second < 0x90) ||
            (lead == 0xF4 && second > 0x8F))
            return false;
        for (std::size_t j = 0; j < count; ++j)
            if ((static_cast<unsigned char>(text[i++]) & 0xC0) != 0x80) return false;
    }
    return true;
}

FOutcome ParseVerdict(std::string_view line)
{
    if (line.ends_with("\r\n"))
        line.remove_suffix(2);
    else if (line.ends_with('\n'))
        line.remove_suffix(1);
    const auto first = line.find('\t');
    const auto last = line.rfind('\t');
    if (!ValidLine(line) || first == last || line.find('\t', first + 1) != last)
        throw std::runtime_error("Expected one UTF-8 TSV row with exactly three fields");
    const auto status = line.substr(0, first);
    const auto reason = line.substr(first + 1, last - first - 1);
    const auto marker = line.substr(last + 1);
    if (reason.find_first_not_of(' ') == std::string_view::npos ||
        marker.find_first_not_of(' ') == std::string_view::npos)
        throw std::runtime_error("Missing reason or observation");
    if (status != "PASS" && status != "BLOCKED" && status != "REWORK" && status != "REVIEW")
        throw std::runtime_error("Invalid verdict status");
    return {status == "PASS" ? "VERIFIED" : std::string(status), std::string(reason), std::string(marker)};
}

// Keep a byte-for-byte copy until the whole batch drains. A later child may
// accidentally write to an earlier task's output even after its checks passed.
struct FAttempt
{
    fs::path Root;
    std::string Artifact, Verdict, Regression;
    FOutcome Result{"FAILED", "Task was not submitted", {}};

    void Check(const FExecution &job) const
    {
        if (!fs::is_directory(fs::symlink_status(Root)) || fs::canonical(Root) != Root ||
            !fs::is_directory(fs::symlink_status(Root / "work")) || fs::canonical(Root / "work") != Root / "work")
            throw std::runtime_error("Attempt or work directory was redirected");
        if (Read(Root / "context.tsv", job.Context.size()) != job.Context)
            throw std::runtime_error("Modified context.tsv");
        if (!Artifact.empty() && Read(Root / "artifact", ArtifactLimit) != Artifact)
            throw std::runtime_error("Modified artifact");
        if (!Verdict.empty() && Read(Root / "verdict", VerdictLimit) != Verdict)
            throw std::runtime_error("Modified verdict");
        if (Regression.empty())
            RequireAbsent(Root / "regression");
        else if (Read(Root / "regression", VerdictLimit) != Regression)
            throw std::runtime_error("Modified regression");
    }

    void Run(const FExecution &job)
    {
        std::string stage = "setup";
        try
        {
            Validate(job.Worker, "worker");
            Validate(job.Verifier, "verifier");
            if (job.Worker.Args == job.Verifier.Args && fs::equivalent(job.Worker.Exe, job.Verifier.Exe))
                throw std::runtime_error("Expected a distinct verifier command");
            const bool regress = !job.Regression.Exe.empty();
            if (regress || !job.Regression.Args.empty()) Validate(job.Regression, "regression");
            if (!fs::create_directories(Root)) throw std::runtime_error("Attempt directory already exists");
            const auto work = Root / "work";
            if (job.Repo.empty())
            {
                if (!fs::create_directory(work)) throw std::runtime_error("Work directory already exists");
            }
            else
            {
                stage = "git worktree";
                if (!job.Repo.is_absolute() || !fs::is_directory(job.Repo) ||
                    (job.Revision.size() != 40 && job.Revision.size() != 64) ||
                    job.Revision.find_first_not_of("0123456789abcdefABCDEF") != std::string::npos)
                    throw std::runtime_error("Expected an absolute repository and a full commit ID");
                const FCommand git{job.Git,
                                   {"-C", Utf8(job.Repo), "worktree", "add", "--detach", Utf8(work), job.Revision}};
                Validate(git, stage);
                Launch(git);
            }
            stage = "context";
            RequireAbsent(Root / "context.tsv");
            std::ofstream file(Root / "context.tsv", std::ios::binary);
            file.exceptions(std::ios::badbit | std::ios::failbit);
            file << job.Context;
            file.close();
            RequireAbsent(Root / "artifact");
            RequireAbsent(Root / "verdict");
            Check(job);

            stage = "worker";
            Launch(job.Worker);
            Check(job);
            RequireAbsent(Root / "verdict");
            Artifact = Read(Root / "artifact", ArtifactLimit);
            if (Artifact.empty()) throw std::runtime_error("Empty artifact");

            stage = "verifier";
            Launch(job.Verifier);
            Check(job);
            Verdict = Read(Root / "verdict", VerdictLimit);
            auto decision = ParseVerdict(Verdict);
            if (regress && (decision.State == "VERIFIED" || decision.State == "REVIEW"))
            {
                stage = "regression";
                Launch(job.Regression);
                Regression = Read(Root / "regression", VerdictLimit);
                Check(job);
                auto regression = ParseVerdict(Regression);
                if (regression.State == "REVIEW") regression.State = "REWORK";
                if (regression.State != "VERIFIED") decision = std::move(regression);
            }
            Result = std::move(decision);
        }
        catch (const std::exception &e)
        {
            Result = {"FAILED", stage + ": " + e.what(), {}};
        }
        catch (...)
        {
            Result = {"FAILED", stage + ": unknown exception", {}};
        }
    }
};
} // namespace

std::vector<FOutcome> ExecuteBatch(const std::vector<FExecution> &batch, FTaskSystem &tasks)
{
    if (batch.empty()) return {};
    std::vector<FAttempt> attempts(batch.size());
    std::vector<std::string> keys(batch.size());
    for (std::size_t i = 0; i < batch.size(); ++i)
    {
        try
        {
            const auto &dir = batch[i].Directory;
            if (!dir.is_absolute()) throw std::runtime_error("Expected absolute attempt directory");
            RequireAbsent(dir);
            const auto root = fs::weakly_canonical(dir);
            if (root != dir.lexically_normal()) throw std::runtime_error("Redirected attempt path");
            auto key = Utf8(root) + "/";
            for (char &ch : key)
                if (ch >= 'A' && ch <= 'Z') ch = static_cast<char>(ch + ('a' - 'A'));
            keys[i] = std::move(key);
            attempts[i].Root = root;
        }
        catch (const std::exception &e)
        {
            attempts[i].Result.Reason = e.what();
        }
    }

    (void)tasks.Advance(tasks.Frame() + 1);
    try
    {
        for (std::size_t i = 0; i < batch.size(); ++i)
        {
            if (keys[i].empty()) continue;
            bool overlap = false;
            for (std::size_t j = 0; j < keys.size(); ++j)
                if (j != i && !keys[j].empty() && (keys[j].starts_with(keys[i]) || keys[i].starts_with(keys[j])))
                    overlap = true;
            if (overlap)
            {
                attempts[i].Result.Reason = "Overlapping attempt directories";
                continue;
            }
            const auto handle = tasks.AddTask(batch[i].Id, [&](FTaskBuilder &builder) {
                const auto job = builder.Read(batch[i]);
                const auto attempt = builder.Write(attempts[i]);
                return [job, attempt] { attempt->Run(*job); };
            });
            if (!handle.IsValid()) attempts[i].Result.Reason = "Task submission refused";
        }
    }
    catch (...)
    {
        tasks.Wait();
        throw;
    }
    tasks.Wait();

    std::vector<FOutcome> results;
    results.reserve(batch.size());
    for (std::size_t i = 0; i < batch.size(); ++i)
    {
        auto &attempt = attempts[i];
        if (attempt.Result.State != "FAILED")
        {
            try
            {
                attempt.Check(batch[i]);
                attempt.Result.Artifact = std::move(attempt.Artifact);
                attempt.Result.Verdict = std::move(attempt.Verdict);
                attempt.Result.Regression = std::move(attempt.Regression);
            }
            catch (const std::exception &e)
            {
                attempt.Result = {"FAILED", std::string("final check: ") + e.what(), {}};
            }
        }
        results.push_back(std::move(attempt.Result));
    }
    return results;
}
} // namespace Maho::AIScheduler::Pool
