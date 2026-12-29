"""No external calls. Verify the frozen instructions and the final provider boundary."""
import hashlib
import json
from pathlib import Path
import tempfile
import unittest
from unittest.mock import Mock, patch

import hid_mcp
from . import author, lead, main, native, prompt_assets as assets, runtime


# Pinned generic project, process-only roles and shared scheduler header.
BASELINE = {
    "planning": "5046d8a20cf115b0e1ae868a9b7a741dd36d37e63d4a5b2767c6086bc0aed24e",
    "extend": "60ac6245bdff4eab75b4dcac97f7d5bb9c494b5438258eaf788a1121de595e22",
    "cases": "09f637844485814a2869a533109709aef1a182c86983f24e8d1810175b5c8699",
    "decide": "9aa73138557d1f3bbbb6442206c38b8aa82f60b1691d7f299dec144b7f77733d",
    "play": "5011e961989c8494a37306931a919085023db716ce3e6c29e4cf623859882383",
    "field": "a3e37e958af6e078ccabfcd60ab19934e56834c599b1b7752a9a214a5209d0c9",
    "worker": "bdb90b5112d17d7d11cb784eee98e13758700d9eda646becad9a04fa13abb115",
    "bootstrap": "9fbe75e16351ec2f0126696b1b5b7d50dfc23f136071730ff49e1de5c5db20b3",
}


class FrozenPrompts(unittest.TestCase):
    def test_role_assets_do_not_select_game_mode_or_web_stack(self):
        for name,body in assets.load().items():
            with self.subTest(name=name):
                self.assertNotRegex(body,r"(?i:ra2|red alert|web/|\.html|#screen|\bcss\b|\bCSP\b)|1\.08|红警|遭遇战|局内|对局|计费|阵营|兵种|战场|实局")

    def test_entry_and_tool_capabilities_are_data(self):
        for entry in ("demo/start.html","other/launch.html"):
            s=lead.cases({"id":"test"},{"entry":entry},{})
            text,_,raw=s["prompt"].rpartition("\n")
            data=json.loads(raw)
            self.assertNotIn(entry,text)
            self.assertEqual(data["context"]["entry"],entry)
            self.assertEqual(data["driver"]["actions"],list(lead.ACTIONS))
            self.assertEqual(data["driver"]["assertions"],list(lead.ASSERTIONS))

    def test_same_instructions_at_all_call_sites(self):
        packet = dict(observations={}, session="session", frames=1, actions=[])
        state = dict(architecture="example", route=[], tickets=[])
        order = dict(id="example")
        jobs = {
            "planning": lead.planning(packet, {}),
            "extend": lead.extend(state, packet, "sample"),
            "cases": lead.cases(order, {}, {}, None),
            "decide": lead.decide(order, {}, {}, {}, {}, []),
            "worker": author.task("worker", author.GUIDE, order, author.RESPONSE),
            "bootstrap": author.task("lead", author.BOOTSTRAP, order, author.RESPONSE),
        }
        for phase, spec in jobs.items():
            with self.subTest(phase=phase):
                assets.check_request(spec["prompt"])
                text, _, data = spec["prompt"].rpartition("\n")
                self.assertIsInstance(json.loads(data), dict)
                self.assertEqual(hashlib.sha256(text.encode()).hexdigest(), BASELINE[phase])
        self.assertIn(hid_mcp.FINDING_GUIDE, assets.player(60))
        self.assertEqual(hashlib.sha256(assets.player(60).encode()).hexdigest(), BASELINE["play"])
        self.assertEqual(assets.player(8), assets.player(60).replace("60", "8"))

    def test_actual_provider_prefix_and_skill_order(self):
        header = assets.load()["field"]
        self.assertEqual(hashlib.sha256(header.encode()).hexdigest(), BASELINE["field"])
        self.assertIn("压缩包地址",header)
        for key in ("planning","extend","cases","decide","bootstrap","worker"):
            with self.subTest(key=key):
                job = dict(preamble=header,prompt=assets.load()[key]+"\n{}", schema={})
                fake = Mock()
                fake.invoke.return_value = ({}, {})
                context = Path("fake/1/context.tsv")
                skill = "SKILL\nsecond line"
                job["skill"] = hashlib.sha256(skill.encode()).hexdigest()
                with patch.object(native, "context_data", return_value=(job, {}, {native.SKILL:{"content":skill}})), \
                     patch.object(native, "read", return_value={}), patch.object(native, "publish"):
                    native.inference(context, fake)
                sent = header+"\n"+skill+"\n"+job["prompt"]
                fake.invoke.assert_called_once_with(context.parent/"work", sent, {})
                self.assertNotRegex(sent,r"1\.08|遭遇战|红警|(?i:ra2)")
                self.assertEqual(sent.count(header),1)

    def test_preamble_bound_to_new_job_and_cache_identity(self):
        job = dict(title="example",prompt=author.GUIDE+"\n{}",schema={})
        pool = Mock(project_id="a"*64,skill=hashlib.sha256(b"SKILL").hexdigest())
        pool.ask.side_effect = StopIteration("offline")
        with tempfile.TemporaryDirectory() as d, patch.object(runtime,"STATE",Path(d)):
            with self.assertRaises(StopIteration):
                runtime.Models(pool).ask(job)
            bound, = pool.ask.call_args.args
            self.assertEqual(bound["preamble"],assets.load()["field"])
            self.assertNotEqual(native.task_id(bound),native.task_id(job))
            self.assertNotEqual(native.task_id(bound),native.task_id(dict(bound,preamble="changed")))
            self.assertNotIn("preamble",job)
            fake = Mock()
            for bad,body in [(dict(bound,preamble="changed"),"SKILL"),(bound,"changed")]:
                with patch.object(native,"context_data",return_value=(bad,{},{native.SKILL:{"content":body}})), \
                     patch.object(native,"read",return_value={}):
                    with self.assertRaises(ValueError):
                        native.inference(Path("fake/1/context.tsv"),fake)
            fake.invoke.assert_not_called()

    def test_no_extra_role_instructions(self):
        with self.assertRaises(ValueError):
            assets.check_request("additional instruction\n" + author.GUIDE + "\n{}")
        with self.assertRaises(ValueError):
            assets.check_request(author.GUIDE + "\n{} extra")
        with self.assertRaises(ValueError):
            assets.check_request(author.GUIDE + "\n[]")
        assets.check_request(author.GUIDE + "\n" + json.dumps({"task":"new\ndata"}))

    def test_change_blocks_dispatch_and_does_not_clear_pause(self):
        with tempfile.TemporaryDirectory() as d:
            root = Path(d).resolve()
            for name in assets.PINS:
                (root/name).write_bytes((assets.ROOT/name).read_bytes().replace(b"\r\n",b"\n").replace(b"\n",b"\r\n"))
            pool = Mock()
            stop = root/"pause.request"
            with patch.object(assets,"ROOT",root), patch.object(main.p,"STATE",root), \
                 patch.object(main,"LIVE",root/"service.json"), patch.object(main,"STOP",stop), \
                 patch.object(runtime,"STATE",root):
                assets.load()
                for name in assets.PINS:
                    path = root/name
                    raw = path.read_bytes()
                    path.write_bytes(raw+b"changed")
                    with self.assertRaisesRegex(ValueError, name):
                        runtime.Models(pool).ask(dict(prompt=author.GUIDE+"\n{}"))
                    pool.ask.assert_not_called()
                    path.unlink()
                    stop.touch()
                    with self.assertRaisesRegex(ValueError, name):
                        main.supervise(Mock(action="resume"))
                    self.assertTrue(stop.exists())
                    self.assertFalse(main.p.read(root/"service.json")["running"])
                    stop.unlink()
                    path.write_bytes(raw)


if __name__ == "__main__":
    unittest.main()
