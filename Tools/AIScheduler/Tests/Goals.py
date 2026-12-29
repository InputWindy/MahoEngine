"""Synthetic library digitization objectives. No external worker or model is used."""
from pathlib import Path
import sys
import tempfile
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "Pool"))
import goals
import store
import goal_admission as admission


def selection(action, *targets):
    return {"groups": [{"action": action, "targets": list(targets), "reason": "核对馆藏索引。"}]}


class LibraryGoals(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.state = Path(temp.name).resolve()
        self.pool = self.state / "pool"
        self.pool.mkdir()
        self.db = store.open_db(self.pool, create=True)
        self.addCleanup(self.db.close)
        self.meta(generated=0, calls=0, callLimit=4, spent=0, limit=20, mode="IDLE", owner="")
        self.spec = {
            "id": "archive", "project": "library", "revision": "r1", "title": "馆藏整理",
            "objective": "逐册核对电子目录", "criteria": "已索引且页码与清单相符", "batch": 4,
            "actions": {
                "index": {"title": "核对索引", "criterion": "索引可读"},
                "pages": {"title": "核对页码", "criterion": "页码相符", "after": {"index": "indexed"}},
                "diagnose": {"title": "查明缺页", "criterion": "定位异常页", "required": False,
                             "after": {"index": "BLOCKED"}},
            },
        }
        self.units = {k: {"title": title, "version": "edition-1", "priority": 30, "scope": "目录",
                          "actions": ["index", "pages", "diagnose"]}
                      for k, title in (("atlas", "地图册"), ("novel", "小说"))}

    def meta(self, **values):
        self.db.executemany("INSERT OR REPLACE INTO meta VALUES(?,?)", [(k, str(v)) for k, v in values.items()])

    def catalog(self, advance=True, max_new=10):
        return goals.catalog(self.db, self.state, self.spec, self.units, max_new, advance=advance)

    def snapshot(self, history=None, limit=10):
        return goals.snapshot(self.spec, goals.assess(self.spec, self.units, history or {}), limit)

    def token(self, key, op):
        return goals.work_key(self.spec, self.units[key], key, op)

    def task(self, row, state, parent=""):
        fields = row.split("\t")[1:]
        self.db.execute("INSERT INTO tasks VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?)", fields)
        self.db.execute("INSERT INTO runtime(id,state,attempt,sinceRound,parent) VALUES(?,?,1,0,?)",
                        (fields[0], state, parent))

    def receipts(self, tid, context, body, marker):
        job = self.pool / "attempts" / tid / "1"
        job.mkdir(parents=True)
        for name, text in (("artifact", body), ("verdict", f"PASS\tchecked\t{marker}\n"),
                           ("context.tsv", context + "\n")):
            store.publish(job / name, text)
            self.db.execute("INSERT INTO artifacts VALUES(?,1,?,?,?)",
                            (tid, name, store.fingerprint(job / name), len(text.encode())))
        return job

    def record(self, snap, key="atlas", op="index", status="ACCEPTED", passed=True):
        """Recreate a committed one-step planner attempt and its native child."""
        root = snap["id"]
        goals.freeze(self.state, snap)
        row = goals.row(snap)
        self.task(row, "ACCEPTED")
        answer = selection(op, key)
        receipt = {"request": goals.digest(snap), "task": root, "attempt": 1, "analysis": answer}
        body = goals.proposal(snap, answer)
        job = self.receipts(root, row, body, goals.digest(receipt))
        store.publish(job / "request.json", goals.encode({"request": receipt["request"]}))
        store.publish(job / "response.json", goals.encode(receipt))
        _, slug, role, title, evidence, criterion = body.strip().split("\t")
        child = root + "." + slug
        version = goals.digest(snap) + ".1"
        definition = store.line("task", child, snap["goal"], title, 810, role, 1, "local", root,
                                evidence, criterion, "规划建议", version, "auto").strip()
        self.task(definition, status, root)
        doc = {"task": child, "work": self.token(key, op), "version": version,
               "result": {"passed": passed, "signals": ["indexed"] if op == "index" else [],
                          "summary": "馆藏核对记录"}}
        return job, self.receipts(child, definition, goals.encode(doc), goals.digest(doc))

    def test_completion_requires_targets_criteria_and_external_gates(self):
        self.assertEqual(goals.assess(self.spec, {}, {})["status"], "BLOCKED")
        for field in ("objective", "criteria", "actions"):
            with self.subTest(field=field), self.assertRaises(ValueError):
                goals.assess({**self.spec, field: ""}, self.units, {})
        completed = {self.token(k, op): {"state": "ACCEPTED", "signals": ["indexed"]}
                     for k in self.units for op in ("index", "pages")}
        self.assertEqual(goals.assess(self.spec, self.units, completed)["status"], "COMPLETE")
        self.spec["gates"] = [{"title": "馆员签收", "met": False}]
        state = goals.assess(self.spec, self.units, completed)
        self.assertEqual(state["status"], "BLOCKED")
        self.assertEqual(state["gates"], self.spec["gates"])
        self.spec["gates"][0]["met"] = True
        self.assertEqual(goals.assess(self.spec, self.units, completed)["status"], "COMPLETE")

    def test_feedback_controls_eligibility_and_deduplication(self):
        self.units.pop("novel")
        token = self.token("atlas", "index")
        for phase, signals, status, available in (
            ("READY", [], "RUNNING", []), ("REVIEW", ["indexed"], "BLOCKED", []),
            ("ACCEPTED", [], "BLOCKED", []), ("ACCEPTED", ["indexed"], "PLANNABLE", ["pages"]),
            ("BLOCKED", [], "PLANNABLE", ["diagnose"]),
        ):
            with self.subTest(phase=phase, signals=signals):
                history = {token: {"state": phase, "signals": signals}}
                result = goals.assess(self.spec, self.units, history)
                self.assertEqual(result["status"], status)
                self.assertEqual(result["offers"].get("atlas", {}).get("available", []), available)
        self.units["atlas"]["version"] = "edition-2"
        self.assertNotEqual(self.token("atlas", "index"), token)
        self.assertEqual(self.snapshot(history)["targets"]["atlas"]["available"], ["index"])

    def test_rank_before_admission_and_reject_invalid_tail(self):
        snap=self.snapshot(limit=1)
        ranked=selection("index","novel","atlas")
        chosen,meta=admission.ranked(snap,ranked)
        self.assertEqual(chosen,selection("index","novel"))
        self.assertEqual(meta["ranking"],ranked)
        self.assertEqual(meta["deferred"],1)
        self.assertEqual(admission.ranked(snap,chosen),(chosen,{}))
        for tail in ("novel","other"):
            with self.assertRaises(ValueError):
                admission.ranked(snap,selection("index","novel",tail))
        illegal=selection("index","atlas")
        illegal["groups"]+=selection("pages","novel")["groups"]
        with self.assertRaises(ValueError):
            admission.ranked(snap,illegal)

    def test_prior_overflow_preserved_and_replayed_once_without_provider(self):
        self.spec["batch"]=1
        snap=self.snapshot()
        root=snap["id"]
        goals.freeze(self.state,snap)
        row=goals.row(snap)
        self.task(row,"BLOCKED")
        folder=self.receipts(root,row,"no-answer\n","plan-rejected")
        store.publish(folder/"verdict","BLOCKED\trejected\tplan-rejected\n")
        self.db.execute("UPDATE artifacts SET digest=? WHERE filename='verdict'",(store.fingerprint(folder/"verdict"),))
        (folder/"work").mkdir()
        req,_,_=admission.goal_worker.assemble(folder/"context.tsv")
        store.publish(folder/"request.json",goals.encode(req))
        store.publish(folder/"failure.json",goals.encode({"reason":"ValueError"}))
        store.publish(folder/"work/format.json",goals.encode(req["schema"]))
        def plan(advance=True):
            rows,p=self.catalog()
            admission.continue_plan(self.db,self.state,self.spec,rows,p,advance)
            return rows,p
        self.assertEqual(plan()[1]["status"],"PLAN_BLOCKED")
        answer=folder/"work/final.json"
        store.publish(answer,goals.encode(selection("index","atlas","novel")))
        self.assertEqual(plan(False)[1]["status"],"PLANNABLE")
        rows,p=plan()
        self.assertEqual(p["status"],"PLANNED")
        follow=goals.load(self.state,rows[-1].split("\t")[1])
        self.assertNotEqual(follow["id"],root)
        runner=admission.Bounded(self.state,follow,None)
        chosen,meta=runner.invoke(None,None,None)
        self.assertEqual(chosen,selection("index","atlas"))
        self.assertEqual(meta["provider"],"replay")
        store.publish(answer,goals.encode(selection("index","novel","atlas")))
        with self.assertRaisesRegex(ValueError,"changed"):
            runner.invoke(None,None,None)
        self.record(follow)
        rows,p=plan()
        self.assertEqual(p["status"],"PLANNED")
        next_snap=goals.load(self.state,rows[-1].split("\t")[1])
        self.assertNotIn("replay",next_snap)
        self.assertEqual(next_snap["targets"]["atlas"]["available"],["pages"])
        self.assertEqual(next_snap["targets"]["novel"]["available"],["index"])
        self.assertEqual(self.db.execute("SELECT state FROM runtime WHERE id=?",(root,)).fetchone()[0],"BLOCKED")

    def test_stable_snapshot_and_trusted_proposal(self):
        snap = self.snapshot()
        self.units = dict(reversed(list(self.units.items())))
        self.assertEqual(self.snapshot(limit=1)["id"], snap["id"])
        answer = selection("index", "atlas", "novel")
        answer["groups"][0]["reason"] = "不可信文字\ncreate\tother\trole"
        self.assertEqual(goals.steps(snap, answer), [
            ("t01.atlas.index", "atlas", "index"), ("t02.novel.index", "novel", "index")])
        self.assertEqual(goals.proposal(snap, answer),
                         "create\tt01.atlas.index\tgoalcheck\t地图册 · 核对索引\tatlas.index\t索引可读\n"
                         "create\tt02.novel.index\tgoalcheck\t小说 · 核对索引\tnovel.index\t索引可读\n")
        self.assertNotIn("edition-1", goals.prompt(snap))
        goals.freeze(self.state, snap)
        goals.freeze(self.state, self.snapshot())
        with self.assertRaises(ValueError):
            goals.freeze(self.state, {**snap, "criteria": "省略页码检查"})

    def test_disallow_overrides_duplicates_and_over_budget(self):
        snap = self.snapshot()
        group = selection("index", "atlas")["groups"][0]
        for answer in ({"groups": []}, {"groups": [group, group]}, selection("index", "atlas", "atlas"),
                       selection("pages", "novel"), selection("index", "unknown"), selection("run", "novel"),
                       {"groups": [group], "role": "override"}, {"groups": [{**group, "gate": "auto"}]},
                       {"groups": [{**group, "command": "override"}]}, {"groups": [{**group, "cost": 0}]}):
            with self.subTest(answer=answer), self.assertRaises(ValueError):
                goals.proposal(snap, answer)
        with self.assertRaises(ValueError):
            goals.steps(self.snapshot(limit=1), selection("index", "atlas", "novel"))

    def test_catalog_budget_and_dry_run(self):
        self.assertEqual(self.catalog(advance=False)[1]["status"], "PLANNABLE")
        for values in ({"calls": 4}, {"spent": 19}, {"generated": 10}):
            self.meta(calls=0, spent=0, generated=0)
            self.meta(**values)
            with self.subTest(values=values):
                rows, state = self.catalog()
                self.assertEqual((len(rows), state["status"]), (1, "BUDGET"))
        self.assertFalse((self.pool / "objectives").exists())
        self.meta(generated=0, spent=18)
        rows, state = self.catalog()
        self.assertEqual(state["status"], "PLANNED")
        self.assertEqual(goals.load(self.state, rows[-1].split("\t")[1])["limit"], 1)

    def test_pool_pause_or_owner_prevents_publication(self):
        self.meta(mode="PAUSED")
        self.assertEqual(self.catalog()[1]["status"], "PAUSED")
        self.meta(mode="IDLE", owner="other-batch")
        self.assertEqual(self.catalog()[1]["status"], "RUNNING")
        self.meta(owner="")
        (self.pool / "pause.request").mkdir()
        self.assertEqual(self.catalog()[1]["status"], "PAUSED")
        self.assertFalse((self.pool / "objectives").exists())

    def test_pending_or_paused_plan_never_reissued(self):
        snap = self.snapshot()
        goals.freeze(self.state, snap)
        self.task(goals.row(snap), "READY")
        self.assertEqual(self.catalog()[1]["status"], "RUNNING")
        self.db.execute("UPDATE runtime SET state='PAUSED'")
        rows, state = self.catalog()
        self.assertEqual(state["status"], "PLAN_BLOCKED")
        self.assertEqual(rows[1:], [goals.row(snap)])

    def test_ledger_unlocks_next_action_without_resubmitting_children(self):
        first = self.snapshot()
        self.record(first)
        lines, history, timeline, waiting = goals.ledger(self.db, self.state, self.spec)
        self.assertFalse(waiting)
        self.assertEqual(lines, [goals.row(first)])
        self.assertEqual(history[self.token("atlas", "index")]["signals"], ["indexed"])
        self.assertEqual(timeline[0]["steps"][0]["state"], "ACCEPTED")
        rows, state = self.catalog()
        self.assertEqual(state["status"], "PLANNED")
        second = goals.load(self.state, rows[-1].split("\t")[1])
        self.assertNotEqual(second["id"], first["id"])
        self.assertEqual(second["targets"]["atlas"]["available"], ["pages"])
        self.assertEqual(second["targets"]["novel"]["available"], ["index"])
        self.assertEqual(rows[1:], [goals.row(first), goals.row(second)])
        # A stale planning result must stop the cycle, even with ample quota.
        with patch.object(goals, "snapshot", return_value=first):
            rows, state = self.catalog()
            self.assertEqual(state["status"], "STALLED")
            self.assertEqual(rows[1:], lines)

    def test_repeated_dispatch_across_distinct_plans_is_rejected(self):
        self.record(self.snapshot())
        self.units.pop("novel")
        self.record(self.snapshot())
        with self.assertRaisesRegex(ValueError, "Repeated dispatch"):
            goals.ledger(self.db, self.state, self.spec)

    def test_unverified_result_is_not_completion(self):
        self.record(self.snapshot(), passed=False)
        with self.assertRaisesRegex(ValueError, "Unverified"):
            self.catalog()

    def test_tampered_snapshots_receipts_and_child_identity(self):
        snap = self.snapshot()
        parent, child = self.record(snap)
        for path in (goals.path(self.state, snap["id"]), parent / "response.json", parent / "request.json",
                     parent / "artifact", child / "artifact", child / "context.tsv", child / "verdict"):
            with self.subTest(path=path):
                original = path.read_bytes()
                if path.suffix == ".json":
                    data = goals.read(path)
                    data["request" if path.parent == parent else "criteria"] = "changed"
                    store.publish(path, goals.encode(data))
                else:
                    path.write_bytes(original + b"x")
                with self.assertRaises(ValueError):
                    self.catalog()
                path.write_bytes(original)
        self.db.execute("UPDATE runtime SET parent='other' WHERE parent<>''")
        with self.assertRaisesRegex(ValueError, "Wrong child"):
            self.catalog()


if __name__ == "__main__":
    unittest.main(argv=[sys.argv[0]])
