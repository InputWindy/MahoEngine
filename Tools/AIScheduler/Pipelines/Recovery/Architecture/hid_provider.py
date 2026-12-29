"""One isolated CLI turn per guest. No previous match or project context."""
import json
from pathlib import Path
import re
import subprocess
import sys
import tempfile
from threading import Thread
import time


DISABLED = (
    "shell_tool unified_exec incremental_exec_tools shell_snapshot code_mode code_mode_only "
    "apps plugins remote_plugin computer_use in_app_browser browser_use browser_use_external "
    "image_generation view_image hooks multi_agent multi_agent_v2 memories external_agent_memory_import "
    "skill_mcp_dependency_install mcp_connection_sharing mcp_shared_repl_cwd mcp_lazy_stdio_startup "
    "tool_suggest workspace_dependencies in_app_local_automation goals"
).split()


def _command(provider, work, name, *, server=None, state=None):
    # String arrays and quoted paths are valid TOML. Never concatenate a shell command.
    server = server or Path(__file__).resolve().with_name("hid_mcp.py")
    args = ["-B", "-X", "utf8", "-u", str(server), name]
    env = (",env={JOURNEY_STATE="+json.dumps(str(state),ensure_ascii=False)+"}"
           if state is not None else "")
    mcp = ("mcp_servers={guest={command=" + json.dumps(sys.executable, ensure_ascii=False)
           + env
           + ",args=" + json.dumps(args, ensure_ascii=False)
           + ',enabled_tools=["play"],tools.play.approval_mode="approve",required=true,'
           + 'startup_timeout_sec=30,tool_timeout_sec=180}}')
    cmd = [str(provider.exe), "exec", "--sandbox", "read-only", "--ignore-user-config",
           "--cd", str(work), "--skip-git-repo-check", "--ephemeral", "--web-search", "disabled",
           "--no-read-memories", "--no-subagents", "--effort", "low", "--json",
           "--output-last-message", str(work / "final.md"), "--enable", "skip_host_skill_discovery",
           "-c", "project_doc_max_bytes=0", "-c", mcp]
    for feature in DISABLED:
        cmd.extend(["--disable", feature])
    if provider.model:
        cmd.extend(["--model", provider.model])
    return cmd + ["-"]


def _diagnose(line):
    # Keep only known categories. CLI output can contain local paths, request data and images.
    line = line.lower()
    for hint, reason in (
        ("os error 5", "access denied"), ("untrusted", "workspace untrusted"),
        ("not trusted", "workspace untrusted"), ("unexpected argument", "unsupported CLI option"),
        ("unknown feature", "unsupported CLI feature"), ("401", "authentication"),
        ("429", "rate limit"), ("usage limit", "usage limit"), ("timed out", "timeout"),
        ("mcp", "MCP startup or transport"), ("error loading config", "CLI configuration"),
    ):
        if hint in line:
            return reason
    return ""


def _events(pipe, state):
    try:
        while line := pipe.readline(16 * 1024 * 1024):
            if not line.strip():
                continue
            event = json.loads(line)
            kind = event["type"]
            if kind == "turn.completed":
                state["usage"] = {k:v for k,v in (event.get("usage") or {}).items()
                                  if k in ("input_tokens", "output_tokens", "cached_input_tokens")
                                  and type(v) is int and v >= 0}
                state["complete"] = True
            elif kind == "turn.failed":
                state["failure"] = _diagnose(str(event.get("error"))) or "turn failed"
                return
            elif kind == "error":
                state["detail"] = _diagnose(str(event.get("message"))) or "CLI error"
            elif kind.startswith("item."):
                item = event["item"]
                if item["type"] in ("agent_message", "reasoning", "todo_list"):
                    continue
                if item["type"] == "error" and item.get("severity") == "warning":
                    continue
                # This CLI emits a code-mode wrapper around MCP calls. It is
                # not a shell command and never counts as a player input.
                if item["type"] == "tool_call" and item.get("tool") in ("exec","wait"):
                    continue
                if (item["type"], item.get("server"), item.get("tool")) != ("mcp_tool_call", "guest", "play"):
                    state["failure"] = "unexpected tool activity"
                    return
                if kind == "item.started":
                    state["attempts"] += 1
                if kind == "item.completed":
                    result = item.get("result") or {}
                    if (item.get("status") == "completed" and not item.get("error")
                            and not result.get("is_error") and not result.get("isError")):
                        state["tools"] += 1
                    else:
                        state["detail"] = "guest play failed"
    except (ValueError, KeyError, TypeError, AttributeError, RecursionError, OSError):
        state["failure"] = "invalid CLI event"


def _errors(pipe, state):
    while line := pipe.readline(8192):
        detail = _diagnose(line.decode("utf8", "replace"))
        if detail:
            state["detail"] = detail


def _execute(cmd, work, stop, seconds, state, publish, prompt):
    deadline = time.monotonic() + seconds
    with subprocess.Popen(cmd, cwd=work, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                          stderr=subprocess.PIPE, creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0)) as child:
        readers = [Thread(target=fn, args=(pipe, state), daemon=True)
                   for fn,pipe in ((_events, child.stdout), (_errors, child.stderr))]
        try:
            for reader in readers:
                reader.start()
            if stop.exists():
                raise InterruptedError("player stopped")
            child.stdin.write(prompt.encode("utf8"))
            child.stdin.close()
            last = None
            while child.poll() is None:
                if stop.exists():
                    raise InterruptedError("player stopped")
                if time.monotonic() >= deadline:
                    raise TimeoutError("player timeout")
                if state.get("failure"):
                    raise RuntimeError(state["failure"])
                now = (state["tools"], state["attempts"], state.get("detail"))
                if now != last:
                    publish("running", state.get("detail", ""))
                    last = now
                time.sleep(0.2)
        finally:
            if child.poll() is None:
                child.kill()
            child.wait()
            for reader in readers:
                if reader.ident is not None:
                    reader.join()
        if stop.exists():
            raise InterruptedError("player stopped")
        if state.get("failure"):
            raise RuntimeError(state["failure"])
        if child.returncode or not state.get("complete") or not state["tools"]:
            msg = "missing completion" if not state.get("complete") else "no successful guest input tool call"
            if child.returncode:
                msg = f"CLI exit {child.returncode}"
            raise RuntimeError(msg + " " + state.get("detail", ""))


def run_session(provider, out, stop, *, seconds, base, command, prompt):
    """Block until the player's single turn ends. A claimed game is never replayed."""
    out = Path(out)
    if isinstance(stop, str):
        stop = Path(stop)
    if provider.kind != "codex" or not 0 < seconds <= 86400:
        raise ValueError("expected a bounded Codex CLI session")
    if (not re.fullmatch(r"hid-[0-9]{5,12}-[0-9]{13}", out.name) or out.parent != base
            or not out.is_dir() or out.resolve() != out):
        raise ValueError("invalid match directory")
    if stop.exists():
        raise InterruptedError("player stopped")
    provider.preflight()
    path, report = out / "player-receipt.json", out / "independent.md"
    if report.exists() or report.is_symlink():
        raise RuntimeError("match already has a report")
    try:
        path.touch(exist_ok=False)
    except FileExistsError:
        raise RuntimeError("player already dispatched") from None
    state = dict(tools=0, attempts=0, usage={})

    def publish(status, diagnostic):
        receipt = dict(provider="codex", model=provider.model or "cli-default", usage=state["usage"],
                       tools=state["tools"], attempts=state["attempts"], status=status, diagnostic=diagnostic,
                       report=report.name if status=="completed" else None)
        tmp = path.with_suffix(".tmp")
        with tmp.open("x", encoding="utf8") as stream:
            json.dump(receipt, stream, ensure_ascii=False)
        # An observer can have the previous receipt open briefly on Windows.
        try:
            for attempt in range(6):
                try:
                    tmp.replace(path)
                    break
                except PermissionError:
                    if attempt == 5:
                        raise
                    time.sleep(.05)
        finally:
            tmp.unlink(missing_ok=True)
        return receipt

    try:
        publish("starting", "")
        with tempfile.TemporaryDirectory(prefix="guest-player-") as folder:
            work = Path(folder).resolve()
            _execute(command(provider, work, out.name), work, stop, seconds, state, publish, prompt)
            answer = work / "final.md"
            if not answer.is_file() or answer.is_symlink() or not 0 < answer.stat().st_size <= 128*1024:
                raise RuntimeError("missing or invalid player report")
            content = answer.read_bytes()
            if not content.decode("utf8").strip():
                raise RuntimeError("empty player report")
            with report.open("xb") as stream:
                stream.write(content)
        return publish("completed", "")
    except (InterruptedError, TimeoutError) as exc:
        publish("stopped" if isinstance(exc, InterruptedError) else "timeout", str(exc))
        raise
    except RuntimeError as exc:
        publish("failed", str(exc))
        raise
    except (OSError, UnicodeError) as exc:
        detail = state.get("detail") or type(exc).__name__
        publish("failed", detail)
        raise RuntimeError(detail) from None
