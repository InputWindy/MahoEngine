"""Immutable Journey instructions. Only the data after the final newline varies per job."""
from hashlib import sha256
import json
from pathlib import Path


ROOT = Path(__file__).resolve().parent / "Prompts"
# User-frozen code assets. Never regenerate these pins as part of execution or a test.
PINS = {
    "01-project.md": "5f9db7d9d085b40abeb938dd5f88765e5f4cb6e492854e3b35b3b067281a0bdd",
    "02-lead.md": "f9633d99acd979a300611b64d4b3cec4e2e597de5494895f9951d2528da1e9f8",
    "03-worker.md": "f988b4da786219c7b3505c0ab9f9f53f9a5187449c39266912dca1a67f038bae",
}


def load():
    """Read the pinned Markdown, keeping prompt newlines and ignoring paragraph spacing."""
    sections = {}
    for name, expected in PINS.items():
        path = ROOT / name
        try:
            raw = path.read_bytes().replace(b"\r\n", b"\n")
        except OSError as exc:
            raise ValueError(f"无法读取已冻结的提示词 {name}") from exc
        if path.resolve() != path or sha256(raw).hexdigest() != expected:
            raise ValueError(f"已冻结的提示词 {name} 发生变化，停止派发")
        for section in raw.decode("utf8").split("\n## ")[1:]:
            title, body = section.split("\n\n", 1)
            sections[title] = body.rstrip("\n").replace("\n\n", "")
    goal = sections["项目目标"] + "\n"
    protocol = "\n" + goal + sections["施工协议（首单建项和模块施工共用）"]
    return {
        "planning": goal + sections["规划与派单"],
        "extend": goal + sections["增量规划"],
        "cases": goal + sections["设计验收场景"],
        "decide": goal + sections["验收裁决"],
        "bootstrap": sections["首单建项"] + protocol,
        "worker": sections["模块施工"] + protocol,
        "play": sections["隔离试玩"],
        "field": sections["调度器前置说明"],
    }


def player(batches):
    return load()["play"].replace("{{batches}}", str(batches))


def check_request(prompt):
    """Check the final instructions even if a caller added text after rendering."""
    text, _, data = prompt.rpartition("\n")
    frozen = load()
    if not any(text == frozen[key] for key in ("planning","extend","cases","decide","bootstrap","worker")):
        raise ValueError("派发内容与已冻结的提示词不一致")
    if not isinstance(json.loads(data), dict):
        raise ValueError("提示词后只允许追加任务数据对象")
    return frozen["field"]
