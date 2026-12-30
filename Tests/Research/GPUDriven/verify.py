"""Compile the research kernels against the checkout. No GPU or scene needed."""
from pathlib import Path
import shutil
import subprocess
import tempfile

HERE = Path(__file__).resolve().parent / "Sun"
SDK = HERE.parents[3] / "Plugins/Graphics/VirtualShadowMap"

PREAMBLE = """#version 460
layout(set=0,binding=0,std140) uniform Vsm { uvec4 VsmData[251]; };
layout(set=0,binding=1,std430) readonly buffer Pages { uint VsmPageTable[]; };
layout(set=0,binding=2) uniform usampler2D VsmPhysicalDepth;
layout(location=0) in vec3 World;
layout(location=1) in vec3 Normal;
layout(location=0) out float Visibility;
"""
ENTRY = """
void main() {
    Visibility = VsmSunVisibility(World,normalize(Normal),gl_FragCoord.xy);
}
"""


def section(source, first, stop):
    if source.count(first) != 1 or source.count(stop) != 1:
        raise ValueError(f"SDK fragment changed: {first} ... {stop}")
    start = source.index(first)
    return source[start:source.index(stop, start)]


def shader():
    clip = (SDK / "Public/VirtualShadowMap/Clipmap.h").read_text(encoding="utf-8")
    sdk = (SDK / "Private/SamplingShaders.h").read_text(encoding="utf-8")
    sun = (HERE / "Sun.glsl").read_text(encoding="utf-8")
    # The only shared code is textually identical in S10 and SunB.
    for name, start, end in (
        ("Receiver", "vec4 vsmRow(", "bool vsmFitReceiver("),
        ("Neighbours", "// radial is the ray", "float vsmPacketDepth("),
        ("ScalarRay", "bool vsmSunHit(", "float VsmSunVisibility("),
    ):
        sun = sun.replace(f'#include "{name}.glsl"', section(sdk, start, end))
    return PREAMBLE + section(clip, "float VsmClipmapLod(", ')glsl";') + sun + ENTRY


def main():
    import argparse
    import sys
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cpu-only", action="store_true", help="run just the reference tests")
    args = parser.parse_args()
    root = HERE.parent
    options = {"check": True, "creationflags": getattr(subprocess, "CREATE_NO_WINDOW", 0)}
    for script in ("worklist.py", "temporal_axis.py", "Sun/cycle.py", "transfer.py", "terrace_live.py"):
        extra = ["--self-test"] if script == "terrace_live.py" else []
        result = subprocess.run([sys.executable, "-B", root / script, *extra],
                                capture_output=True, text=True, creationflags=options["creationflags"])
        print(result.stdout, end="")
        print(result.stderr, end="", file=sys.stderr)
        result.check_returncode()
    if args.cpu_only:
        return
    compiler = shutil.which("glslc")
    if not compiler:
        raise SystemExit("glslc is required on PATH")
    validator = shutil.which("spirv-val")
    if not validator:
        print("spirv-val not found. Skipping SPIR-V validation.")
    with tempfile.TemporaryDirectory() as temp:
        src = Path(temp) / "sun.frag"
        out = Path(temp) / "kernel.spv"
        src.write_text(shader(), encoding="utf-8")
        jobs = [(src, "S10", ["-DRESEARCH_S10"]), (src, "dynamic", [])]
        jobs.extend((src, "sun " + mode, ["-DRESEARCH_MODE=" + mode]) for mode in ("8", "0", "1", "2"))
        jobs.append((src, "T37 Disc-cycle", ["-DRESEARCH_MODE=2", "-DRESEARCH_DISC_CYCLE"]))
        jobs.extend((root / "Worklist.comp", stage, ["-D" + stage])
                    for stage in ("GUIDE", "RESET", "COUNT", "RESERVE", "SCATTER", "VALIDATE"))
        jobs.extend((root / "Worklist.comp", "packed " + stage, ["-D" + stage, "-DPACKED_ROWS"])
                    for stage in ("GUIDE", "COUNT", "SCATTER"))
        jobs.extend((root / "TemporalAxis.frag", "AO " + n, ["-DAO_PHASES=" + n]) for n in ("1", "2", "4"))
        for mode in range(4):
            for stage in ("vertex", "fragment"):
                flags = [f"-DTRANSFER={mode}", f"-fshader-stage={stage}"]
                if stage == "vertex":
                    flags.append("-DPOINT_VERTEX")
                jobs.append((root / "Transfer.glsl", f"transfer {mode} {stage}", flags))
        for source, variant, flags in jobs:
            subprocess.run([compiler, "--target-env=vulkan1.2", "-Werror", "-O",
                            *flags, source, "-o", out], **options)
            if validator:
                subprocess.run([validator, "--target-env", "vulkan1.2", out], **options)
            print(f"{variant}: glslc OK" + (", spirv-val OK" if validator else ""))


if __name__ == "__main__":
    main()
