# Maho Inspect MCP Bridge (`Tools/InspectMCP`)

Zero-dependency Python 3 MCP (Model Context Protocol, JSON-RPC 2.0 over stdio) bridge connecting AI Agents to Maho Engine's `Plugins/Inspect` observability service.

## Modes

1. **Live IPC Mode** (`FInspectConfig::bEnableLiveIpc = true`)
   - Engine runs `FThreadedServer("InspectIPC")` watching `<ipc_dir>/requests/*.req.json`.
   - `AnyThread` topics (`/profile/*`, `/render/rhi`, `/render/material`, `/asset/streaming`, `/runtime/*`, `/app/ui`) answer immediately.
   - `MainThread` topics (`/render/rdg`, `/render/rdg/rt/<name>`, `/world/*`, `/app/input`, `/snapshot/dump`) are safely marshalled via `TMailbox` and executed inside `IInspectService::PumpMainThread()` at a safe frame boundary.
2. **Offline FlightRecorder Mode**
   - Reads `snapshot_*.json` / `spike_frame_*.json` / `shutdown_frame_*.json` produced by `WriteFlightRecorderSnapshot` or automatic spike/shutdown dumps, plus RGBA8 PNG render-target captures.

## Running as an MCP Server

```bash
python Tools/InspectMCP/maho_inspect_mcp.py \
  --ipc-dir <Saved/Inspect/ipc> \
  --snapshots-dir <Saved/Inspect>
```

## One-Shot CLI Query

```bash
python Tools/InspectMCP/maho_inspect_mcp.py \
  --ipc-dir <Saved/Inspect/ipc> \
  --query "/profile/summary?window=60"
```

## Exposed MCP Tools

- `maho_inspect_query` — raw addressable URI query (`/topics`, `/runtime/overview`, `/runtime/logs`, etc.)
- `maho_profile_hotspots` — P50/P95/P99 frame & GPU timings, Top hotspots across MainThread/TaskGraph/ThreadedServer/GPU, Critical Path, and spike frames
- `maho_render_state` — RHI resource ledger & validation, compiled RDG DAG (passes, culling, dependencies, barriers, VMA aliasing, GPU timings), Material PSO & compile diagnostics
- `maho_capture_render_target` — RGBA8 render-target readback, pixel health metrics, and PNG capture
- `maho_world_state` — World directory, ECS archetypes/singletons/reflected entity components, SpatialAccel BVH stats, WorldPartition DataLayers & cells
- `maho_asset_streaming` — Asset streaming budget, counters, and resident/loading/failed slot inventory
- `maho_flight_recorder` — trigger live snapshot dump or list/read offline snapshots
