"""No real model, game or network in these tests."""
from pathlib import Path
import tempfile
import unittest
from unittest.mock import patch
from types import SimpleNamespace
import json
from . import controller as c,lead,project as p


def item(key,*deps):
    return dict(id=key,title=key,goal=key,acceptance="observe",depends=list(deps),
                evidence=["o1"],path=p.ENTRY)


def suite():
    return [dict(path=p.ENTRY,name="sample",steps=[
        dict(op="click",selector="#button",value=""),
        dict(op="visible",selector=".output",value="")])]


class Workflow(unittest.TestCase):
    def test_prerequisite_for_later_observation_does_not_revalidate_previous_sessions(self):
        first=lead.create_order(dict(item("first"),evidence=["previous"]))
        later=lead.create_order(item("later","first"))
        graph=lead.repair_graph([first,later],later,[item("bridge","first")],{"o1"})
        self.assertEqual(graph[2]["depends"],["first","bridge"])
        self.assertRaises(ValueError,lead.repair_graph,[first,later],later,
                          [dict(item("wrong"),evidence=["previous"])],{"o1"})

    def test_old_delivery_cannot_replace_new_prerequisite(self):
        with tempfile.TemporaryDirectory() as folder, patch.object(c.runtime,"work",return_value={}) as work, \
                patch.object(c,"context",return_value={}):
            t=lead.create_order(item("build"))
            t.update(history=[dict(before="old")],attempts=2,feedback="new upstream")
            job=Path(folder)/"2"
            p.put(job.parent/"1/delivery.json",dict(files=["stale"]))
            c.submit(SimpleNamespace(ask=None),dict(head="new"),t,None,None,job)
            self.assertIsNone(work.call_args.args[-1])
            self.assertEqual(work.call_args.args[-2],"new upstream")

    def test_prerequisite_insertion(self):
        a,b=map(lead.create_order,[item("a"),item("b","a")])
        graph=lead.repair_graph([a,b],a,[item("missing"),item("bridge","missing")],{"o1"})
        self.assertEqual(lead.ready(graph)["id"],"missing")
        graph[0]["status"]="INTEGRATED"
        self.assertEqual(lead.ready(graph)["id"],"bridge")
        graph[1]["status"]="INTEGRATED"
        self.assertEqual(lead.ready(graph)["id"],"a")
        graph[2]["status"]="BLOCKED"
        self.assertIsNone(lead.ready(graph))

    def test_cycle_and_unknown_evidence(self):
        a=lead.create_order(item("a"))
        for addition in [item("new","a"),item("a"),dict(item("b"),evidence=["x"])]:
            self.assertRaises(ValueError,lead.repair_graph,[a],a,[addition],{"o1"})

    def test_worker_cannot_touch_control_plane(self):
        for key in ["../web.html","web/../run.js","web/con.js","web/escape.py","play/index.html",
                    "menu/menu.js","web/A.CSS",(Path.cwd()/"web/run.js").as_posix(),"a.json","web/.htaccess","web//new.js"]:
            self.assertFalse(p.valid(key),key)
        base={"web/app.js":"app"}
        updated=p.stage(base,[dict(path="web/pkg/extra.mjs",content="export class State {}")])
        self.assertNotEqual(updated,base)
        self.assertNotIn("web/pkg/extra.mjs",base)
        self.assertRaises(ValueError,p.stage,base,[dict(path="web/APP.js",content="changed")])

    def test_isolated_tree_changes_detected(self):
        with tempfile.TemporaryDirectory() as d,patch.object(p,"STATE",Path(d).resolve()):
            site=p.tree({"web/x.js":"ok"})
            self.assertEqual(p.checkout(site.name)[0],site)
            (site/"web/x.js").write_text("altered")
            self.assertRaises(ValueError,p.checkout,site.name)
            empty=p.tree({})
            empty.rmdir()
            self.assertRaises(ValueError,p.checkout,empty.name)

    def test_lead_starts_from_nothing_and_retains_evidence(self):
        with tempfile.TemporaryDirectory() as d,patch.object(p,"STATE",Path(d).resolve()/("e"*64)), \
                patch.object(c,"FILE",p.STATE/"journey.json"),patch.object(c.runtime,"verify_play") as verify:
            p.put(p.STATE/"project.json",dict(id=p.STATE.name,sha256=p.STATE.name,title="Example",
                                            entry="app.exe",reports=["notes.md"]))
            p.put(p.STATE/"package/notes.md","package sample")
            f=dict(projectId=p.STATE.name,session="hid-1",status="complete",frames=4,observations={
                   "o1":dict(start=1,end=4,observed="seen in guest")},actions=[])
            p.put(p.STATE/"play/hid-1/observations.json",f)
            p.put(p.STATE/"knowledge/screen-readings.json",{"run":{"3":{"page":"start"}}})
            def ask(spec):
                payload=json.loads(spec["prompt"].rsplit("\n",1)[1])
                self.assertEqual(payload["files"],[])
                self.assertEqual(payload["materials"]["staticAnalysis"],[dict(file="study/notes.md",excerpt="package sample")])
                self.assertNotIn("entryBridge",payload)
                self.assertEqual(payload["observations"]["hid-1.o1"]["reading"],"seen in guest")
                self.assertIn("run.3",payload["observations"])
                return dict(route=["go"],summary="start",architecture="design",
                            tickets=[item("one"),item("two","one")]),"lead"
            state=c.plan(SimpleNamespace(ask=ask,pool=SimpleNamespace(calls=lambda:1)),dict(f,session="hid-2"))
            self.assertEqual(verify.call_count,2)
            self.assertEqual(state["projectId"],p.STATE.name)
            self.assertEqual(state["base"],state["head"])
            self.assertEqual(p.checkout(state["head"])[1],{})
            self.assertEqual(p.assets(),{})
            self.assertEqual(state["checks"],[])
            self.assertEqual(state["sessions"],["hid-1","hid-2"])
            source=c.study_for(state,state["tickets"][0])
            context=c.context(state,source,state["tickets"][0])
            self.assertTrue(context["bootstrap"])
            self.assertEqual(context["architecture"],"design")
            self.assertEqual(state["tickets"][1]["status"],"WAITING")

    def test_first_release_has_no_previous_site(self):
        examples=suite()+[dict(suite()[0],name="negative",steps=[dict(op="key",selector="#b",value="Escape"),
                dict(op="hidden",selector=".output",value="")])]
        with patch.object(c,"run_cases",side_effect=[[dict(ok=True),dict(ok=True)],[]]) as run:
            result=c.evaluate("new",None,examples,[])
            self.assertTrue(result["ok"])
            self.assertIsNone(result["distinguishesPrevious"])
            self.assertTrue(all(k.args[0]=="new" for k in run.call_args_list))
        self.assertRaises(ValueError,c.evaluate,"new",None,suite(),[])
        self.assertRaises(ValueError,c.evaluate,"new",None,examples,suite())

    def test_lead_requires_new_entry_and_prerequisite(self):
        for jobs in [[dict(item("one"),path="play/menu.html")],[item("one"),item("two")]]:
            self.assertRaises(ValueError,lead.validate_project,dict(architecture="new",tickets=jobs),{"o1"})

    def test_root_required(self):
        valid=suite()
        lead.validate_cases(valid)
        valid[0]["path"]="play/index.html"
        self.assertRaises(ValueError,lead.validate_cases,valid)

    def test_unchanged_or_regression_is_rejected(self):
        ok=[dict(ok=True,name="x",error="")]
        bad=[dict(ok=False,name="x",error="changed")]
        for runs,expected in [([ok,ok,ok],False),([ok,bad,bad],False),([ok,bad,ok],True)]:
            with patch.object(c,"run_cases",side_effect=runs):
                self.assertIs(c.evaluate("new","old",suite(),suite())["ok"],expected)

    def test_bad_approval_cannot_publish(self):
        t=dict(lead.create_order(item("a")),attempts=1)
        state=dict(tickets=[t],head="previous",checks=[])
        decision=dict(decision="INTEGRATE",reason="approved",limits="")
        with patch.object(c,"save"):
            c.finish(state,t,{},dict(action="SUBMIT",summary="code"),Path("new"),
                     dict(ok=False),decision,"lead")
        self.assertEqual(state["head"],"previous")
        self.assertEqual(t["status"],"REWORK")

    def test_live_state_does_not_depend_on_old_graph(self):
        import sys
        self.assertFalse(any(k in sys.modules for k in ("ModuleFlow.main","ModuleFlow.plan","knowledge_flow")))

if __name__=="__main__":
    unittest.main()
