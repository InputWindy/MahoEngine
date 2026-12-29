"""Offline author adapter tests. Model, browser and game are not started."""
import json
from pathlib import Path
from tempfile import TemporaryDirectory
import unittest
from unittest.mock import patch

from . import author, project as p, evidence
from .project import stage


def answer(action="SUBMIT", **kwargs):
    return dict(dict(action=action, edits=[], queries=[], needs=[], citations=[],
                     summary="工单说明", limits="预览"), **kwargs)


def change(name, text, find="", op="CREATE"):
    return dict(op=op, path=name, text=text, find=find)


def read(file, start=0, end=0, needle=""):
    return dict(file=file,start=start,end=end,needle=needle)


class Author(unittest.TestCase):
    def setUp(self):
        tmp = TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.site = Path(tmp.name).resolve()
        for folder in ("play","menu","web","Saved","studio","web/evidence","web/results"):
            (self.site/folder).mkdir()
        self.ticket = dict(id="first",path="web/index.html",goal="增加组件",title="入口",
                           acceptance="点击后展示状态",evidence=["note-1"],depends=[])
        (self.site/"web/index.html").write_text("<main></main>\n",encoding="utf8")
        (self.site/"web/state.js").write_text("// header\n"*3000+"let current = 0;\n",encoding="utf8")
        self.log = []

    def dispatch(self,*replies,previous=None):
        fake = iter(replies)
        def ask(spec):
            self.assertLess(len(spec["prompt"].encode()),author.PROMPT_LIMIT)
            self.assertTrue(spec["title"].startswith("施工 Agent"))
            self.log.append(json.loads(spec["prompt"][len(author.GUIDE):]))
            return next(fake), "field."+str(len(self.log))
        with patch.object(author,"reports",return_value={"study/observed.md":"first\nsecond\nthird"}):
            return author.work(ask,self.ticket,{"goal":"entry"},self.site,"",previous)

    def test_lead_bootstraps_empty_site_from_observations(self):
        site = self.site/"blank"
        site.mkdir()
        context = dict(bootstrap=True,architecture="small",observations={"note-1":"sample"})
        js = change("web/main.js","document.body.dataset.state = 'ok'")
        html = change("web/index.html",'<script defer src="./main.js"></script>')
        replies = iter([answer(edits=[js]),answer("READ",edits=[html]),answer(edits=[js])])
        def ask(spec):
            self.assertTrue(spec["title"].startswith("主 Agent 开工"))
            self.assertTrue(spec["prompt"].startswith(author.BOOTSTRAP))
            self.log.append(json.loads(spec["prompt"][len(author.BOOTSTRAP):]))
            return next(replies), "field."+str(len(self.log))
        with patch.object(author,"reports",return_value={}):
            result=author.work(ask,self.ticket,context,site,"")
        self.assertEqual(self.log[0]["catalog"],{})
        self.assertEqual(self.log[0]["windows"],[])
        self.assertEqual(self.log[0]["context"],context)
        self.assertEqual(self.log[0]["workspace"]["entry"],author.ENTRY)
        self.assertEqual(set(self.log[0]["workspace"]["extensions"]),author.ALLOWED)
        self.assertEqual(self.log[0]["workspace"]["contentSecurityPolicy"],author.WEB_CSP)
        self.assertIn("web/index.html",self.log[1]["error"])
        self.assertEqual(self.log[2]["staged"],["web/index.html"])
        self.assertEqual(result["action"],"SUBMIT")
        self.assertEqual(result["citations"],[])
        self.assertEqual(stage({},result["files"]),{"web/index.html":html["text"],"web/main.js":js["text"]})
        self.assertEqual(list(site.iterdir()),[])

    def test_multifile_read_edit_and_retry(self):
        responses = [
            answer("READ",queries=[read("web/state.js",needle="current"),read("study/observed.md")]),
            answer("READ",edits=[change("web/src/thing.mjs","export class Thing {")]),
            answer(edits=[change("web/src/thing.mjs","constructor(){ this.items = []; } }",op="APPEND"),
                          change("web/state.js","let current = new Thing();","let current = 0;","REPLACE")],
                   citations=[dict(file="study/observed.md",line=2,claim="second")])]
        delivery = self.dispatch(*responses)
        self.assertEqual(delivery["action"],"SUBMIT")
        self.assertEqual(delivery["tasks"],["field.1","field.2","field.3"])
        self.assertIn("let current = 0;",self.log[1]["windows"][0]["text"])
        self.assertIn("web/src/thing.mjs",self.log[2]["staged"])
        original = author.project(self.site)
        changed = stage(original,delivery["files"])
        self.assertIn("new Thing()",changed["web/state.js"])
        self.assertIn("this.items = []",changed["web/src/thing.mjs"])
        self.assertNotIn("web/src/thing.mjs",original)
        self.assertNotIn("new Thing()",original["web/state.js"])
        revised = self.dispatch(answer(edits=[change("web/src/thing.mjs","new Set()","[]","REPLACE")]),
                                previous=delivery)
        self.assertIn("new Set()",stage(original,revised["files"])["web/src/thing.mjs"])
        self.assertEqual(len(revised["files"]),2)

    def test_atomic_rejection_and_correction(self):
        x=change("web/panel.js","window.panel = true;")
        result=self.dispatch(answer(edits=[x,change("web/state.js","","header","REPLACE")]),
                             answer(edits=[x]))
        self.assertIn("3000",self.log[1]["error"])
        self.assertEqual(self.log[1]["staged"],[])
        self.assertEqual(result["files"],[dict(path=x["path"],content=x["text"])])

    def test_missing_work_is_structured(self):
        n=dict(title="准备",goal="补齐输入",reason="无法判定")
        result=self.dispatch(answer("NEEDS",needs=[n]))
        self.assertEqual((result["action"],result["needs"],result["files"]),("NEEDS",[n],[]))

    def test_no_hidden_inputs_or_external_writes(self):
        for p in ("Saved/one.js","studio/two.css","web/evidence/reference.json","play/index.html","menu/a.js",
                  "web/results/state.js","web/test-ui.js","web/secrets.json"):
            (self.site/p).write_text("FORBIDDEN",encoding="utf8")
        for field in ("password","api_key","access_token"):
            (self.site/f"web/{field}.js").write_text(f"{field} = 'FORBIDDEN'",encoding="utf8")
        self.dispatch(answer("READ",queries=[read("Saved/one.js")]),answer("BLOCK"))
        self.assertNotIn("FORBIDDEN",str(self.log))
        self.assertEqual(set(self.log[0]["catalog"]),{"web/state.js","web/index.html","study/observed.md"})
        for name in ("../a.js","web/../web/file.js","web/CON.js","/web/x.js","web/a:b.js",
                     "web/look.exe","Saved/y.js","web/test-private.js","web/a/../../h.css",
                     "web/STATE.js","web\\x.html","web///new.js","play/new.js","menu/new.js"):
            with self.subTest(name=name):
                self.assertRaises(ValueError,author.edit,self.site,author.project(self.site),[change(name,"x")])

    def test_report_reference_must_be_seen(self):
        claim=dict(file="study/observed.md",line=3,claim="third")
        submit=answer(edits=[change("web/panel.css","body { margin: 0; }")],citations=[claim])
        result=self.dispatch(submit,answer("READ",queries=[read("study/observed.md",3,3)]),submit)
        self.assertIn("study/observed.md",self.log[1]["error"])
        self.assertEqual(result["citations"],[claim])

    def test_filter_reports(self):
        state=self.site/("a"*64)
        p.put(state/"project.json",dict(id=state.name,sha256=state.name,
              entry="app.exe",title="Sample",reports=["notes/log.txt","notes/AGENTS.md"]))
        drive=self.site.drive or "X:"
        p.put(state/"package/notes/log.txt",f"first\n{drive}/test-private-file\nevent = 12\nlast\n")
        p.put(state/"package/notes/AGENTS.md","instructions")
        p.put(state/"package/extra.md","unregistered")
        with patch.object(p,"STATE",state):
            files=author.reports()
            self.assertEqual(list(files),["study/notes/log.txt"])
            actual=author.window(files,read("study/notes/log.txt"))
            self.assertEqual(actual["text"],"first\n\nevent = 12\nlast")
            self.assertEqual(actual["end"],4)
            self.assertRaises(ValueError,author.window,files,read("study/extra.md"))
            self.assertRaises(ValueError,author.window,files,read("study/notes/log.txt",needle="test-private-file"))
            p.put(state/"package/notes/log.txt","x"*30000+"needle\n"+"next")
            self.assertIn("needle",author.window(files,read("study/notes/log.txt",needle="needle"))["text"])
            self.assertEqual(author.window(files,read("study/notes/log.txt",2))["text"],"next")

    def test_large_catalog(self):
        files={f"study/reports/{i}.txt":"sample" for i in range(3000)}
        index,_=evidence.catalog(files)
        self.assertEqual(index,{evidence.INDEX:3000})
        hit=author.window(files,read(evidence.INDEX,needle="2999"))
        self.assertIn("study/reports/2999.txt",hit["text"])


if __name__=="__main__":
    unittest.main()
