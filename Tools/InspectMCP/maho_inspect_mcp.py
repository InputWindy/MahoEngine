#!/usr/bin/env python3
"""
Maho Engine Agent-First Inspect MCP Server (Zero third-party dependencies).

Bridges any MCP-compatible AI Agent to a running Maho Engine process via its
file-mailbox Live IPC (`FInspectConfig::bEnableLiveIpc = true`) OR inspects
offline FlightRecorder JSON snapshots when the engine is not running.

Usage (MCP stdio server):
  python maho_inspect_mcp.py --ipc-dir <path_to_ipc_dir> [--snapshots-dir <dir>]

Usage (one-shot CLI query for testing/scripts):
  python maho_inspect_mcp.py --ipc-dir <path_to_ipc_dir> --query "/profile/summary?window=60"
"""

from __future__ import annotations

import argparse
import json
import os
import sys
import time
import urllib.parse
import uuid
from pathlib import Path
from typing import Any


def send_live_ipc_query(ipc_dir: Path, path: str, body: str = "", timeout_sec: float = 5.0) -> dict[str, Any]:
    """Sends one request through Maho's atomic file-mailbox IPC and awaits the response."""
    req_dir = ipc_dir / "requests"
    res_dir = ipc_dir / "responses"
    if not req_dir.is_dir() or not res_dir.is_dir():
        return {
            "ok": False,
            "status": 503,
            "error": f"Live IPC directory not active or missing requests/responses: {ipc_dir}",
        }

    req_id = f"mcp_{int(time.time() * 1000)}_{uuid.uuid4().hex[:8]}"
    payload = json.dumps({"id": req_id, "path": path, "body": body}, ensure_ascii=False)
    tmp_req = req_dir / f"{req_id}.req.tmp"
    final_req = req_dir / f"{req_id}.req.json"
    res_path = res_dir / f"{req_id}.res.json"

    tmp_req.write_text(payload, encoding="utf-8")
    os.replace(tmp_req, final_req)

    deadline = time.monotonic() + timeout_sec
    while time.monotonic() < deadline:
        if res_path.is_file():
            try:
                raw = res_path.read_text(encoding="utf-8")
                data = json.loads(raw)
                try:
                    res_path.unlink(missing_ok=True)
                except OSError:
                    pass
                return data
            except (OSError, json.JSONDecodeError):
                time.sleep(0.01)
                continue
        time.sleep(0.01)

    try:
        final_req.unlink(missing_ok=True)
    except OSError:
        pass
    return {
        "ok": False,
        "status": 504,
        "error": f"Timed out after {timeout_sec:.1f}s waiting for engine response to {path}",
    }


def list_offline_snapshots(snapshots_dir: Path) -> list[dict[str, Any]]:
    if not snapshots_dir or not snapshots_dir.is_dir():
        return []
    items: list[dict[str, Any]] = []
    for p in sorted(snapshots_dir.glob("*.json"), key=lambda x: x.stat().st_mtime, reverse=True):
        if p.name == "endpoint.json":
            continue
        st = p.stat()
        items.append({"name": p.name, "path": str(p), "bytes": st.st_size, "mtime": int(st.st_mtime)})
    return items


def read_offline_snapshot(file_path: Path, section: str = "") -> dict[str, Any]:
    if not file_path.is_file():
        return {"ok": False, "status": 404, "error": f"Snapshot not found: {file_path}"}
    data = json.loads(file_path.read_text(encoding="utf-8"))
    if section:
        cur: Any = data
        for part in section.strip("/").split("/"):
            if isinstance(cur, dict) and part in cur:
                cur = cur[part]
            else:
                return {"ok": False, "status": 404, "error": f"Section '{section}' not found in snapshot"}
        return {"ok": True, "status": 200, "data": cur}
    return {"ok": True, "status": 200, "data": data}


MCP_TOOLS: list[dict[str, Any]] = [
    {
        "name": "maho_inspect_query",
        "description": "Execute a raw addressable Maho Inspect query path (e.g. '/topics', '/runtime/overview', '/profile/summary?window=60', '/render/rdg', '/world/main/ecs?entity=1').",
        "inputSchema": {
            "type": "object",
            "properties": {
                "path": {"type": "string", "description": "Inspect topic URI path with optional query string."},
                "body": {"type": "string", "description": "Optional JSON request body."},
            },
            "required": ["path"],
        },
    },
    {
        "name": "maho_profile_hotspots",
        "description": "Fetch P50/P95/P99 CPU+GPU frame timings, Top hotspots across MainThread/TaskGraph/ThreadedServer/GPU, Critical Path chains, and spike frames.",
        "inputSchema": {
            "type": "object",
            "properties": {
                "window": {"type": "integer", "description": "Number of recent frames to aggregate (default 60)."},
                "frame": {"type": "integer", "description": "Optional specific frame number for full span drill-down."},
            },
        },
    },
    {
        "name": "maho_render_state",
        "description": "Inspect RHI capabilities/resource ledger/validation, compiled RDG DAG (passes, culling, barriers, aliasing, GPU timings), or Material PSO/shader diagnostics.",
        "inputSchema": {
            "type": "object",
            "properties": {
                "target": {
                    "type": "string",
                    "enum": ["rhi", "rdg", "material"],
                    "description": "Render subsystem to inspect.",
                },
            },
            "required": ["target"],
        },
    },
    {
        "name": "maho_capture_render_target",
        "description": "Read back a named RDG render target, compute pixel health (all-black/uniform/mean RGBA/luma), and optionally save a PNG for multimodal inspection.",
        "inputSchema": {
            "type": "object",
            "properties": {
                "name": {"type": "string", "description": "Named persistent RDG render target name."},
                "out": {"type": "string", "description": "Optional output PNG file path."},
                "slot": {"type": "integer", "description": "Frame slot index (default 0)."},
            },
            "required": ["name"],
        },
    },
    {
        "name": "maho_world_state",
        "description": "List gameplay worlds or inspect a world's ECS (archetypes, singletons, reflected entity fields), SpatialAccel index stats, or WorldPartition cells/DataLayers.",
        "inputSchema": {
            "type": "object",
            "properties": {
                "world": {"type": "string", "description": "Registered world name (omit to list all worlds)."},
                "subsystem": {"type": "string", "enum": ["", "ecs", "spatial", "partition"]},
                "entity": {"type": "integer", "description": "Optional ECS entity index or packed ID for full field-level JSON drill-down."},
                "limit": {"type": "integer", "description": "Max entities/nodes to enumerate (default 32)."},
            },
        },
    },
    {
        "name": "maho_asset_streaming",
        "description": "Inspect Asset streaming memory budget, resident/loading/failed asset slots, and VFS/decompression counters.",
        "inputSchema": {
            "type": "object",
            "properties": {
                "slots": {"type": "boolean", "description": "Include per-slot details (default true)."},
            },
        },
    },
    {
        "name": "maho_flight_recorder",
        "description": "Trigger a live FlightRecorder snapshot dump OR list/read offline FlightRecorder JSON snapshots.",
        "inputSchema": {
            "type": "object",
            "properties": {
                "action": {"type": "string", "enum": ["dump", "list", "read"]},
                "path": {"type": "string", "description": "Output path (for dump) or snapshot path (for read)."},
                "section": {"type": "string", "description": "Optional slash-separated JSON section for 'read' (e.g. 'render/rdg')."},
            },
            "required": ["action"],
        },
    },
]


def dispatch_tool(ipc_dir: Path, snapshots_dir: Path, name: str, args: dict[str, Any]) -> dict[str, Any]:
    if name == "maho_inspect_query":
        return send_live_ipc_query(ipc_dir, str(args.get("path", "/topics")), str(args.get("body", "")))

    if name == "maho_profile_hotspots":
        if "frame" in args and args["frame"] is not None:
            return send_live_ipc_query(ipc_dir, f"/profile/frame/{int(args['frame'])}")
        window = int(args.get("window", 60))
        return send_live_ipc_query(ipc_dir, f"/profile/summary?window={window}")

    if name == "maho_render_state":
        target = str(args.get("target", "rdg"))
        return send_live_ipc_query(ipc_dir, f"/render/{target}")

    if name == "maho_capture_render_target":
        rt_name = urllib.parse.quote(str(args.get("name", "")), safe="")
        params: dict[str, str] = {"slot": str(int(args.get("slot", 0)))}
        if args.get("out"):
            params["out"] = str(args["out"])
        qs = urllib.parse.urlencode(params)
        return send_live_ipc_query(ipc_dir, f"/render/rdg/rt/{rt_name}?{qs}")

    if name == "maho_world_state":
        world = str(args.get("world", "")).strip()
        if not world:
            return send_live_ipc_query(ipc_dir, "/world")
        sub = str(args.get("subsystem", "")).strip()
        path = f"/world/{urllib.parse.quote(world, safe='')}" + (f"/{sub}" if sub else "")
        params = {}
        if "entity" in args and args["entity"] is not None:
            params["entity"] = str(int(args["entity"]))
        if "limit" in args and args["limit"] is not None:
            params["limit"] = str(int(args["limit"]))
        if params:
            path += "?" + urllib.parse.urlencode(params)
        return send_live_ipc_query(ipc_dir, path)

    if name == "maho_asset_streaming":
        slots = "true" if args.get("slots", True) else "false"
        return send_live_ipc_query(ipc_dir, f"/asset/streaming?slots={slots}")

    if name == "maho_flight_recorder":
        action = str(args.get("action", "list"))
        if action == "dump":
            p = str(args.get("path", "")).strip()
            uri = "/snapshot/dump" + (f"?out={urllib.parse.quote(p, safe='')}" if p else "")
            return send_live_ipc_query(ipc_dir, uri)
        if action == "list":
            return {"ok": True, "status": 200, "data": {"snapshots": list_offline_snapshots(snapshots_dir)}}
        if action == "read":
            return read_offline_snapshot(Path(str(args.get("path", ""))), str(args.get("section", "")))
        return {"ok": False, "status": 400, "error": f"Unknown action: {action}"}

    return {"ok": False, "status": 404, "error": f"Unknown MCP tool: {name}"}


def run_mcp_stdio(ipc_dir: Path, snapshots_dir: Path) -> int:
    for line in sys.stdin:
        line = line.strip()
        if not line:
            continue
        try:
            msg = json.loads(line)
        except json.JSONDecodeError:
            continue

        msg_id = msg.get("id")
        method = msg.get("method", "")
        params = msg.get("params") or {}

        if method == "notifications/initialized":
            continue

        result: Any = None
        error: Any = None

        if method == "initialize":
            result = {
                "protocolVersion": "2024-11-05",
                "capabilities": {"tools": {}},
                "serverInfo": {"name": "maho-inspect", "version": "1.0.0"},
            }
        elif method == "tools/list":
            result = {"tools": MCP_TOOLS}
        elif method == "tools/call":
            tool_name = str(params.get("name", ""))
            tool_args = params.get("arguments") or {}
            res = dispatch_tool(ipc_dir, snapshots_dir, tool_name, tool_args)
            result = {
                "content": [{"type": "text", "text": json.dumps(res, ensure_ascii=False, indent=2)}],
                "isError": not bool(res.get("ok", False)),
            }
        else:
            error = {"code": -32601, "message": f"Method not found: {method}"}

        if msg_id is not None:
            reply: dict[str, Any] = {"jsonrpc": "2.0", "id": msg_id}
            if error is not None:
                reply["error"] = error
            else:
                reply["result"] = result
            sys.stdout.write(json.dumps(reply, ensure_ascii=False) + "\n")
            sys.stdout.flush()
    return 0


def main() -> int:
    parser = argparse.ArgumentParser(description="Maho Engine Agent-First Inspect MCP Server")
    parser.add_argument("--ipc-dir", type=Path, required=True, help="Engine live IPC directory")
    parser.add_argument("--snapshots-dir", type=Path, default=None, help="Offline FlightRecorder directory")
    parser.add_argument("--query", type=str, default=None, help="One-shot query path (non-MCP CLI mode)")
    args = parser.parse_args()

    snapshots_dir = args.snapshots_dir or args.ipc_dir.parent
    if args.query:
        res = send_live_ipc_query(args.ipc_dir, args.query)
        print(json.dumps(res, ensure_ascii=False, indent=2))
        return 0 if res.get("ok") else 1
    return run_mcp_stdio(args.ipc_dir, snapshots_dir)


if __name__ == "__main__":
    raise SystemExit(main())
