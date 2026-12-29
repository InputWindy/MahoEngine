"""Optional offline integration. Real archive, controller and Chrome, simulated inputs and model."""
from contextlib import ExitStack
import json
import os
from pathlib import Path
import tempfile
from types import SimpleNamespace
import unittest
from unittest.mock import patch
import zipfile

from . import controller as c, intake, project as p, serve, prompt_assets, native


def order(key,depends):
    return dict(id=key,title=key,goal="verify input",acceptance="state changes",evidence=["o1"],
                depends=depends,path=p.ENTRY)


def scenario(name,value,selector="#text"):
    return dict(name=name,path=p.ENTRY,steps=[dict(op="fill",selector=selector,value=value),
                                            dict(op="value",selector=selector,value=value)])


@unittest.skipUnless(os.environ.get("JOURNEY_TEST_CHROME")=="1","requires headless Chrome")
class RoundTrip(unittest.TestCase):
    def exercise(self,state,title,other,report):
        with ExitStack() as scope:
            for module,key,value in [(p,"STATE",state),(serve,"STATE",state),
                                    (c,"FILE",state/"journey.json"),(serve,"INDEX",state/"journey.json")]:
                scope.enter_context(patch.object(module,key,value))
            scope.enter_context(patch.object(c.runtime,"verify_play"))
            packet=dict(projectId=state.name,session="hid-12345-1000000000000",status="complete",frames=2,
                        observations={"o1":dict(start=1,end=2,observed=title)},actions=[])
            phases=[]
            headers=prompt_assets.load()
            def ask(spec):
                prefix,_,payload=spec["prompt"].rpartition("\n")
                phase=next(k for k,v in headers.items() if v==prefix)
                phases.append(phase)
                self.assertNotIn(other,payload)
                data=json.loads(payload)
                if phase=="planning":
                    self.assertEqual(data["materials"]["project"]["title"],title)
                    self.assertEqual(data["materials"]["staticAnalysis"],[dict(file=report,excerpt=title)])
                    answer=dict(summary=title,route=["demo"],architecture="two controls",
                                tickets=[order("entry",[]),order("additional",["entry"])])
                elif phase in ("worker","bootstrap"):
                    self.assertIn(report,data["catalog"])
                    answer=dict(action="READ",edits=[],queries=[],summary=title,limits="",citations=[],needs=[])
                    if data["turn"]==1:
                        answer["queries"]=[dict(file=report,start=1,end=1,needle="")]
                    else:
                        self.assertTrue(any(w["file"]==report and w["text"]==title for w in data["windows"]))
                        edit=("CREATE",'<meta charset="utf-8"><label>'+title+'<input id="text"></label>') \
                             if phase=="bootstrap" else ("APPEND",'<input id="next">')
                        answer.update(action="SUBMIT",edits=[dict(path=p.ENTRY,op=edit[0],find="",text=edit[1])],
                                      citations=[dict(file=report,line=1,claim=title)])
                elif phase=="cases":
                    answer=dict(cases=[scenario("positive",title),scenario("control","different")]
                                if data["task"]["id"]=="entry" else [scenario("second","more","#next")])
                else:
                    self.assertEqual(phase,"decide")
                    self.assertTrue(data["checks"]["ok"],data["checks"])
                    if data["task"]["id"]=="additional":
                        self.assertTrue(data["checks"]["distinguishesPrevious"])
                        self.assertEqual(data["checks"]["regressions"],2)
                    answer=dict(decision="INTEGRATE",orders=[],limits="synthetic",reason="passed")
                native.validate(answer,spec["schema"])
                return answer,"test."+str(len(phases))
            models=SimpleNamespace(ask=ask,pool=SimpleNamespace(calls=lambda:len(phases)))
            ledger=c.plan(models,packet)
            self.assertIsNone(serve.status()["preview"])
            self.assertTrue(c.step(models,ledger))
            self.assertTrue(c.step(models,ledger))
            self.assertFalse(c.step(models,ledger))
            self.assertEqual(phases,["planning","bootstrap","bootstrap","cases","decide",
                                     "worker","worker","cases","decide"])
            self.assertEqual(serve.status()["preview"],"/"+p.ENTRY)
            self.assertEqual(serve.status()["project"]["title"],title)
            self.assertEqual([x["status"] for x in ledger["tickets"]],["INTEGRATED"]*2)
            return ledger["head"]

    def test_two_archives_and_new_projects(self):
        with tempfile.TemporaryDirectory() as d:
            root=Path(d).resolve()
            heads=[]
            for name,other,report in [("Indigo","Ochre","analysis/outline.md"),
                                      ("Ochre","Indigo","reports/data.tsv")]:
                package=root/(name+".zip")
                with zipfile.ZipFile(package,"w") as z:
                    z.writestr(name+".exe",b"MZ fixture")
                    z.writestr(report,name)
                state=intake.prepare(package,root/"projects")
                intake.verify(state)
                heads.append(self.exercise(state,name,other,"study/"+report))
                self.assertTrue((state/"pause.request").exists())
            self.assertNotEqual(*heads)
