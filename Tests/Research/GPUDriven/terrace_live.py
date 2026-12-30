"""Pool untrimmed Wind Terrace real-time CPU intervals for one build and trial.

Run with one or more directories containing cpu.csv and laps.csv. Each run has
four 14-second laps. Discard lap zero and retain the full intervals starting
in laps 1-3. These are CPU submission intervals, not GPU or display timestamps.
The budget is 1000 / 300 ms. A run.json must be present for all runs or none.
"""
import argparse
import csv
from datetime import datetime
import json
from math import fsum, isfinite
from pathlib import Path
import re
from statistics import fmean, quantiles
from typing import NamedTuple


class Frame(NamedTuple):
    run: str
    tick: int
    second: int
    frame_ms: float
    casters_ms: float


def samples(name, cpu, laps):
    frames = []
    elapsed = 0.0
    previous = -1.0
    seen = set()
    count = 0
    for tick, (c, w) in enumerate(zip(cpu, laps, strict=True)):
        count += 1
        if int(c["tick"]) != tick or int(w["tick"]) != tick:
            raise ValueError(f"{name}: expected consecutive tick {tick} in both streams")
        lap, start = int(w["lap"]), float(w["seconds"])
        ms, casters = float(c["frame_ms"]), float(c["casters_ms"])
        # Wall time is sampled at frame start, CPU time at submission.
        # Allow for CSV rounding and the different sampling points.
        if not (previous < start and 0 <= start < 56 and 0 <= lap < 4 and
                14 * lap - .00005 <= start <= 14 * (lap + 1) + .00005 and
                abs(start * 1000 - elapsed) <= 2 and isfinite(ms) and
                ms > 0 and 0 <= casters <= ms + .001):
            raise ValueError(f"{name}: invalid lap or timing at tick {tick}")
        elapsed += ms
        if "elapsed_ms" in c and not abs(float(c["elapsed_ms"]) - elapsed) <= 2:
            raise ValueError(f"{name}: inconsistent CPU clock at tick {tick}")
        previous = start
        seen.add(lap)
        if lap:
            frames.append(Frame(name, tick, int(start), ms, casters))
    if (count <= 1000 or seen != set(range(4)) or elapsed < 55999.5 or
            not 41850 < fsum(f.frame_ms for f in frames) < 42150 or
            {f.second for f in frames} != set(range(14, 56))):
        raise ValueError(f"{name}: incomplete 56-second route or missing measured second")
    return frames


def summarize(runs):
    frames = [f for run in runs for f in run]
    times = [f.frame_ms for f in frames]
    q = quantiles(times, n=100, method="inclusive")
    # Keep one-second bins separate across runs. FPS uses measured time.
    windows = []
    for run in runs:
        bins = [[] for _ in range(42)]
        for f in run:
            bins[f.second - 14].append(f.frame_ms)
        windows.extend(1000 / fmean(values) for values in bins)
    hits = sum(x <= 1000 / 300 for x in times)
    return dict(runs=[run[0].run for run in runs],
                fps_runs=[1000 / fmean(f.frame_ms for f in run) for run in runs],
                n=len(times), seconds=fsum(times) / 1000, fps=1000 / fmean(times),
                mean_ms=fmean(times), p95_ms=q[94], p99_ms=q[98], min_second_fps=min(windows),
                hits_300=hits, hit_pct=100 * hits / len(times),
                over_120hz=sum(x > 1000 / 120 for x in times),
                over_60hz=sum(x > 1000 / 60 for x in times),
                over_30hz=sum(x > 1000 / 30 for x in times),
                worst=max(frames, key=lambda f: f.frame_ms)._asdict(),
                casters_mean_ms=fmean(f.casters_ms for f in frames),
                casters_peak=max(frames, key=lambda f: f.casters_ms)._asdict())


def provenance(folders, audit):
    """Check recorded metadata, without requiring or executing a build."""
    identities, periods = set(), []
    for folder in folders:
        path = folder / "run.json"
        if not audit and not path.exists():
            continue
        meta = json.loads(path.read_text(encoding="utf-8-sig"))
        if (meta["mode"] != "realtime" or meta["code"] != 0 or meta["window"] is not None
                or not meta["name"] or not re.fullmatch("[a-fA-F0-9]{64}", meta["sha256"])):
            raise ValueError(f"{folder.name}: expected a successful headless real-time run")
        identities.add((meta["name"], meta["sha256"].lower(), tuple(meta["extent"]),
                        meta["sun"], meta["rate"]))
        start, end = (datetime.fromisoformat(meta[k].replace("Z", "+00:00")) for k in ("start", "end"))
        if (end - start).total_seconds() < 56:
            raise ValueError(f"{folder.name}: run duration shorter than the route")
        periods.append((start, end))
    if len(identities) > 1 or len(periods) not in (0, len(folders)):
        raise ValueError("Inconsistent builds, settings or run.json coverage")
    periods.sort()
    if any(a[1] > b[0] for a, b in zip(periods, periods[1:])):
        raise ValueError("Overlapping runs")


def pool(folders, audit=False):
    if not folders or len({d.resolve() for d in folders}) != len(folders):
        raise ValueError("Expected distinct run directories")
    provenance(folders, audit)
    runs = []
    for folder in folders:
        with (folder / "cpu.csv").open(encoding="utf-8-sig", newline="") as cpu, \
             (folder / "laps.csv").open(encoding="utf-8-sig", newline="") as laps:
            runs.append(samples(folder.name, csv.DictReader(cpu), csv.DictReader(laps)))
    return summarize(runs)


def self_test():
    runs = []
    for rate in (50, 100):
        cpu = [dict(tick=i, frame_ms=1000 / rate, casters_ms=0.5) for i in range(rate * 56)]
        laps = [dict(tick=i, lap=i // (14 * rate), seconds=i / rate) for i in range(rate * 56)]
        cpu[0]["casters_ms"] = 5
        runs.append(samples(str(rate), cpu, laps))
    result = summarize(runs)
    if (result["n"], result["fps"], result["p99_ms"], result["over_60hz"],
            result["casters_peak"]["casters_ms"]) != (6300, 75, 20, 2100, .5):
        raise RuntimeError("Unexpected pooled statistics")
    for bad_cpu, bad_laps in ((cpu[:-1], laps), (cpu[:3] + cpu[4:], laps),
                             (cpu[:50] + cpu[49:], laps), (cpu[:-1], laps[:-1]),
                             (cpu, [dict(laps[0], lap=1)] + laps[1:])):
        try:
            samples("invalid", bad_cpu, bad_laps)
        except ValueError:
            continue
        raise RuntimeError("Accepted a broken capture")
    print("Real-time aggregation checks passed")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("runs", type=Path, nargs="*")
    parser.add_argument("--audit", action="store_true", help="Require run.json in all runs (checked when present)")
    parser.add_argument("--self-test", action="store_true", help="Check synthetic data in memory")
    args = parser.parse_args()
    if args.self_test:
        self_test()
        return
    try:
        print(json.dumps(pool(args.runs, args.audit), indent=2, allow_nan=False))
    except (OSError, ValueError, TypeError, KeyError, csv.Error) as error:
        parser.error(str(error))


if __name__ == "__main__":
    main()
