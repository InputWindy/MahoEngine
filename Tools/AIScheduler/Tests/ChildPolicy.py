"""Planner job defaults, using only disposable pools and local Python fixtures."""
import hashlib
import json
from pathlib import Path
import sys
import tempfile


def mock(stage, context, destination):
    fields = context.read_text(encoding="utf8").splitlines()[0].split("\t")
    name, role = fields[1], fields[5]
    if stage == "verify":
        status = "BLOCKED" if name.endswith(".blocked") else "PASS"
        text = f"{status}\tchecked\tfixture\n"
    elif role == "planner":
        text = "create\tcheck\tgoalcheck\tTitle\tEvidence\tNext\n"
        if name == "plan":
            text += ("create\tmanual\tmanual\tTitle\tEvidence\tNext\n"
                     "create\tfallback\tplain\tTitle\tEvidence\tNext\n"
                     "create\tblocked\tgoalcheck\tTitle\tEvidence\tNext\n"
                     "create\tpaid\tanalyst\tTitle\tEvidence\tNext\n")
        if name == "override":
            # The second row cannot smuggle a gate, resource, cost or command.
            text += "create\tother\tplain\tTitle\tEvidence\tNext\tauto\t-\t0\tcommand\n"
    else:
        text = name + "\n"
    destination.write_text(text, encoding="utf8")


def exercise(tool, root):
    from Pool import Fixture, check, task

    def setup(name):
        f = Fixture(tool, root / name)
        f.state.mkdir()
        row = task(name, 42, resource="provider", cost=2).replace("\tlocal\t", "\tplanner\t")
        (f.state / "catalog.tsv").write_text(
            f"project\tp\tSample\ngoal\tgoal\tp\tFixture\n{row}\n", encoding="utf8")
        return f

    def sync(f, defaults=None, owner="planner", code=0):
        roles = {}
        for key in ("planner", "goalcheck", "manual", "plain", "analyst", "unlisted"):
            args = ["{python}", "-I", "-B", str(Path(__file__).resolve())]
            kind = {"planner": "planner", "analyst": "agent"}.get(key, "job")
            roles[key] = {"kind": kind, "timeout": 10,
                          "worker": [*args, "worker", "{context}", "{artifact}"],
                          "verify": [*args, "verify", "{context}", "{verdict}"]}
        roles["planner"]["canCreate"] = ["goalcheck", "manual", "plain", "analyst"]
        if defaults is not None:
            roles[owner]["jobDefaults"] = defaults
        policy = f.state / "policy.json"
        policy.write_text(json.dumps({
            "limits": {"jobs": 4, "calls": 2, "points": 12, "attempts": 1, "maxNew": 5},
            "resources": {"provider": 1, "local": 1, "io": 1}, "roles": roles,
        }), encoding="utf8")
        f.call("sync", "--catalog", f.state / "catalog.tsv", "--policy", policy, code=code)

    def fingerprints(f):
        lines = [line for line, in f.rows("SELECT line FROM policies ORDER BY seq")]
        stamps = {}
        for line in lines:
            if not line.startswith("role\t"):
                continue
            header, stamp = line.rsplit("\t", 1)
            role = header.split("\t")[1]
            # The legacy hash is the header + command/skill/source rows,
            # without any extra marker for roles that have no defaults.
            parts = [header] + [s for s in lines if s.split("\t")[0] in
                                ("command", "skill", "jobDefault", "source") and s.split("\t")[1] == role]
            check(hashlib.sha256(("\n".join(parts) + "\n").encode()).hexdigest() == stamp,
                  f"Unexpected fingerprint for {role}")
            stamps[role] = stamp
        return stamps

    run = ("--enable-ai", "--max-agent-calls", "1", "--rounds", "8")
    legacy = setup("legacy")
    sync(legacy)
    before = fingerprints(legacy)
    legacy.call("run", *run, code=2)
    check(legacy.states() == {"legacy": "ACCEPTED", "legacy.check": "REVIEW"}, legacy.states())
    check(legacy.rows("SELECT gate,resources FROM tasks WHERE id='legacy.check'") ==
          [("review", "provider")], "Missing inheritance in legacy pool")
    legacy.drained()

    f = setup("plan")
    auto = {"gate": "auto", "resources": "local"}
    defaults = {"goalcheck": auto, "manual": {"gate": "review", "resources": "-"}}
    sync(f, defaults)
    stamps = fingerprints(f)
    check({k for k in before if stamps[k] != before[k]} == {"planner"}, "Wrong role invalidated")
    for change in ({"gate": "review"}, {"resources": "local,io"}):
        sync(f, {**defaults, "goalcheck": {**auto, **change}})
        check(fingerprints(f)["planner"] != stamps["planner"], "Changed defaults not fingerprinted")
    sync(f, dict(reversed(list(defaults.items()))))
    check(fingerprints(f) == stamps, "JSON map order changed the role")

    # Rejected policies must leave the last committed policy intact.
    generation = f.meta()["generation"]
    for bad in ({"unlisted": auto}, {"analyst": auto}, {"planner": auto}, [],
                {"goalcheck": {"gate": "auto"}}, {"goalcheck": {"resources": "local"}},
                {"goalcheck": {**auto, "gate": "skip"}}, {"goalcheck": {**auto, "cost": 0}},
                {"goalcheck": {**auto, "worker": ["other"]}},
                *({"goalcheck": {**auto, "resources": value}} for value in
                  ("", "unknown", "local,unknown", "local,local", ["local"]))):
        sync(f, bad, code=1)
    for owner in ("analyst", "plain"):
        sync(f, defaults, owner=owner, code=1)
    check(f.meta()["generation"] == generation and fingerprints(f) == stamps, "Partial policy update")

    # Multiple CLI invocations exercise the persisted policy, including an
    # unmetered pass that cannot launch the remaining analyst.
    f.call("run", "--enable-ai", "--max-agent-calls", "1", code=2)
    check(f.meta()["generated"] == "5", f.states())
    rows = f.rows("SELECT id,gate,resources,cost,needs FROM tasks WHERE id<>'plan' ORDER BY id")
    check(rows == [("plan.blocked", "auto", "local", 2, "plan"),
                   ("plan.check", "auto", "local", 2, "plan"),
                   ("plan.fallback", "review", "provider", 2, "plan"),
                   ("plan.manual", "review", "-", 2, "plan"),
                   ("plan.paid", "review", "provider", 2, "plan")], rows)
    f.call("run", "--rounds", "8", code=2)
    check(f.states() == {"plan": "ACCEPTED", "plan.check": "ACCEPTED", "plan.manual": "REVIEW",
                         "plan.fallback": "REVIEW", "plan.blocked": "BLOCKED", "plan.paid": "READY"}, f.states())
    check(f.meta()["calls"] == "1" and f.meta()["spent"] == "10", f.meta())
    f.call("run", *run, code=2)
    check(f.states()["plan.paid"] == "REVIEW" and fingerprints(f) == stamps, f.states())
    check(f.meta()["calls"] == "2" and f.meta()["spent"] == "12", f.meta())
    f.drained()

    override = setup("override")
    sync(override, defaults)
    override.call("run", *run, code=2)
    check(override.states() == {"override": "PAUSED"} and override.meta()["generated"] == "0",
          "Invalid proposal created a partial set of children")
    override.drained()


if __name__ == "__main__":
    if sys.argv[1] in ("worker", "verify"):
        mock(sys.argv[1], Path(sys.argv[2]), Path(sys.argv[3]))
    else:
        with tempfile.TemporaryDirectory(prefix="maho child ", dir=Path.cwd()) as temp:
            exercise(Path(sys.argv[1]).resolve(strict=True), Path(temp).resolve())
