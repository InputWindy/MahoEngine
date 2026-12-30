"""Read repeat Wind Terrace profiles on the T31 route. No game or GPU needed."""
from argparse import ArgumentParser
from collections import Counter, defaultdict
import csv
from pathlib import Path
from statistics import fmean

# Same simulation intervals as T31/slices.py. GPU timestamps arrive later.
CUTS = [("start", 0, 22), ("walk", 22, 62), ("run", 62, 202),
        ("interact", 202, 340), ("camera", 340, 414), ("stand", 414, 482),
        ("return", 482, 558), ("total", 0, 558)]


def read_run(folder):
    frames = defaultdict(Counter)
    with (folder / "gpu.csv").open(encoding="utf-8-sig", newline="") as f:
        for row in csv.DictReader(f):
            index = int(row["graph"]) - 561
            if 0 <= index < 558:
                frames[index][row["name"]] += float(row["gpu_ms"])
    required = {"GPUDriven." + name for name in ("Lighting", "SunVisibility", "VisBuffer",
                "MaterialClassify", "VisResolve", "ShadeCount", "ShadeScatter",
                "ShadeReserve", "ShadeValidate", "ShadeReset")}
    if len(frames) != 558 or any(not required.issubset(fr) for fr in frames.values()):
        raise ValueError(f"{folder} requires 558 complete T31 GPU graphs")
    with (folder / "cpu.csv").open(encoding="utf-8-sig", newline="") as f:
        cpu = [r for r in csv.DictReader(f) if int(r["tick"]) >= 560]
    if [int(r["tick"]) for r in cpu] != list(range(560, 1120)):
        raise ValueError(f"{folder} requires CPU ticks 560 through 1119")
    return frames, cpu


def material(frame):
    return sum(cost for key, cost in frame.items()
               if key in ("GPUDriven.VisResolve", "GPUDriven.MaterialClassify")
               or key.startswith("GPUDriven.Shade"))


def main():
    parser = ArgumentParser(description=__doc__)
    parser.add_argument("runs", type=Path, nargs="+", help="Repeat profile directories with gpu.csv and cpu.csv")
    runs = parser.parse_args().runs
    if len(set(r.resolve() for r in runs)) < len(runs):
        parser.error("Duplicate runs")
    gpu = []
    for run in runs:
        frames, cpu = read_run(run)
        gpu.append(frames)
        slow = [int(r["tick"]) for r in cpu if float(r["frame_ms"]) > 20]
        worst = max(cpu, key=lambda r: float(r["frame_ms"]))
        print(run.name, "CPU >20ms ticks", slow)
        print("worst interval", {k: worst[k] for k in
              ("tick", "frame_ms", "casters_ms", "render_ms", "submit_wait_ms", "retire_wait_ms")})
    print("segment,graphs,lighting_ms,material_ms,sun_ms,visibility_ms,gpu_sum_ms,rest_after_top3_ms")
    for label, start, end in CUTS:
        picked = [run[i] for run in gpu for i in range(start, end)]
        light, sun, vis = [fmean(fr["GPUDriven." + k] for fr in picked)
                           for k in ("Lighting", "SunVisibility", "VisBuffer")]
        mat = fmean(map(material, picked))
        total = fmean(sum(fr.values()) for fr in picked)
        nums = (light, mat, sun, vis, total, total - light - mat - sun)
        print(label, len(picked), *(f"{n:.5f}" for n in nums), sep=",")


if __name__ == "__main__":
    main()
