"""Offline pool skill contracts. The worker and verifier are this script."""
from hashlib import sha256
import json
from pathlib import Path
import sys
import tempfile


def document(name, revision):
    return (f"---\nname: {name}\ndescription: 本地测试 {revision}\n---\n"
            f"版本 {revision}：保留双引号 \"内容\"、反斜线 \\ 和字面量 {{task}}。\n"
            "need\tfake\tdata\n").encode("utf-8")


def worker(channel, value, artifact):
    # Capture exactly what crossed the process boundary. The child has no
    # skill paths and cannot fall back to reading the original documents.
    received = Path(value).read_bytes() if channel == "file" else value.encode("utf-8")
    (artifact.parent / "work" / "received").write_bytes(received)
    task = received.split(b"\n", 1)[0].split(b"\t")[1]
    if task == b"plan":
        artifact.write_bytes(b"focus\tplain\t25\tprepare\n")
    else:
        artifact.write_bytes(task)


def verify(context, verdict):
    received = (verdict.parent / "work" / "received").read_bytes()
    if received != context.read_bytes():
        raise ValueError("Worker did not receive the archived context")
    verdict.write_bytes(b"PASS\tchecked\tfixture\n")


def exercise(tool, root):
    from Pool import Fixture, check, task

    f = Fixture(tool, root / "skill state")
    f.state.mkdir()
    catalog, policy = f.state / "catalog.tsv", f.state / "policy.json"
    script = str(Path(__file__).resolve())
    args = ["{python}", "-I", "-B", script]
    run = ("--enable-ai", "--max-agent-calls", "3", "--rounds", "6")

    def skill(name):
        return f.state / name / "SKILL.md"

    def role(kind, channel, *names):
        value = "{context}" if channel == "file" else "{prompt}"
        result = {
            "kind": kind,
            "worker": [*args, "--worker", channel, value, "{artifact}"],
            "verify": [*args, "--verify", "{context}", "{verdict}"],
        }
        if names:
            result["skills"] = {name: "{here}/" + name + "/SKILL.md" for name in names}
        return result

    roles = {
        "reader": role("agent", "file", "test-skill"),
        "planner": role("planner", "inline", "plan-skill", "extra-skill"),
        "plain": role("agent", "inline"),
        "local": role("job", "file"),
    }

    def entry(name, role_name, needs="-"):
        return task(name, 10, needs=needs).replace("\tlocal\t", f"\t{role_name}\t")

    rows = [entry("read", "reader"), entry("plan", "planner"), entry("plain", "plain"),
            entry("follow", "local", "read")]
    catalog.write_text("project\tp\tSample\ngoal\tgoal\tp\tChecks\n" + "\n".join(rows) + "\n",
                       encoding="utf-8")

    def sync(code=0, **overrides):
        policy.write_text(json.dumps({
            "limits": {"jobs": 3, "points": 20, "calls": 8, "attempts": 1, "maxNew": 0},
            "roles": {**roles, **overrides}, "resources": {"cpu": 3},
        }), encoding="utf-8")
        f.call("sync", "--catalog", catalog, "--policy", policy, code=code)

    def inspect(name, number, expected):
        folder = f.pool / "attempts" / name / str(number)
        raw = (folder / "context.tsv").read_bytes()
        check(raw == (folder / "work" / "received").read_bytes(), f"Wrong context for {name}")
        lines = [line.split("\t") for line in raw.decode("utf-8").splitlines()]
        check(lines[0][0:2] == ["task", name] and lines[1][0:2] == ["attempt", str(number)], lines)
        skills = [row for row in lines if row[0] == "skill"]
        check(len(skills) == len(expected) and {row[1] for row in skills} == set(expected), lines)
        if skills:
            check(lines[-len(skills):] == skills, "Skill rows must follow the normal context")
        for _, identifier, digest, encoded in skills:
            source = expected[identifier]
            check(digest == sha256(source).hexdigest(), "Digest is not over the source bytes")
            check(json.loads(encoded).encode("utf-8") == source, f"Lost document content for {identifier}")
        check(not any(row[:2] == ["need", "fake"] for row in lines), "Injected an extra TSV row")
        return lines[1][3]  # role fingerprint

    first = document("test-skill", 1)
    guides = {name: document(name, 1) for name in ("plan-skill", "extra-skill")}
    for name, data in {"test-skill": first, **guides}.items():
        path = skill(name)
        path.parent.mkdir()
        path.write_bytes(data)

    sync()
    f.call("run", code=2)
    check(not f.rows("SELECT * FROM attempts"), "A skill granted model authorization")
    reader = skill("test-skill")
    reader.unlink()
    f.call("plan", *run, code=1)
    sync(code=1)
    for bad in (b"", b"---\nname: test-skill\ndescription: empty\n---\n  \n",
                document("wrong-name", 1), b"name: test-skill\nmissing front matter\n"):
        reader.write_bytes(bad)
        sync(code=1)
    reader.write_bytes(first)
    sync(code=1, reader={**roles["reader"], "skills": {}})
    # The verifier's context argument does not satisfy the worker requirement.
    sync(code=1, reader={**roles["reader"], "worker": [*args, "--worker", "inline", "no-context", "{artifact}"]})
    sync(code=1, reader=role("job", "file", "test-skill"))
    sync()

    second = document("test-skill", 2)
    reader.write_bytes(second)
    f.call("run", *run, code=1)
    check(not f.rows("SELECT * FROM attempts") and f.meta()["calls"] == "0",
          "Changed skill dispatched or consumed budget before synchronization")
    f.drained()
    sync()
    f.call("resume")
    f.call("run", *run)
    check(set(f.states().values()) == {"ACCEPTED"} and f.meta()["calls"] == "3", f.states())
    previous = inspect("read", 1, {"test-skill": second})
    inspect("plan", 1, guides)
    inspect("plain", 1, {})
    inspect("follow", 1, {})

    sync()
    f.call("run", *run)
    check(f.rows("SELECT count(*) FROM attempts") == [(4,)], "Unchanged skill caused duplicate work")

    third = document("test-skill", 3)
    reader.write_bytes(third)
    sync()
    check(f.states() == {"read": "READY", "follow": "BACKLOG", "plan": "ACCEPTED", "plain": "ACCEPTED"},
          f.states())
    f.call("run", *run)
    current = inspect("read", 2, {"test-skill": third})
    check(previous != current, "Skill change did not update the role fingerprint")
    inspect("read", 1, {"test-skill": second})
    inspect("follow", 2, {})
    check(dict(f.rows("SELECT id,attempt FROM runtime")) ==
          {"read": 2, "follow": 2, "plan": 1, "plain": 1}, "Unrelated role was invalidated")
    check(f.meta()["calls"] == "4", "Unexpected role usage")
    f.drained()


if __name__ == "__main__":
    if sys.argv[1] == "--worker":
        worker(sys.argv[2], sys.argv[3], Path(sys.argv[4]))
    elif sys.argv[1] == "--verify":
        verify(Path(sys.argv[2]), Path(sys.argv[3]))
    else:
        with tempfile.TemporaryDirectory(dir=Path.cwd()) as directory:
            exercise(Path(sys.argv[1]).resolve(strict=True), Path(directory).resolve())
