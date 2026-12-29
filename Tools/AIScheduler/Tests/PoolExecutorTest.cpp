#include "PoolExecutor.h"
#include "Process.h"
#include "Scheduler.h"
#include <Core/HAL/Paths.h>
#include <Runtime/Async/AsyncHost.h>

#include <chrono>
#include <fstream>
#include <iostream>
#include <iterator>
#include <stdexcept>
#include <string_view>
#include <thread>

namespace
{
namespace fs = std::filesystem;
using namespace Maho::AIScheduler;
using namespace Maho::AIScheduler::Pool;
using namespace std::chrono_literals;

void Check(bool ok, const std::string& message)
{
    if (!ok) throw std::runtime_error(message);
}

void Write(const fs::path& path, std::string_view text)
{
    std::ofstream file(path, std::ios::binary);
    file.exceptions(std::ios::badbit | std::ios::failbit);
    file << text;
    file.close();
}

std::string Read(const fs::path& path)
{
    std::ifstream file(path, std::ios::binary);
    Check(file.good(), "Cannot read " + Utf8(path));
    return {std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
}

// Re-enter this executable as a child. All files are confined to the fixture.
int Mock(std::string_view role, const fs::path& dir, const std::string& mode)
{
    Check(fs::is_directory(dir / "work"), "Missing work directory");
    Check(Read(dir / "context.tsv") == mode, "Wrong context");
    const auto artifact = dir / "artifact";
    const auto verdict = dir / "verdict";
    if (role == "worker")
    {
        if (mode == "exit") return 17;
        if (mode == "timeout") std::this_thread::sleep_for(3s);
        if (mode == "missing") return 0;
        if (mode == "git") Check(Read(dir / "work/sample") == "base", "Wrong git checkout");
        if (mode == "forge") Write(verdict, "PASS\tforged\tfake\n");
        if (mode == "context") Write(dir / "context.tsv", "altered");
        if (mode == "link") fs::create_hard_link(dir / "context.tsv", artifact);
        else Write(artifact, mode == "empty" ? "" : mode);
        return 0;
    }
    Check(Read(artifact) == mode, "Unexpected artifact");
    if (role == "verifier")
    {
        if (mode == "left" || mode == "right")
        {
            // Both verifiers must run concurrently, with a hard deadline if
            // parallel scheduling regresses. No waits inside the task system.
            Write(dir / "started", "1");
            const auto peer = dir.parent_path() / (mode == "left" ? "right" : "left") / "started";
            const auto deadline = std::chrono::steady_clock::now() + 3s;
            while (!fs::exists(peer) && std::chrono::steady_clock::now() < deadline)
                std::this_thread::sleep_for(10ms);
            Check(fs::exists(peer), "Verifiers ran serially");
        }
        if (mode == "tamper") Write(artifact, "change");
        if (mode == "prewrite") Write(dir / "regression", "PASS\tforged\tfake");
        if (mode == "verifier-exit") return 18;
        if (mode == "invalid") Write(verdict, "PASS\tok\tx\nPASS\tok\ty\n");
        else if (mode == "utf8") Write(verdict, "PASS\t\xED\xA0\x80\tx");
        else if (mode == "reason") Write(verdict, "PASS\t   \tx");
        else if (mode == "observation") Write(verdict, "PASS\tok\t\n");
        else if (mode == "unknown") Write(verdict, "VERIFIED\tok\tx");
        else if (mode == "BLOCKED" || mode == "REVIEW" || mode == "REWORK")
            Write(verdict, mode + "\tneeds attention\tv2");
        else Write(verdict, "PASS\t\xE9\x80\x9A\xE8\xBF\x87\tv1\r\n");
        return 0;
    }
    Check(role == "regression" && fs::exists(verdict), "Unexpected regression command");
    if (mode == "rewrite") Write(verdict, "PASS\tchanged\tv3");
    if (mode == "regress-tamper") Write(artifact, "other");
    if (mode == "regress-fail") Write(dir / "regression", "REWORK\tnew failure\tr2");
    else Write(dir / "regression", "PASS\tok\tr1");
    return 0;
}

FExecution Job(const fs::path& root, const fs::path& self, const std::string& mode)
{
    const auto dir = root / mode;
    const auto command = [&](const std::string& role) {
        return FCommand{self, {"--mock", role, Utf8(dir), mode}, 10};
    };
    FExecution job;
    job.Id = mode;
    job.Directory = dir;
    job.Context = mode;
    job.Worker = command("worker");
    job.Verifier = command("verifier");
    job.Regression = command("regression");
    return job;
}

void Verify(const FOutcome& actual, const std::string& state, std::string_view message = {})
{
    Check(actual.State == state && !actual.Reason.empty() &&
          actual.Reason.find(message) != std::string::npos,
          "Expected " + state + " containing " + std::string(message) +
          ", got " + actual.State + " " + actual.Reason);
}

void Exercise(const fs::path& root, const fs::path& self, Maho::FTaskSystem& tasks)
{
    const auto start = tasks.Frame();
    Check(ExecuteBatch({}, tasks).empty(), "Nonempty result for empty batch");
    auto left = Job(root, self, "left");
    auto right = Job(root, self, "right");
    right.Regression = {};
    const auto pair = ExecuteBatch({left, right}, tasks);
    Check(pair.size() == 2, "Missing parallel results");
    Verify(pair.at(0), "VERIFIED");
    Verify(pair.at(1), "VERIFIED");
    Check(pair.at(0).Observation == "v1" && fs::exists(left.Directory / "regression") &&
          !fs::exists(right.Directory / "regression"), "Incorrect regression handling");
    Verify(ExecuteBatch({left}, tasks).at(0), "FAILED");
    Check(Read(left.Directory / "artifact") == "left", "Overwrote existing evidence");

    for (const std::string state : {"BLOCKED", "REVIEW", "REWORK"})
    {
        const auto job = Job(root, self, state);
        const auto outcome = ExecuteBatch({job}, tasks).at(0);
        Verify(outcome, state);
        Check(outcome.Observation == "v2" && fs::exists(job.Directory / "regression") == (state == "REVIEW"),
              "Regression required for all reviewable outcomes");
    }
    const auto regression = ExecuteBatch({Job(root, self, "regress-fail")}, tasks).at(0);
    Verify(regression, "REWORK", "new failure");
    Check(regression.Observation == "r2", "Missing regression observation");

    for (const auto& mode : {"invalid", "utf8", "reason", "observation", "unknown", "missing",
                             "empty", "forge", "context", "tamper", "rewrite", "prewrite",
                             "regress-tamper", "link"})
        Verify(ExecuteBatch({Job(root, self, mode)}, tasks).at(0), "FAILED");
    Check(tasks.Frame() >= start + 20, "Task system frame was reset");

    auto timeout = Job(root, self, "timeout");
    timeout.Worker.Timeout = 1;
    const auto errors = ExecuteBatch({timeout, Job(root, self, "exit"), Job(root, self, "verifier-exit"),
                                      Job(root, self, "healthy")}, tasks);
    Verify(errors.at(0), "FAILED", "timed out");
    Verify(errors.at(1), "FAILED", "worker: exit=17");
    Verify(errors.at(2), "FAILED", "verifier: exit=18");
    Verify(errors.at(3), "VERIFIED");
    Check(!fs::exists(timeout.Directory / "verdict"), "Accepted a timed out worker");

    auto noVerifier = Job(root, self, "unverified");
    noVerifier.Verifier = {};
    Verify(ExecuteBatch({noVerifier}, tasks).at(0), "FAILED", "verifier");
    noVerifier.Verifier = noVerifier.Worker;
    Verify(ExecuteBatch({noVerifier}, tasks).at(0), "FAILED", "distinct verifier");
    Check(!fs::exists(noVerifier.Directory / "artifact"), "Worker started without a verifier");
    auto outer = Job(root, self, "outer");
    auto inner = Job(outer.Directory, self, "inner");
    const auto overlap = ExecuteBatch({outer, inner}, tasks);
    for (const auto& result : overlap) Verify(result, "FAILED", "Overlapping");
    Check(!fs::exists(outer.Directory), "Created overlapping evidence directories");
}

void ExerciseGit(const fs::path& root, const fs::path& self, const fs::path& git,
                 Maho::FTaskSystem& tasks)
{
    const auto source = root / "source";
    const auto hooks = root / "empty";
    fs::create_directory(source);
    fs::create_directory(hooks);
    auto run = [&](std::vector<std::string> args) {
        args.insert(args.begin(), {"-C", Utf8(source)});
        FWorkerProcess child;
        std::string error;
        if (!child.Start(git, args, 10s, error)) throw std::runtime_error(error);
        for (;;)
        {
            if (auto code = child.Poll(error))
            {
                Check(*code == 0, "Fixture git command failed: " + error);
                return;
            }
            std::this_thread::sleep_for(10ms);
        }
    };
    run({"init", "--quiet", "--initial-branch=main", "--template=" + Utf8(hooks)});
    run({"config", "--local", "core.hooksPath", Utf8(hooks)});
    Write(source / "sample", "base");
    run({"add", "sample"});
    run({"-c", "user.name=Fixture", "-c", "user.email=test@example.invalid",
         "-c", "commit.gpgSign=false", "commit", "--quiet", "-m", "fixture"});
    Write(source / "sample", "local edits");
    auto job = Job(root, self, "git");
    job.Git = git;
    job.Repo = source;
    job.Revision = "HEAD";
    job.Directory = root / "mutable";
    Verify(ExecuteBatch({job}, tasks).at(0), "FAILED", "full commit ID");
    job.Directory = root / "git";
    std::ifstream(source / ".git/refs/heads/main") >> job.Revision;
    Verify(ExecuteBatch({job}, tasks).at(0), "VERIFIED");
    Check(fs::is_regular_file(job.Directory / "work/.git") &&
          Read(source / "sample") == "local edits", "Detached checkout isolation failed");
}
} // namespace

int main(int argc, char** argv)
{
    try
    {
        if (argc == 5 && std::string_view(argv[1]) == "--mock")
            return Mock(argv[2], fs::path(argv[3]), argv[4]);
        Check(argc == 2 || argc == 3, "Expected fixture parent [absolute git path]");
        std::error_code ec;
        const auto self = Maho::HAL::GetExecutablePath(ec);
        Check(!ec && self.is_absolute(), "Cannot resolve mock executable");
        const auto root = fs::canonical(argv[1]) /
            ("pool fixture " + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
        Check(fs::create_directory(root), "Cannot create fresh fixture");
        auto host = Maho::CreateAsyncHost(3, {});
        auto& tasks = host->Project().TaskSystem();
        Exercise(root, self, tasks);
        if (argc == 3) ExerciseGit(root, self, argv[2], tasks);
        host->DrainProject();

        // Synthetic Git objects may have read-only attributes on Windows.
        for (const auto& entry : fs::recursive_directory_iterator(root))
            if (fs::is_regular_file(entry.symlink_status()))
                fs::permissions(entry.path(), fs::perms::owner_write, fs::perm_options::add);
        fs::remove_all(root);
        return 0;
    }
    catch (const std::exception& error)
    {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
