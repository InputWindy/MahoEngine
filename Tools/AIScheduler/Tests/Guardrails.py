"""Negative tests for decisions, plan replacement, drift, and board contention."""
import json
from pathlib import Path
import sys


def mock(stage, mode, context, output):
    rows = [line.split("\t") for line in context.read_text(encoding="utf8").splitlines()]
    role, task = rows[0][5], rows[0][1]
    attempt = next(row[1] for row in rows if row[0] == "attempt")
    if stage == "verify":
        verdict = "REVIEW" if mode == "review" else "PASS"
        output.write_text(f"{verdict}\tchecked\tstable\n", encoding="utf8")
        return
    if task == "drift":
        # Change one upstream fixture after its acceptance but before this commit.
        original = next(Path(row[3]) for row in rows if row[0] == "need")
        if not original.is_relative_to(output.parents[2]):
            raise ValueError("Unexpected fixture location")
        original.write_bytes(b"inconsistent")
    text = "work\n"
    if role == "planner":
        text = "focus\tnext\t70\tprepare\n"
        if attempt == "1":
            text += "create\tchild\tjob\tTitle\tEvidence\tNext\n"
        if mode == "invalid":
            text += "create\tother\tplanner\tTitle\tEvidence\tNext\n"
    output.write_text(text, encoding="utf8")


def exercise(tool, root):
    from Pool import Fixture, check, task

    def setup(mode, rows):
        f = Fixture(tool, root / mode)
        f.state.mkdir()
        catalog, policy = f.state / "catalog.tsv", f.state / "policy.json"
        catalog.write_text("project\tp\tSample\ngoal\tgoal\tp\tTests\n" + "\n".join(rows) + "\n", encoding="utf8")
        roles = {}
        for kind in ("planner", "job"):
            role = {"kind": kind, "timeout": 10}
            for phase, out in (("worker", "{artifact}"), ("verify", "{verdict}")):
                role[phase] = ["{python}", "-I", "-B", str(Path(__file__).resolve()),
                               phase, mode, "{context}", out]
            roles[kind] = role
        roles["planner"]["canCreate"] = ["job"]
        policy.write_text(json.dumps({
            "limits": {"jobs": 2, "maxNew": 1, "calls": 2, "attempts": 1},
            "roles": roles, "resources": {"cpu": 2},
        }), encoding="utf8")
        f.call("sync", "--catalog", catalog, "--policy", policy)
        return f

    def entry(name, needs="-", role="job"):
        return task(name, 30, needs=needs).replace("\tlocal\t", f"\t{role}\t")

    args = ("--enable-ai", "--max-agent-calls", "1", "--rounds", "4")
    rows = [entry("plan", role="planner"), entry("next", "plan")]
    for mode in ("invalid", "review"):
        f = setup(mode, rows)
        f.call("run", *args, code=2)
        check(f.states() == {"plan": "PAUSED", "next": "BACKLOG"}, f.states())
        check(f.meta()["generated"] == "0" and f.rows("SELECT SUM(boost) FROM runtime") == [(0,)],
              "Invalid proposal left partial changes")
        f.call("approve", "--task", "plan", "--attempt", "1", "--reviewer", "fixture",
               "--note", "no bypass", code=1)
        f.drained()

    f = setup("withdraw", rows)
    f.call("run", *args, code=2)
    check(f.states()["plan.child"] == "REVIEW", f.states())
    f.call("rerun", "--task", "plan", "--attempt", "1", "--note", "new proposal")
    f.call("run", *args)
    check(f.states()["plan.child"] == "ARCHIVED" and f.meta()["mode"] == "COMPLETE", f.states())
    f.call("retry", "--task", "plan.child", "--attempt", "1", "--note", "obsolete", code=1)
    f.drained()

    f = setup("drift", [entry("first"), entry("drift", "first")])
    f.call("run", "--rounds", "3", code=1)
    f.drained()
    check(f.meta()["mode"] == "PAUSED" and f.states()["drift"] == "PAUSED", f.states())
    check(f.rows("SELECT state FROM attempts WHERE taskId='drift'") == [("INTERRUPTED",)],
          "Changed input accepted")
    check(not f.rows("SELECT * FROM artifacts WHERE taskId='drift'"), "Adopted a stale receipt")

    f = setup("board", [entry("first")])
    board = f.pool / "board.tsv"
    board.unlink()
    board.mkdir()
    f.call("run")
    check(f.states() == {"first": "ACCEPTED"}, "A projection error prevented dispatch")
    f.drained()
    board.rmdir()
    f.call("publish")
    check("\tACCEPTED\t" in board.read_text(encoding="utf8"), "Failed to repair projection")


if __name__ == "__main__":
    stage, mode, context, output = sys.argv[1:]
    mock(stage, mode, Path(context), Path(output))
