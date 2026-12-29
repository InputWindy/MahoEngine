"""Exercise the local planning example via the native CLI and read-only SQLite."""
from contextlib import closing
import json
from pathlib import Path
import sqlite3
import subprocess
import sys
import tempfile


EXAMPLE = Path(__file__).resolve().parents[1] / "Examples" / "Planning"


def check(condition, message):
    if not condition:
        raise RuntimeError(message)


def exercise(tool, state):
    pool = state / "pool"
    database = (pool / "pool.sqlite3").as_uri() + "?mode=ro"

    def query(sql):
        with closing(sqlite3.connect(database, uri=True)) as db:
            return db.execute(sql).fetchall()

    def call(action, *args, reject=False):
        command = [tool, "pool", action, "--state", state, *args]
        result = subprocess.run(
            command, stdin=subprocess.DEVNULL, capture_output=True, timeout=35,
            encoding="utf-8", errors="replace",
            creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0),
        )
        expected = (0, 2) if action in ("plan", "run") else (0,)
        ok = result.returncode != 0 if reject else result.returncode in expected
        check(ok, f"{command} returned {result.returncode}\n{result.stdout}\n{result.stderr}")
        return result.stdout

    def check_status(expected, points, calls):
        status = json.loads(call("status"))
        check(status["counts"] == expected and not status["leases"], status)
        check(int(status["meta"]["spent"]) == points and int(status["meta"]["calls"]) == calls, status)
        check(dict(query("SELECT state, count(*) FROM runtime GROUP BY state")) == expected, status)
        check(query("SELECT sum(cost), sum(calls) FROM attempts") == [(points, calls)], status)
        check(not query("SELECT * FROM attempts WHERE ended IS NULL"), "Unfinished attempt")

    def approve(attempt, reject=False):
        call("approve", "--task", "plan.terms", "--attempt", str(attempt),
             "--reviewer", "fixture", "--note", "checked both counts", reject=reject)

    call("sync", "--catalog", EXAMPLE / "catalog.tsv", "--policy", EXAMPLE / "policy.json")
    call("plan")
    call("run", "--rounds", "8")
    check(not query("SELECT * FROM attempts"), "Planner started without authorization")
    check(not query("SELECT * FROM leases"), "Unauthorized run left a lease")
    check(not (pool / "attempts/plan/1/artifact").exists(), "Unauthorized run wrote an artifact")

    # Both metered roles invoke only the bundled deterministic local fixture.
    authorized = ("--enable-ai", "--max-agent-calls", "3", "--rounds", "8")
    call("run", *authorized)
    check_status({"ACCEPTED": 2, "REVIEW": 1}, 5, 2)
    check(query("SELECT boost FROM runtime WHERE id='normalize'") == [(40,)], "Missing focus")
    check(query("SELECT role, needs, gate FROM tasks WHERE id='plan.terms'") ==
          [("analyst", "plan", "review")], "Invalid planner child")
    check(query("SELECT state, attempt FROM runtime WHERE id='plan.terms'") ==
          [("REVIEW", 1)], "Missing review gate")
    child = pool / "attempts/plan.terms/1"
    check((child / "artifact").read_bytes() == b"blue\t2\nred\t2\n", "Wrong counts")
    for name in ("verdict", "regression"):
        check((child / name).read_bytes().startswith(b"PASS\t"), f"Missing {name}")
    approve(2, reject=True)
    check(not query("SELECT * FROM decisions"), "Accepted the wrong attempt")
    approve(1)
    check_status({"ACCEPTED": 3}, 5, 2)
    check(query("SELECT taskId, number, reviewer, action FROM decisions") ==
          [("plan.terms", 1, "fixture", "approve")], "Approval receipt mismatch")

    call("run", *authorized)
    check_status({"ACCEPTED": 3}, 5, 2)
    check(query("SELECT count(*) FROM attempts") == [(3,)], "Repeated accepted tasks")

    # Only this temporary fixture is edited. The original attempt remains
    # available for inspection and its replacement needs no model quota.
    previous = pool / "attempts/normalize/1/artifact"
    check(previous.read_bytes() == b"blue red blue red\n", "Wrong normalized text")
    previous.write_bytes(b"tampered\n")
    call("run", "--rounds", "8")
    check_status({"ACCEPTED": 3}, 6, 2)
    check(query("SELECT id, attempt FROM runtime ORDER BY id") ==
          [("normalize", 2), ("plan", 1), ("plan.terms", 1)], "Unexpected tasks invalidated")
    check(previous.read_bytes() == b"tampered\n", "Overwrote previous attempt")
    restored = pool / "attempts/normalize/2/artifact"
    check(restored.read_bytes() == b"blue red blue red\n", "Did not restore original content")

    # An earlier approval cannot release a newer analyst attempt.
    call("rerun", "--task", "plan.terms", "--attempt", "1", "--note", "repeat analysis")
    call("run", *authorized)
    check_status({"ACCEPTED": 2, "REVIEW": 1}, 8, 3)
    approve(1, reject=True)
    check(query("SELECT state, attempt FROM runtime WHERE id='plan.terms'") ==
          [("REVIEW", 2)], "Stale approval released a new attempt")
    approve(2)
    check_status({"ACCEPTED": 3}, 8, 3)


if __name__ == "__main__":
    import Guardrails
    with tempfile.TemporaryDirectory(prefix="maho planning ", dir=Path.cwd()) as temp:
        exercise(Path(sys.argv[1]).resolve(strict=True), Path(temp).resolve() / "state")
        Guardrails.exercise(Path(sys.argv[1]).resolve(strict=True), Path(temp).resolve())
