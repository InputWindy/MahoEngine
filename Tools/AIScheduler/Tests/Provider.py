"""Offline provider contract checks. No real credentials, clients or processes."""
import http.client
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "Pool"))
import provider


PROMPT = "只核对这一条模拟输入。"
SCHEMA = {"type": "object", "properties": {"result": {"type": "string"}},
          "required": ["result"], "additionalProperties": False}
ANSWER = {"result": "模拟输出"}
MODEL = "sample-model"
KEY = "FAKE_PROVIDER_TOKEN"
TOKEN = "inert-test-value"
DETAIL = "private-response-placeholder"
USAGE = {"input_tokens": 42, "output_tokens": 8, "cached_input_tokens": 4}
COMPLETE = {"type": "turn.completed", "usage": USAGE}
TEXT = {"type": "output_text", "text": json.dumps(ANSWER, ensure_ascii=False)}


def encoded(obj):
    return json.dumps(obj, ensure_ascii=False).encode("utf-8")


def message(*parts):
    return {"type": "message", "content": list(parts)}


class ProviderTests(unittest.TestCase):
    def setUp(self):
        self.root = Path(self.enterContext(tempfile.TemporaryDirectory())).resolve()
        self.exe = self.root / "模拟 CLI.exe"
        self.exe.touch()
        # Replace the mapping itself. Never take a copy of the caller's environment.
        self.env = {}
        self.enterContext(patch.object(provider.os, "environ", self.env))
        self.https = self.enterContext(patch.object(provider.http.client, "HTTPSConnection", autospec=True))
        self.run = self.enterContext(patch.object(provider.subprocess, "run", autospec=True))
        self.conn = self.https.return_value
        self.response = self.conn.getresponse.return_value
        self.response.status = 200
        self.api = provider.Provider("openai", model=MODEL, key_env=KEY, timeout=41)
        self.cli = provider.Provider("codex", exe=self.exe, timeout=31)

    def invoke(self, instance, prompt=PROMPT):
        work = self.root / "临时 工作目录"
        work.mkdir(exist_ok=True)
        return instance.invoke(work, prompt, SCHEMA)

    def rejected(self, instance, prompt=PROMPT):
        with self.assertRaises(provider.ProviderError) as exc:
            self.invoke(instance, prompt)
        detail = str(exc.exception)
        self.assertTrue(detail)
        for private in (TOKEN, DETAIL, PROMPT):
            self.assertNotIn(private, detail)
        if instance.kind == "openai":
            self.run.assert_not_called()
        else:
            self.https.assert_not_called()
        return detail

    def finish_cli(self, *events, final=ANSWER, code=0, error=b""):
        def simulate(cmd, **kwargs):
            if final is not None:
                raw = final if isinstance(final, bytes) else encoded(final)
                Path(cmd[cmd.index("--output-last-message") + 1]).write_bytes(raw)
            output = b"\n".join(encoded(event) for event in events)
            return subprocess.CompletedProcess(cmd, code, output, error)
        self.run.side_effect = simulate

    def test_invalid_configuration_and_preflight(self):
        for args in ({"kind": "auto"}, {"kind": "openai"}, {"kind": "openai", "model": "bad model"},
                     {"kind": "openai", "model": MODEL, "key_env": "unsafe name"},
                     {"kind": "codex", "timeout": 14}, {"kind": "codex", "timeout": 241}):
            with self.subTest(args=args), self.assertRaises(ValueError):
                provider.Provider(**args)
        self.env[provider.DEFAULT_KEY] = TOKEN
        # A key under another name, even the default, cannot satisfy the configured binding.
        self.rejected(self.api)
        self.env[KEY] = " \t"
        self.rejected(self.api)
        self.env[KEY] = TOKEN
        self.rejected(provider.Provider("codex", exe=Path("relative.exe")))
        self.rejected(provider.Provider("codex", exe=self.root / "absent.exe"))
        self.rejected(self.api, "界" * 44000)
        self.rejected(self.cli, "界" * 44000)
        self.run.assert_not_called()
        self.https.assert_not_called()

    def test_api_one_https_request_and_filtered_receipt(self):
        self.env[KEY] = TOKEN
        self.response.read.return_value = encoded({
            "status": "completed", "output": [{"type": "reasoning"}, message(TEXT)],
            "usage": dict(USAGE, private=DETAIL), "metadata": {"debug": DETAIL}})
        answer, receipt = self.invoke(self.api)
        self.assertEqual(answer, ANSWER)
        self.assertEqual(receipt, {"provider": "openai", "model": MODEL, "usage": USAGE})
        self.https.assert_called_once_with("api.openai.com", timeout=41)
        self.conn.request.assert_called_once()
        args, kwargs = self.conn.request.call_args
        self.assertEqual(args, ("POST", "/v1/responses"))
        self.assertEqual(kwargs["headers"]["Authorization"], "Bearer " + TOKEN)
        self.assertEqual(kwargs["headers"]["Content-Type"], "application/json")
        self.assertNotIn(TOKEN.encode(), kwargs["body"])
        body = json.loads(kwargs["body"])
        self.assertEqual(body["input"], PROMPT)
        self.assertEqual(body["model"], MODEL)
        self.assertIs(body["store"], False)
        self.assertEqual(body["tools"], [])
        self.assertEqual(body["max_output_tokens"], 3200)
        self.assertEqual(body["text"]["format"], {"type": "json_schema", "name": "result",
                                                  "schema": SCHEMA, "strict": True})
        self.response.read.assert_called_once_with(1024 * 1024 + 1)
        self.conn.close.assert_called_once()
        self.run.assert_not_called()

    def test_api_default_binding_and_invalid_usage(self):
        self.env[provider.DEFAULT_KEY] = TOKEN
        self.response.read.return_value = encoded({
            "status": "completed", "output": [message(TEXT)],
            "usage": {"input_tokens": True, "output_tokens": -1, "cached_input_tokens": "12"}})
        _, receipt = self.invoke(provider.Provider("openai", model=MODEL))
        self.assertEqual(receipt["usage"], {})
        self.assertEqual(self.conn.request.call_args.kwargs["headers"]["Authorization"], "Bearer " + TOKEN)

    def test_api_refusal_incomplete_tool_or_ambiguous_answer(self):
        self.env[KEY] = TOKEN
        refusal = {"type": "refusal", "refusal": DETAIL}
        for status, output in (("completed", [message(refusal)]), ("incomplete", [message(TEXT)]),
                               ("completed", [{"type": "function_call", "arguments": DETAIL}, message(TEXT)]),
                               ("completed", [message(TEXT, TEXT)]), ("completed", []),
                               ("completed", [message({"type": "output_text", "text": "[]"})])):
            with self.subTest(status=status, output=output):
                self.https.reset_mock()
                self.response.read.return_value = encoded({"status": status, "output": output})
                self.rejected(self.api)
                self.conn.request.assert_called_once()
                self.conn.close.assert_called_once()

    def test_api_no_redirect_no_error_body_or_fallback(self):
        self.env[KEY] = TOKEN
        for status in (301, 401, 429, 503):
            with self.subTest(status=status):
                self.https.reset_mock()
                self.response.status = status
                self.response.read.return_value = (TOKEN + DETAIL).encode()
                self.rejected(self.api)
                self.https.assert_called_once()
                self.conn.request.assert_called_once()
                self.response.read.assert_not_called()
                self.conn.close.assert_called_once()

    def test_api_malformed_payload_is_a_sanitized_provider_error(self):
        self.env[KEY] = TOKEN
        malformed = message({"type": "output_text", "text": DETAIL + TOKEN})
        repeated = message({"type": "output_text", "text": '{"a":1,"a":2}'})
        for doc in ([], {"status": "completed", "output": [malformed]},
                    {"status": "completed", "output": [repeated]},
                    {"status": "completed", "output": [{"type": "message"}]},
                    {"status": "completed", "output": [message(TEXT)], "usage": [TOKEN]}):
            with self.subTest(doc=doc):
                self.https.reset_mock()
                self.response.read.return_value = encoded(doc)
                self.rejected(self.api)
                self.conn.request.assert_called_once()
                self.conn.close.assert_called_once()

    def test_api_transport_timeout_invalid_json_and_size(self):
        self.env[KEY] = TOKEN
        for failure in (TimeoutError(TOKEN), http.client.HTTPException(DETAIL), b"{bad",
                        b'{"status":"completed","status":"failed"}', b" " * (1024 * 1024 + 1)):
            with self.subTest(case=type(failure).__name__):
                self.https.reset_mock()
                self.response.read.side_effect = failure if isinstance(failure, Exception) else None
                self.response.read.return_value = failure
                self.rejected(self.api)
                self.conn.request.assert_called_once()
                self.conn.close.assert_called_once()

    def test_cli_private_stdin_schema_and_read_only_flags(self):
        self.finish_cli({"type": "thread.started"}, {"type": "item.completed", "item": {"type": "agent_message"}},
                        COMPLETE)
        answer, receipt = self.invoke(provider.Provider("codex", model=MODEL, exe=self.exe, timeout=31))
        self.assertEqual(answer, ANSWER)
        self.assertEqual(receipt, {"provider": "codex", "model": MODEL, "usage": USAGE})
        self.run.assert_called_once()
        args, kwargs = self.run.call_args
        cmd, = args
        work = kwargs["cwd"]
        self.assertEqual(cmd[:2], [self.exe, "exec"])
        self.assertEqual(cmd[-1], "-")
        self.assertNotIn(PROMPT, str(cmd))
        self.assertEqual(kwargs["input"], PROMPT.encode("utf-8"))
        self.assertEqual(kwargs["timeout"], 31)
        self.assertEqual(kwargs["stderr"], subprocess.PIPE)
        self.assertEqual(kwargs["stdout"], subprocess.PIPE)
        self.assertFalse(kwargs.get("shell"))
        for flag in ("--ephemeral", "--ignore-user-config", "--no-read-memories", "--no-subagents", "--json"):
            self.assertIn(flag, cmd)
        for flag, expected in (("--sandbox", "read-only"), ("--web-search", "disabled"), ("--model", MODEL),
                               ("--cd", work), ("--output-schema", work / "format.json"),
                               ("--output-last-message", work / "final.json")):
            self.assertEqual(cmd[cmd.index(flag) + 1], expected)
        self.assertEqual(json.loads((work / "format.json").read_bytes()), SCHEMA)
        self.https.assert_not_called()

    def test_cli_default_model_and_attempt_reuse(self):
        self.finish_cli(COMPLETE)
        _, receipt = self.invoke(self.cli)
        self.assertEqual(receipt["model"], "cli-default")
        self.assertNotIn("--model", self.run.call_args.args[0])
        self.rejected(self.cli)
        self.run.assert_called_once()

    def test_cli_timeout_and_exit_do_not_leak_or_switch(self):
        self.env[provider.DEFAULT_KEY] = TOKEN
        self.run.side_effect = subprocess.TimeoutExpired([DETAIL], 31, output=TOKEN.encode(), stderr=DETAIL.encode())
        self.rejected(self.cli)
        self.run.assert_called_once()
        self.finish_cli(COMPLETE, code=5, error=("os error 5 " + DETAIL + TOKEN).encode())
        with self.assertRaises(provider.ProviderError) as exc:
            self.cli.invoke(self.root, PROMPT, SCHEMA)
        self.assertNotIn(TOKEN, str(exc.exception))
        self.assertNotIn(DETAIL, str(exc.exception))
        self.assertEqual(self.run.call_count, 2)
        self.https.assert_not_called()

    def test_cli_requires_completion_and_no_tool_events(self):
        for kind in ("command_execution", "mcp_tool_call", "web_search", "file_change", "collab_tool_call"):
            with self.subTest(kind=kind):
                self.finish_cli({"type": "item.started", "item": {"type": kind}}, COMPLETE)
                work = self.root / kind
                work.mkdir()
                with self.assertRaises(provider.ProviderError):
                    self.cli.invoke(work, PROMPT, SCHEMA)
        for i, events in enumerate(([], [{"type": "turn.started"}], [{"type": "turn.failed"}, COMPLETE],
                                    [{"type": "error"}, COMPLETE], [COMPLETE, {"type": "item.completed"}])):
            with self.subTest(events=events):
                self.finish_cli(*events)
                work = self.root / str(i)
                work.mkdir()
                with self.assertRaises(provider.ProviderError):
                    self.cli.invoke(work, PROMPT, SCHEMA)
        self.https.assert_not_called()

    def test_cli_requires_bounded_object_file(self):
        for i, answer in enumerate((None, b" " * (64 * 1024 + 1), [ANSWER], DETAIL.encode(),
                                    b'{"a":1,"a":2}', b"\xff")):
            with self.subTest(index=i):
                self.finish_cli(COMPLETE, final=answer)
                work = self.root / str(i)
                work.mkdir()
                with self.assertRaises(provider.ProviderError) as exc:
                    self.cli.invoke(work, PROMPT, SCHEMA)
                self.assertNotIn(DETAIL, str(exc.exception))
        self.https.assert_not_called()

    def test_cli_malformed_event_does_not_leak(self):
        self.run.return_value = subprocess.CompletedProcess(
            [], 0, (DETAIL + TOKEN).encode() + b"\n" + encoded(COMPLETE), b"")
        self.rejected(self.cli)
        self.run.assert_called_once()


if __name__ == "__main__":
    unittest.main()
