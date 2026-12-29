"""Exercise the optional dispatch manifest with local mock roles only."""
import json
from pathlib import Path
import subprocess
import sys
import tempfile


def mock(stage, context, destination):
    task = context.read_text(encoding="utf8").splitlines()[0].split("\t")[1]
    if stage == "--verify":
        result = "PASS\tchecked\tfixture\n"
    elif task == "plan":
        result = "focus\tlocal\t20\tprepare\n"
    elif task == "failed":
        sys.exit(17)
    else:
        result = task + "\n"
    destination.write_text(result, encoding="utf8")


def exercise(tool, root):
    from Pool import Fixture, check, task

    roles = {}
    for role in ("agent", "planner", "job"):
        args = ["{python}", "-I", "-B", str(Path(__file__).resolve())]
        roles[role] = {"kind": role, "timeout": 10,
                       "worker": [*args, "--worker", "{context}", "{artifact}"],
                       "verify": [*args, "--verify", "{context}", "{verdict}"]}
    run = ("--enable-ai", "--max-agent-calls", "2", "--rounds", "4")

    def entry(name, role, version="v1"):
        fields = task(name, 10).split("\t")
        fields[5] = role
        fields[12] = version
        return "\t".join(fields)

    def sync(f, rows, calls=8):
        catalog, policy = f.state / "catalog.tsv", f.state / "policy.json"
        catalog.write_text("project\tp\tFixture\ngoal\tgoal\tp\tSample\n" + "\n".join(rows) + "\n",
                           encoding="utf8")
        policy.write_text(json.dumps({
            "roles": roles, "resources": {"cpu": 3},
            "limits": {"calls": calls, "jobs": 3, "attempts": 1, "points": 20, "maxNew": 0},
        }), encoding="utf8")
        f.call("sync", "--catalog", catalog, "--policy", policy)

    def allow(f, **entries):
        (f.pool / "dispatch.json").write_text(json.dumps({"schema": 1, "tasks": entries}), encoding="utf8")

    def snapshot(f):
        return (f.meta(), f.rows("SELECT * FROM runtime ORDER BY id"),
                f.rows("SELECT * FROM attempts ORDER BY taskId,number"),
                f.rows("SELECT * FROM events ORDER BY seq"))

    def refused(f, message):
        before = snapshot(f)
        response = f.call("run", *run, code=1)
        check(message in response, response)
        check(before == snapshot(f), "Rejected reservation changed the pool or consumed budget")
        f.drained()

    agent = {"role": "agent", "version": "v1"}
    planner = {"role": "planner", "version": "v1"}
    f = Fixture(tool, root / "guarded")
    f.pool.mkdir(parents=True)
    rows = [entry("paid", "agent"), entry("plan", "planner"), entry("local", "job")]
    allow(f, paid=agent, plan=planner)
    sync(f, rows)
    # Removing the manifest after sync must not turn a protected pool into
    # an unrestricted one. Ordinary unmetered work can still complete.
    manifest = f.pool / "dispatch.json"
    manifest.unlink()
    f.call("run", code=2)
    check(f.states()["local"] == "ACCEPTED" and f.meta()["calls"] == "0", f.states())
    refused(f, "dispatch.json")
    manifest.write_text('{"schema":1,"tasks":{},"tasks":{}}', encoding="utf8")
    refused(f, "Duplicate JSON key")
    allow(f, paid=agent)
    refused(f, "Dispatch not authorized")
    allow(f, paid=agent, plan=agent)
    refused(f, "Dispatch not authorized")
    allow(f, paid=agent, plan={**planner, "version": "other"})
    refused(f, "Dispatch not authorized")
    check(not (f.pool / "attempts/paid").exists() and not (f.pool / "attempts/plan").exists(),
          "Part of a rejected batch ran")
    allow(f, paid=agent, plan=planner)
    f.call("run", *run)
    f.drained()
    check(f.meta()["calls"] == "2" and set(f.states().values()) == {"ACCEPTED"}, f.states())
    f.call("rerun", "--task", "paid", "--attempt", "1", "--note", "test duplicate")
    refused(f, "already reserved")
    # A new content version alone cannot clear an existing paid reservation.
    allow(f, paid={**agent, "version": "v2"}, plan=planner)
    sync(f, [entry("paid", "agent", "v2"), *rows[1:]])
    refused(f, "already reserved")

    failure = Fixture(tool, root / "failed")
    failure.pool.mkdir(parents=True)
    allow(failure, failed=agent)
    sync(failure, [entry("failed", "agent")])
    failure.call("run", *run, code=2)
    check(failure.meta()["calls"] == "1" and failure.states()["failed"] == "PAUSED", failure.states())
    failure.call("retry", "--task", "failed", "--attempt", "1", "--note", "test retry")
    refused(failure, "already reserved")

    legacy = Fixture(tool, root / "legacy")
    legacy.state.mkdir()
    sync(legacy, [entry("paid", "agent")])
    legacy.call("run", *run)
    legacy.call("rerun", "--task", "paid", "--attempt", "1", "--note", "legacy")
    legacy.call("run", *run)
    check(legacy.meta()["calls"] == "2", "Unconfigured pool lost repeat dispatch")
    legacy.call("rerun", "--task", "paid", "--attempt", "2", "--note", "late opt-in")
    allow(legacy, paid=agent)
    refused(legacy, "already reserved")
    (legacy.pool / "dispatch.json").unlink()
    refused(legacy, "dispatch.json")

    # Native selection never produces an inconsistent call charge. Exercise
    # those refusal paths using the real store's exchange protocol and a
    # disposable database. No worker can start through this protocol.
    ledger = Fixture(tool, root / "ledger")
    ledger.pool.mkdir(parents=True)
    allow(ledger, paid=agent, plan=planner)
    sync(ledger, rows, calls=1)
    store = Path(__file__).resolve().parents[1] / "Pool" / "store.py"
    request, output = root / "request", root / "output"
    command = [sys.executable, "-I", "-B", str(store)]
    subprocess.run([*command, "load", ledger.pool, output], check=True, timeout=10, **ledger.process)
    original = output.read_text(encoding="utf8")
    for starts, total, expected in [
        ([("paid", 0)], 0, "Invalid role call charge"),
        ([("local", 1)], 1, "Invalid role call charge"),
        ([("plan", 1)], 0, "Invalid cumulative call charge"),
        ([("plan", 1), ("paid", 1)], 2, "call limit exceeded"),
    ]:
        before = snapshot(ledger)
        exchange = original.replace("meta\towner\t\n", "meta\towner\tmock\n")
        exchange = exchange.replace("meta\tcalls\t0\n", f"meta\tcalls\t{total}\n")
        for tid, calls in starts:
            exchange += f"start\t{tid}\t1\tattempts/{tid}/1\t1\t{calls}\n"
        request.write_text(exchange, encoding="utf8")
        result = subprocess.run([*command, "commit", ledger.pool, output, request],
                                timeout=10, **ledger.process)
        check(result.returncode == 1 and expected in output.read_text(encoding="utf8"),
              f"Store accepted inconsistent charge or reported the wrong failure: {result.stderr}")
        check(before == snapshot(ledger), "Bad ledger entry was committed")
        ledger.drained()


if __name__ == "__main__":
    if sys.argv[1] in ("--worker", "--verify"):
        mock(sys.argv[1], Path(sys.argv[2]), Path(sys.argv[3]))
    else:
        with tempfile.TemporaryDirectory(dir=Path.cwd()) as directory:
            exercise(Path(sys.argv[1]).resolve(strict=True), Path(directory).resolve())
