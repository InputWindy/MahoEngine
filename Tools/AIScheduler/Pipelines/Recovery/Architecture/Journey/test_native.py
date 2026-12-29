"""Offline native dispatch tests. No game, real model or persistent project is used."""
from pathlib import Path
import os
import tempfile
import unittest
from unittest.mock import Mock, patch

from . import native, project, prompt_assets, runtime


def task(title="sample"):
    schema={"type":"object","properties":{"value":{"type":"integer"}}}
    return dict(prompt=prompt_assets.load()["worker"]+"\n{}",schema=schema,title=title)


class DispatchTests(unittest.TestCase):
    def setUp(self):
        # The native process needs the same filesystem access as its Python supervisor.
        build=project.MAHO/"Build"
        build.mkdir(exist_ok=True)
        tmp=tempfile.TemporaryDirectory(dir=build)
        self.addCleanup(tmp.cleanup)
        self.root=Path(tmp.name).resolve()
        self.state=self.root/("a"*64)
        self.other=self.root/("b"*64)
        for state in (self.state,self.other):
            project.put(state/"project.json",dict(id=state.name,sha256=state.name,title="Example",entry="demo.exe"))
        self.enterContext(patch.object(runtime,"STATE",self.state))
        self.fake=Mock()
        self.fake.invoke.return_value=({"value":1},{"provider":"fake","model":"test"})
        self.enterContext(patch.object(runtime,"provider",return_value=self.fake))

    def test_budget_and_locks_are_per_project(self):
        project.put(self.state/"play/hid-1/objective.json",{})
        with runtime.native(2) as pool:
            self.assertEqual(pool._budget(),(1,3))
            with self.assertRaises(RuntimeError), runtime.native(1):
                self.fail("duplicate reservation")
            with patch.object(runtime,"STATE",self.other), runtime.native(2) as second:
                self.assertEqual(second._budget(),(0,2))
            with self.assertRaises(StopIteration):
                (self.state/"pause.request").touch()
                runtime.Models(pool).ask(task())
        self.fake.invoke.assert_not_called()

    def test_cli_unavailable_does_not_clear_pause(self):
        stop=self.state/"pause.request"
        stop.touch()
        with patch.dict(os.environ,JOURNEY_SCHEDULER=str(self.root/"missing")):
            self.assertRaises(RuntimeError,runtime.preflight)
        self.assertTrue(stop.is_file())
        self.assertFalse((self.state/"pool").exists())

    @unittest.skipUnless(Path(os.environ.get("JOURNEY_SCHEDULER") or runtime.CLI).is_file(),"local native scheduler not built")
    def test_verified_cache_and_two_packages(self):
        with patch.dict(os.environ,JOURNEY_SCHEDULER=os.environ.get("JOURNEY_SCHEDULER") or str(runtime.CLI)):
            with runtime.native(1) as pool:
                models=runtime.Models(pool)
                answer,tid=models.ask(task())
                self.assertEqual(answer,{"value":1})
                self.assertEqual(pool.calls(),1)
                with self.assertRaisesRegex(StopIteration,"MODEL_LIMIT"):
                    models.ask(task("another"))
            with runtime.native(0) as resumed:
                self.assertEqual(runtime.Models(resumed).ask(task()),(answer,tid))
            self.fake.invoke.assert_called_once()
            sent=self.fake.invoke.call_args.args[1]
            context=self.state/"pool/attempts"/tid/"1/context.tsv"
            _,binding,skills=native.context_data(context)
            self.assertEqual(binding["project"],self.state.name)
            self.assertEqual(sent,prompt_assets.load()["field"]+"\n"+skills[native.SKILL]["content"]+"\n"+task()["prompt"])
            with patch.object(runtime,"STATE",self.other), runtime.native(1) as other:
                _,other_id=runtime.Models(other).ask(task())
                self.assertNotEqual(tid,other_id)
                self.assertEqual(runtime.calls(),1)
            self.assertEqual(runtime.calls(),1)
            (context.parent/"artifact").write_bytes(b"{}")
            with self.assertRaises(ValueError), runtime.native(1):
                self.fail("accepted modified receipt")
            self.assertEqual(self.fake.invoke.call_count,2)

    @unittest.skipUnless(Path(os.environ.get("JOURNEY_SCHEDULER") or runtime.CLI).is_file(),"local native scheduler not built")
    def test_failed_job_gets_distinct_immutable_retry(self):
        self.fake.invoke.side_effect=[({"value":True},{}),self.fake.invoke.return_value]
        with patch.dict(os.environ,JOURNEY_SCHEDULER=os.environ.get("JOURNEY_SCHEDULER") or str(runtime.CLI)):
            with runtime.native(1) as pool:
                with self.assertRaisesRegex(RuntimeError,"BLOCKED"):
                    runtime.Models(pool).ask(task())
            with runtime.native(1) as second:
                result,tid=runtime.Models(second).ask(task())
                self.assertEqual(result,{"value":1})
                self.assertEqual(second.calls(),2)
                req=project.read(self.state/"jobs"/(tid+".json"))
                self.assertNotEqual(req["retry"],tid)
                self.assertEqual(runtime.Models(second).ask(task()),(result,tid))
        self.assertEqual(self.fake.invoke.call_count,2)


if __name__=="__main__":
    unittest.main()
