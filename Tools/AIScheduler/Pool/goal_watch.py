"""Bounded standby for a single pool supervisor. The heartbeat is advisory only."""
from collections.abc import Callable
from datetime import datetime, timezone
import json
import math
import os
from pathlib import Path
import time

from store import publish, unique_object


_POLL = 2.0
_REFRESH = 10.0
_STALE = 30.0


def _utc(seconds):
    return datetime.fromtimestamp(seconds, timezone.utc).isoformat().replace("+00:00", "Z")


def _read(path):
    if path.is_symlink() or not path.is_file():
        return None
    with path.open("rb") as stream:
        raw = stream.read(2049)
    return raw if len(raw) <= 2048 else None


def status(state: Path) -> dict | None:
    """Read a recent heartbeat without reviving or deleting a crashed writer's file."""
    pool = state / "pool"
    try:
        if (pool / "pause.request").exists():
            return None
        raw = _read(pool / "standby.json")
        if not raw:
            return None
        doc = json.loads(raw, object_pairs_hook=unique_object)
        if type(doc) is not dict or type(doc.get("pid")) is not int or doc["pid"] <= 0:
            return None
        times = [doc[name] for name in ("updated", "nextCheck", "deadline")]
        if not all(isinstance(t, str) and t.endswith("Z") for t in times):
            return None
        updated, next_check, deadline = (datetime.fromisoformat(t).timestamp() for t in times)
        now = time.time()
        if updated <= next_check <= deadline and updated <= now < min(deadline, updated + _STALE):
            return doc
    except (OSError, LookupError, ValueError, TypeError, OverflowError, RecursionError):
        pass
    return None


def wait(state: Path, delay: float, ready: Callable[[], bool], interval=60) -> bool:
    """Poll for a new planning opportunity after each interval, until paused or expired.

    The caller owns the supervisor lock and supplies a quick, synchronous check.
    Only display timestamps use wall time. An overdue check never starts a burst
    of catch-up polls, and a late positive result cannot reopen a closed window.
    """
    if not math.isfinite(delay) or not math.isfinite(interval) or interval <= 0:
        raise ValueError("Expected finite standby times and a positive check interval")
    pool = state / "pool"
    pause, heartbeat = pool / "pause.request", pool / "standby.json"
    if delay <= 0 or pause.exists():
        return False
    pool.mkdir(parents=True, exist_ok=True)
    start = time.monotonic()
    deadline, next_check, refresh = start + delay, start + interval, start
    owned = None
    try:
        while True:
            now = time.monotonic()
            if now >= deadline or pause.exists():
                return False
            if now >= next_check:
                found = ready()
                now = time.monotonic()
                if now >= deadline or pause.exists():
                    return False
                if found:
                    return True
                next_check, refresh = now + interval, now
            if now >= refresh:
                wall = time.time()
                doc = {"pid": os.getpid(), "updated": _utc(wall),
                       "nextCheck": _utc(wall + (min(next_check, deadline) - now)),
                       "deadline": _utc(wall + (deadline - now))}
                text = json.dumps(doc, separators=(",", ":")) + "\n"
                publish(heartbeat, text)
                owned = text.encode()
                refresh = now + _REFRESH
            remaining = min(next_check, deadline, refresh) - time.monotonic()
            if remaining > 0:
                time.sleep(min(_POLL, remaining))
    finally:
        try:
            if owned and _read(heartbeat) == owned:
                heartbeat.unlink(missing_ok=True)
        except OSError:
            # A sharing violation during shutdown must not mask a probe error.
            # A heartbeat that cannot be removed expires without another write.
            pass
