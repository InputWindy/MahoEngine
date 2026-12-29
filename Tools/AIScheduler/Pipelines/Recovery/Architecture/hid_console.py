"""Immutable guest input batches and a separate, append-only player notebook."""
from hashlib import sha256
import json
import os
from pathlib import Path
import re
import tempfile
from threading import Lock
import time

import hid_actions


def need(ok, message):
    if not ok:
        raise ValueError(message)


_NOTE_LOCK = Lock()
_TEXT = {"system":120, "observed":600, "hypothesis":600, "check":600}


def _unique(pairs):
    obj = dict(pairs)
    need(len(obj) == len(pairs), "duplicate key")
    return obj


def _finding(out, row, value, seen, read_frame):
    """Bind the player's claim to delivered images and their original XWD samples."""
    if isinstance(value, str):
        need(len(value) <= 16384, "oversize finding")
        value = json.loads(value, object_pairs_hook=_unique)
    need(type(value) is dict and set(value) == {"start", "end", *_TEXT}, "invalid fields")
    n, start, end = row["index"], value["start"], value["end"]
    need(type(start) is int and type(end) is int and 1 <= start < end <= n, "invalid range")
    note = dict(frame=n, start=start, end=end)
    for key, limit in _TEXT.items():
        text = value[key]
        need(type(text) is str and text.isprintable() and 0 < len(text.strip()) <= limit
             and not re.search(r"[\\/]|(?:^|\s)[a-zA-Z]:", text), "invalid finding text")
        note[key] = text.strip()
    indices = {start, end, n}
    need(seen and indices <= seen.keys(), "unseen evidence")
    log = out / "frames.jsonl"
    need(log.resolve(strict=True) == log and log.is_file(), "invalid frame log")
    frames = [json.loads(line, object_pairs_hook=_unique) for line in log.read_bytes().splitlines()]
    need(len(frames) == n and frames[-1]["sha256"] == row["sha256"], "current frame mismatch")
    for i in indices:
        frame = frames[i-1]
        need(type(frame["index"]) is int and frame["index"] == i, "frame mismatch")
        png = out / f"frame-{i:03d}.png"
        need(png.resolve(strict=True) == png and png.is_file()
             and sha256(png.read_bytes()).hexdigest() == seen[i], "image changed")
        raw = read_frame(out / "display.xwd", i, n)
        need(sha256(raw).hexdigest() == frame["sha256"], "sample changed")
    note.update(startSha256=frames[start-1]["sha256"], endSha256=frames[end-1]["sha256"])
    return note


def _record(out, row, value, seen, read_frame):
    note = _finding(out, row, value, seen, read_frame)
    path = out / "player-findings.jsonl"
    line = json.dumps(note, ensure_ascii=False, separators=(",", ":")).encode("utf8") + b"\n"
    with _NOTE_LOCK:
        need(path.resolve() == path and not path.is_symlink(), "invalid notebook")
        if path.exists():
            need(path.is_file() and path.stat().st_nlink == 1, "invalid notebook")
            with path.open("rb") as stream:
                for previous in stream:
                    old = json.loads(previous)
                    need(previous.endswith(b"\n") and any(old[k] != note[k] for k in note if k != "frame"),
                         "duplicate finding or truncated notebook")
        with path.open("ab") as stream:
            stream.write(line)


def _batch(row, order):
    n = row["index"]
    need(type(order["frame"]) is int and order["frame"] == n, "stale input")
    goal = order["goal"]
    need(type(goal) is str and 0 < len(goal.strip()) <= 120 and goal.isprintable(), "bad goal")
    hid_actions.encode(order["actions"])
    return dict(frame=n, sha256=row["sha256"], goal=goal, actions=order["actions"])


def _submit(out, batch):
    path = out / f"input-{batch['frame']:03d}.json"
    # Readers never see a partial order. Two simultaneous tool calls cannot overwrite one another.
    with tempfile.NamedTemporaryFile(dir=out, mode="w", encoding="utf8", delete=False) as f:
        tmp = Path(f.name)
        json.dump(batch, f, ensure_ascii=False)
    try:
        os.link(tmp, path)
    except FileExistsError:
        return False
    finally:
        tmp.unlink(missing_ok=True)
    return True


def exchange(name, order, timeout=120, *, seen=None, base, read_frame):
    need(re.fullmatch(r"hid-\d+-\d+", name), "invalid session")
    need(callable(read_frame), "frame reader required")
    out = base / name
    need(out.resolve(strict=True) == out and out.is_dir(), "invalid session folder")
    deadline = time.monotonic() + timeout
    feedback = {}
    while True:
        row = json.loads((out/"status.json").read_bytes())
        n = row["index"]
        image = str(out/f"frame-{n:03d}.png")
        if (out/"player-offline").exists() or (out/"closed").exists():
            return dict(frame=n, status="failed", **feedback)
        if order is not None:
            if (type(order["frame"]) is not int or order["frame"] != n
                    or (out/f"input-{n:03d}.json").exists()):
                return dict(frame=n, status="stale")
            batch = None if row.get("terminal") or set(order)=={"frame","finding"} else _batch(row, order)
            if "finding" in order:
                try:
                    _record(out, row, order["finding"], seen, read_frame)
                    feedback["finding"] = "saved"
                except (ValueError, OSError, TypeError, KeyError, RecursionError):
                    # A rejected note must not cancel, repeat or reorder valid guest inputs.
                    feedback["finding"] = "rejected"
            if batch is not None and not _submit(out, batch):
                return dict(frame=n, status="stale", **feedback)
            order = None
        if row.get("terminal"):
            return dict(frame=n, image=image, status="ended", **feedback)
        if not (out/f"input-{n:03d}.json").exists():
            return dict(frame=n, image=image, status="ready", **feedback)
        if time.monotonic() >= deadline:
            return dict(frame=n, status="pending", **feedback)
        time.sleep(.12)
