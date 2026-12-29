"""Drive the actual command line with two unrelated, non-executable archive fixtures."""
import json
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile
import unittest
import zipfile
from . import project as p


ENTRY=p.MAHO/"Tools/AIScheduler/journey.py"


class PackageSelection(unittest.TestCase):
    def setUp(self):
        folder=tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.root=Path(folder.name).resolve()
        self.env=dict(os.environ,JOURNEY_HOME=str(self.root/"storage"),JOURNEY_STATE=str(self.root/"decoy"))

    def archive(self,name,report,text):
        target=self.root/(name+".zip")
        with zipfile.ZipFile(target,"w") as z:
            z.writestr("bin/"+name+".exe",b"MZ synthetic fixture")
            z.writestr(report,text)
        return target

    def cli(self,*args,code=0,entry=ENTRY):
        proc=subprocess.run([sys.executable,"-B","-X","utf8",entry,*args],env=self.env,
             cwd=self.root,capture_output=True,timeout=30,encoding="utf8",
             creationflags=getattr(subprocess,"CREATE_NO_WINDOW",0))
        self.assertEqual(proc.returncode,code,proc.stderr)
        return json.loads(proc.stdout.splitlines()[0]) if code==0 else proc.stderr

    def test_no_project_and_two_packages(self):
        self.assertFalse(self.cli("status")["running"])
        self.assertIn("压缩包",self.cli("check",code=2))
        path=self.archive("Aurora","analysis/objects.csv","A-only")
        first=self.cli(path)
        a=Path(first["state"])
        self.assertTrue(first["paused"])
        self.assertEqual(first["project"]["title"],"Aurora")
        self.assertEqual(first["project"]["executable"],"bin/Aurora.exe")
        self.assertEqual(self.cli("check")["project"],first["project"])
        p.put(a/"knowledge/screen-readings.json",{"private":{"1":"A only"}})
        second=self.cli("import",self.archive("远星","docs/报告.txt","B-only").as_uri())
        b=Path(second["state"])
        self.assertNotEqual(a,b)
        self.assertEqual(self.cli("status")["project"]["title"],"远星")
        self.assertFalse((b/"knowledge").exists())
        for root in (a,b):
            self.assertTrue((root/"pause.request").exists())
            self.assertFalse((root/"pool").exists())
            self.assertFalse((root/"play").exists())
            self.assertEqual(self.cli("check","--project",root.name[:12])["project"]["id"],root.name)
        self.assertEqual({x["id"] for x in self.cli("list")},{a.name,b.name})
        self.assertEqual(self.cli("journey","status",entry=p.HERE.parent.parent/"pipeline.py")["project"]["id"],b.name)
        self.assertEqual(self.cli(path)["state"],str(a))
        self.assertTrue((a/"knowledge/screen-readings.json").exists())
        self.assertFalse((self.root/"decoy").exists())
        self.cli("import",self.root/"missing.zip",code=2)
        self.assertEqual(self.cli("status")["project"]["id"],a.name)

    def test_cross_project_ledger_and_failed_resume_do_not_dispatch(self):
        saved=self.cli(self.archive("Elsewhere","analysis/report.md","demo"))
        root=Path(saved["state"])
        p.put(root/"journey.json",dict(projectId="0"*64,entry=p.ENTRY,head="1"*64,
                                      architecture="wrong",tickets=[{"title":"wrong"}]))
        self.assertIn("隔离",self.cli("status")["status"])
        self.assertIn("不匹配",self.cli("verify",code=2))
        self.assertIn("不匹配",self.cli("resume","--max-agent-calls","1",code=2))
        self.assertTrue((root/"pause.request").exists())
        self.assertFalse((root/"pool").exists())
        self.assertFalse((root/"play").exists())

    def test_active_modules_do_not_name_a_game(self):
        forbidden=re.compile(r"(?i)ra2|red[\s_-]*alert|skirmish|ra2md|republic.glory|"
                             r"1\.08\b|遭遇战|红警|红色警戒|共和国之辉|兵种|阵营|冷酷的敌人")
        sources=[ENTRY,*p.HERE.glob("*.py"),*p.HERE.glob("*.cjs"),*p.HERE.glob("*.html"),*p.HERE.glob("*.json"),
                 *(p.HERE.parent/k for k in ("hid_actions.py","hid_console.py","hid_provider.py","hid_mcp.py")),
                 *(p.HERE/"Prompts").glob("0*.md")]
        for path in sources:
            if not path.name.startswith("test_"):
                with self.subTest(file=path.name):
                    match=forbidden.search(path.read_text(encoding="utf8"))
                    self.assertIsNone(match,match.group() if match else "")

    def test_imports_do_not_activate_old_adapters(self):
        code="""from Journey import author, controller, main, play, runtime, serve
import sys
old={'contracts','field_agent','flow_pool','briefs','fullmatch','hid_guest','guest','isolated',
     'ModuleFlow.main','knowledge_flow'}
assert not old.intersection(sys.modules),old.intersection(sys.modules)
"""
        result=subprocess.run([sys.executable,"-B","-X","utf8","-c",code],cwd=p.HERE.parent,env=self.env,
                              capture_output=True,timeout=15,creationflags=getattr(subprocess,"CREATE_NO_WINDOW",0))
        self.assertEqual(result.returncode,0,result.stderr.decode("utf8","replace"))


if __name__=="__main__":
    unittest.main()
