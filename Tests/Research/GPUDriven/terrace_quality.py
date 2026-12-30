"""Compare two 4K quality runs. Reads run.json, cpu.csv and Screenshots/*.bmp.

The JSON describes final 8-bit RGB, including post-processing and HUD.
Error = trial minus reference. Residuals compare consecutive signed errors
at fixed screen coordinates without motion compensation. Requires NumPy and Pillow.
"""
import argparse
import csv
import json
from pathlib import Path

import numpy as np
from PIL import Image


WIDTH, HEIGHT = 3840, 2160
MOTION = range(586, 594)
SEATED = range(832, 848)
PRIMARY = sorted(set(range(560, 1120, 47)) | set(MOTION))
TICKS = sorted(set(PRIMARY) | set(SEATED))  # tick 842 belongs to both sets
BOXES = {"lamp": (818, 9), "hair": (1947, 800), "wood": (3292, 1850), "peak889": (817, 701)}
SIDE = 128
GRID = [(x - SIDE // 2, y - SIDE // 2)
        for y in range(270, HEIGHT, 540) for x in range(320, WIDTH, 640)]


def inventory(folder):
    run = json.loads((folder / "run.json").read_text(encoding="utf-8-sig"))
    if (run["mode"] != "quality" or run["code"] != 0 or run["extent"] != [WIDTH, HEIGHT]
            or run["sun"] not in ("2", "8") or run["rate"] not in ("adaptive", None)):
        raise ValueError(f"{folder}: expected a completed 4K quality run with sun 2 or 8")
    with (folder / "cpu.csv").open(encoding="utf-8-sig", newline="") as stream:
        states = [tuple(row[key] for key in ("tick", "action", "clip", "free"))
                  for row in csv.DictReader(stream)]
    if [int(row[0]) for row in states] != list(range(1120)):
        raise ValueError(f"{folder}: expected CPU ticks 0 through 1119 in order")
    images = {}
    for path in (folder / "Screenshots").glob("*.bmp"):
        fields = path.stem.split("-")
        if len(fields) < 2 or not fields[1].isdigit():
            raise ValueError(f"{path}: expected a tick after the first dash")
        tick = int(fields[1])
        if tick in images:
            raise ValueError(f"{folder}: duplicate screenshot at tick {tick}")
        images[tick] = path
    if sorted(images) != TICKS:
        raise ValueError(f"{folder}: screenshot ticks differ at {sorted(set(images) ^ set(TICKS))}")
    return states, images


def read(path):
    with Image.open(path) as image:
        if image.mode != "RGB" or image.size != (WIDTH, HEIGHT):
            raise ValueError(f"{path}: expected 3840x2160 RGB")
        return np.asarray(image, dtype=np.uint8)


def square(array, origin, side=64):
    x, y = origin
    return array[y:y + side, x:x + side]


def worst_patch(error):
    """Maximum RGB MAE in a 64x64 box every 8 pixels, including right and bottom edges."""
    rgb_sum = error[..., 0] + error[..., 1] + error[..., 2]
    cells = rgb_sum.reshape(HEIGHT // 8, 8, WIDTH // 8, 8).sum(axis=(1, 3), dtype=np.int32)
    integral = np.pad(cells, ((1, 0), (1, 0))).cumsum(0, dtype=np.int64).cumsum(1)
    sums = integral[8:, 8:] - integral[8:, :-8] - integral[:-8, 8:] + integral[:-8, :-8]
    y, x = np.unravel_index(sums.argmax(), sums.shape)
    return dict(patch=float(sums[y, x] / (64 * 64 * 3)), x=int(8 * x), y=int(8 * y))


def frame_stats(tick, delta, previous):
    error = np.abs(delta)
    peak = np.maximum(np.maximum(error[..., 0], error[..., 1]), error[..., 2])
    row = dict(tick=tick, mae=float(error.mean()), bias=float(delta.mean()), max=int(peak.max()),
               changed=int(np.count_nonzero(peak)), gt8pct=100 * float(np.mean(peak > 8)),
               **worst_patch(error))
    for name, origin in BOXES.items():
        row[name] = float(square(error, origin).mean())
    if previous is not None:
        # Signed differences fit in int16 even when consecutive errors flip ±255.
        residual = np.subtract(delta, previous)
        np.abs(residual, out=residual)
        row["residual"] = float(residual.mean())
        for name in ("hair", "lamp"):
            row[name + "_change"] = float(square(residual, BOXES[name]).mean())
    return row


def mean_square(a):
    return float(np.mean(a * a, dtype=np.float64))


class TemporalGrid:
    """Accumulate signed Y' error at 24 fixed windows over the 16 seated frames."""
    def __init__(self):
        self.phase = np.zeros((4, len(GRID), SIDE, SIDE), dtype=np.float64)
        self.squares = 0.
        self.ticks = []

    def push(self, tick, delta):
        rgb = np.stack([square(delta, origin, SIDE) for origin in GRID])
        luma = np.einsum("...c,c->...", rgb, np.array([.2126, .7152, .0722]))
        self.phase[tick % 4] += luma
        self.squares += mean_square(luma)
        self.ticks.append(tick)

    def report(self):
        if self.ticks != list(SEATED):
            raise ValueError("Temporal measurements require consecutive ticks 832 through 847")
        n = len(self.ticks)
        m = self.phase / (n // 4)
        # For a real signal the period-4 cosine and sine each contribute half
        # their squared amplitude. Period 2 is a single alternating component.
        quarter = (mean_square(m[0] - m[2]) + mean_square(m[1] - m[3])) / 8
        half = mean_square((m[0] - m[1] + m[2] - m[3]) / 4)
        ac = self.squares / n - mean_square(m.mean(axis=0))
        if ac < 1.e-12:
            ac = quarter = half = 0.
        return dict(ac_rms=ac ** .5, period4_rms=quarter ** .5,
                    period4_ac_pct=100 * quarter / ac if ac else None,
                    period2_rms=half ** .5, period2_ac_pct=100 * half / ac if ac else None)


def compare(reference, trial):
    expected, ref = inventory(reference)
    actual, candidate = inventory(trial)
    if expected != actual:
        raise ValueError("CPU tick/action/clip/free differ between runs")
    grid = TemporalGrid()
    rows = []
    previous = None
    for tick in TICKS:
        if not rows or rows[-1]["tick"] + 1 != tick:
            previous = None
        delta = np.subtract(read(candidate[tick]), read(ref[tick]), dtype=np.int16)
        rows.append(frame_stats(tick, delta, previous))
        if tick in SEATED:
            grid.push(tick, delta)
        previous = delta

    def average(field, ticks):
        return float(np.mean([row[field] for row in rows if row["tick"] in ticks]))

    temporal = grid.report()
    summary = dict(
        reference=reference.name, trial=trial.name, count=len(rows),
        changed=sum(row["changed"] for row in rows), maxChannel=max(row["max"] for row in rows),
        bias20=average("bias", PRIMARY), mae20=average("mae", PRIMARY),
        gt8pct20=average("gt8pct", PRIMARY), mae35=average("mae", TICKS),
        worst=max(rows, key=lambda row: row["patch"]),
        lamp842=average("lamp", [842]), hair=average("hair", MOTION),
        wood936=average("wood", [936]), near889=average("peak889", [889]),
        motion=average("residual", MOTION[1:]), seated=average("residual", SEATED[1:]),
        hair_motion=average("hair_change", MOTION[1:]), lamp_motion=average("lamp_change", SEATED[1:]),
        **temporal)
    return dict(summary=summary, frames=rows,
                grid=dict(side=SIDE, origins=GRID, pixels=len(GRID) * SIDE ** 2, temporal=temporal))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("reference", type=Path, help="reference quality run directory")
    parser.add_argument("trial", type=Path, help="candidate quality run directory")
    args = parser.parse_args()
    try:
        report = compare(args.reference, args.trial)
    except (OSError, ValueError, KeyError) as error:
        parser.error(str(error))
    print(json.dumps(report, indent=2, allow_nan=False))


if __name__ == "__main__":
    main()
