"""Synthetic pool CLI tests. Child processes re-enter only the local mocks."""
from contextlib import closing
from datetime import datetime
import json
from pathlib import Path
import sqlite3
import subprocess
import sys
import tempfile
import time


def check(condition, message):
    if not condition:
        raise RuntimeError(message)


def mock_worker(context, artifact):
    rows = [line.split("\t") for line in context.read_text(encoding="utf-8").splitlines()]
    name = rows[0][1]
    attempt = next(row[1] for row in rows if row[0] == "attempt")
    for row in rows:
        if row[0] == "need":
            check(Path(row[3]).read_bytes() == f"{row[1]}#{row[2]}".encode(), "Stale dependency")
    if name == "fail":
        sys.exit(17)
    if name == "held" and attempt == "1":
        work = artifact.parent / "work"
        (work / "started").touch()
        deadline = time.monotonic() + 20
        while not (work / "release").exists():
            check(time.monotonic() < deadline, "Parent did not release fixture")
            time.sleep(0.03)
    artifact.write_bytes(f"{name}#{attempt}".encode())


def mock_verify(artifact, verdict):
    name, attempt = artifact.read_text(encoding="utf-8").split("#")
    if name == "repeat":
        # Different diagnostics, identical observation. Stop on the signal.
        line = f"REWORK\tissue on attempt {attempt}\tsame-issue"
    else:
        line = f"PASS\tchecked\t{name}.{attempt}"
    verdict.write_text(line + "\n", encoding="utf-8")


def task(name, priority, resource="cpu", needs="-", cost=1):
    return "\t".join(("task", name, "goal", name, str(priority), "local", str(cost),
                      resource, needs, "sample", "check", "synthetic", "v1", "auto"))


class Fixture:
    def __init__(self, tool, directory):
        self.tool = tool
        self.state = directory
        self.pool = directory / "pool"
        self.db = self.pool / "pool.sqlite3"
        self.process = dict(stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                            encoding="utf-8", errors="replace",
                            creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))

    def command(self, action, *args):
        return [self.tool, "pool", action, "--state", self.state, *args]

    def call(self, action, *args, code=0, timeout=20):
        command = self.command(action, *args)
        result = subprocess.run(command, timeout=timeout, **self.process)
        check(result.returncode == code,
              f"{command} returned {result.returncode}, expected {code}\n{result.stdout}\n{result.stderr}")
        return result.stdout

    def connect(self):
        return closing(sqlite3.connect(self.db.as_uri() + "?mode=ro", uri=True))

    def rows(self, query):
        with self.connect() as db:
            return db.execute(query).fetchall()

    def states(self):
        return dict(self.rows("SELECT id,state FROM runtime"))

    def meta(self):
        return dict(self.rows("SELECT key,value FROM meta"))

    def drained(self):
        check(not self.meta()["owner"], "Owner not released")
        check(not self.rows("SELECT * FROM leases"), "Resource lease left behind")
        check(not self.rows("SELECT * FROM attempts WHERE ended IS NULL"), "Unfinished attempt")

    def sync(self, tasks, **limits):
        self.state.mkdir()
        catalog = self.state / "catalog.tsv"
        catalog.write_text("project\tproject\tFixture\ngoal\tgoal\tproject\tCheck\n" +
                           "\n".join(tasks) + "\n", encoding="utf-8")
        script = str(Path(__file__).resolve())
        policy = self.state / "policy.json"
        policy.write_text(json.dumps({
            "limits": {"jobs": 2, "points": 50, "calls": 0, **limits},
            "resources": {"cpu": 1, "io": 1},
            "roles": {"local": {
                "kind": "job", "timeout": 25,
                "worker": ["{python}", "-I", "-B", script, "--worker", "{context}", "{artifact}"],
                "verify": ["{python}", "-I", "-B", script, "--verify", "{artifact}", "{verdict}"],
            }},
        }), encoding="utf-8")
        self.call("sync", "--catalog", catalog, "--policy", policy)


def graph(f):
    f.sync([task("source", 100), task("other", 60), task("input", 10, "io"),
            task("join", 990, "io", "source,input"), task("publish", 999, "cpu", "join")])
    f.call("run", "--jobs", "2", "--rounds", "1", code=2)
    # The lower priority input can occupy the free I/O slot. Other shares CPU
    # with source, and the two highest priorities still have unmet dependencies.
    check(f.states() == {"source": "ACCEPTED", "input": "ACCEPTED", "other": "READY",
                         "join": "READY", "publish": "BACKLOG"}, f.states())
    f.call("run", "--rounds", "8")
    check(set(f.states().values()) == {"ACCEPTED"} and f.meta()["round"] == "3", f.states())
    f.drained()

    original = f.pool / "attempts/source/1/artifact"
    original.write_bytes(b"changed")
    f.call("run", "--rounds", "1", code=2)
    check(f.states() == {"source": "ACCEPTED", "input": "ACCEPTED", "other": "ACCEPTED",
                         "join": "READY", "publish": "BACKLOG"}, f.states())
    f.call("run", "--rounds", "8")
    attempts = dict(f.rows("SELECT id,attempt FROM runtime"))
    check(attempts == {"source": 2, "input": 1, "other": 1, "join": 2, "publish": 2}, attempts)
    check(original.read_bytes() == b"changed", "Old evidence was overwritten")
    for child, dependency in (("join", "source"), ("publish", "join")):
        context = (f.pool / f"attempts/{child}/2/context.tsv").read_text(encoding="utf-8")
        check(f"need\t{dependency}\t2\t" in context, context)
    f.drained()


def failures(f):
    f.sync([task("fail", 10), task("repeat", 10, "io")], attempts=5, noProgress=2, backoff=2)
    f.call("run", "--rounds", "1", code=2)
    check(f.states() == {"fail": "FAILED", "repeat": "REWORK"}, f.states())
    retry_after = dict(f.rows("SELECT id,readyAfter FROM runtime"))
    for name, ended in f.rows("SELECT taskId,ended FROM attempts WHERE number=1"):
        check(retry_after[name] >= int(datetime.fromisoformat(ended).timestamp()) + 1, retry_after)
    f.call("watch", "--rounds", "2", "--idle-seconds", "8", "--seconds", "12", code=2)
    check(f.states() == {"fail": "PAUSED", "repeat": "PAUSED"}, f.states())
    for name, started in f.rows("SELECT taskId,started FROM attempts WHERE number=2"):
        check(datetime.fromisoformat(started).timestamp() >= retry_after[name], "Retried before backoff")
    check(f.rows("SELECT attempt,failures,repeats FROM runtime") == [(2, 2, 2)] * 2,
          "Repeated observations did not stop retries")
    f.call("watch", "--seconds", "1", "--idle-seconds", "30", code=2, timeout=10)
    check(f.rows("SELECT count(*) FROM attempts") == [(4,)], "Watch retried paused tasks")
    f.drained()


def budget(f):
    f.sync([task("preferred", 100, cost=2), task("expensive", 80, "io", cost=3),
            task("small", 10, "io")], points=3)
    f.call("run", "--rounds", "8", code=2)
    f.call("run", "--rounds", "8", code=2)
    check(f.states() == {"preferred": "ACCEPTED", "small": "ACCEPTED", "expensive": "READY"},
          f.states())
    check(f.meta()["mode"] == "EXHAUSTED" and f.meta()["spent"] == "3", f.meta())
    check(f.rows("SELECT sum(cost),count(*) FROM attempts") == [(3, 2)], "Duplicate reservation")
    f.drained()


def concurrency(f, interrupted):
    f.sync([task("seed", 100), task("held", 100, needs="seed"), task("later", 10, needs="held")])
    work = f.pool / "attempts/held/1/work"
    with subprocess.Popen(f.command("run", "--rounds", "8"), **f.process) as owner:
        try:
            deadline = time.monotonic() + 12
            while not (work / "started").exists():
                check(owner.poll() is None and time.monotonic() < deadline, "Worker did not start")
                time.sleep(0.03)
            token = f.meta()["owner"]
            check(token and f.rows("SELECT taskId,resource,owner FROM leases") ==
                  [("held", "cpu", token)], "Missing reservation")
            f.call("run", "--rounds", "8", code=1)
            check(f.rows("SELECT count(*) FROM attempts") == [(2,)], "Duplicate dispatch")
            # A consistent SQLite snapshot in a separate temporary state models
            # a crashed owner. Omit the seed files to force upstream invalidation
            # while the copied attempt is still open. No live owner is recovered.
            interrupted.pool.mkdir(parents=True)
            with f.connect() as live, closing(sqlite3.connect(interrupted.db)) as snapshot:
                live.backup(snapshot)
            f.call("pause")
        finally:
            if work.is_dir():
                (work / "release").touch()
            stdout, stderr = owner.communicate(timeout=30)
    check(owner.returncode == 2, f"Owner returned {owner.returncode}\n{stdout}\n{stderr}")
    check(f.meta()["mode"] == "PAUSED" and f.states()["held"] == "ACCEPTED", f.states())
    f.drained()
    f.call("run", "--rounds", "8", code=2)
    check(f.rows("SELECT count(*) FROM attempts") == [(2,)], "Paused pool started another batch")
    f.call("resume")
    f.call("run", "--rounds", "8")
    check(f.states()["later"] == "ACCEPTED", f.states())
    f.drained()

    interrupted.call("recover", "--owner", "wrong", "--note", "fixture", code=1)
    check(interrupted.meta()["owner"] == token, "Wrong token released owner")
    interrupted.call("recover", "--owner", token, "--note", "no active workers in snapshot")
    interrupted.drained()
    check(interrupted.rows("SELECT state FROM attempts WHERE taskId='held'") == [("INTERRUPTED",)],
          "Upstream invalidation lost the interrupted attempt")
    check(interrupted.states()["held"] == "PAUSED" and interrupted.meta()["spent"] == "2",
          interrupted.meta())
    interrupted.call("retry", "--task", "held", "--attempt", "1", "--note", "new attempt")
    interrupted.call("resume")
    interrupted.call("run", "--rounds", "8")
    check(dict(interrupted.rows("SELECT id,attempt FROM runtime")) == {"seed": 2, "held": 2, "later": 1},
          interrupted.states())
    check(interrupted.meta()["spent"] == "5", "Interrupted reservation was reused")
    interrupted.drained()


if __name__ == "__main__":
    if sys.argv[1] == "--worker":
        mock_worker(*map(Path, sys.argv[2:]))
    elif sys.argv[1] == "--verify":
        mock_verify(*map(Path, sys.argv[2:]))
    else:
        executable = Path(sys.argv[1]).resolve(strict=True)
        with tempfile.TemporaryDirectory(dir=Path.cwd()) as temp:
            root = Path(temp).resolve()
            graph(Fixture(executable, root / "graph"))
            failures(Fixture(executable, root / "failures"))
            budget(Fixture(executable, root / "budget"))
            concurrency(Fixture(executable, root / "live"), Fixture(executable, root / "copy"))
