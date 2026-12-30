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
    import sys
    subprocess.run([sys.executable, "-B", HERE.parent / "worklist.py"], check=True,
                   creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))
    compiler = shutil.which("glslc")
    if not compiler:
        raise SystemExit("glslc is required on PATH")
    validator = shutil.which("spirv-val")
    options = {"check": True, "creationflags": getattr(subprocess, "CREATE_NO_WINDOW", 0)}
    with tempfile.TemporaryDirectory() as temp:
        src = Path(temp) / "sun.frag"
        out = Path(temp) / "kernel.spv"
        src.write_text(shader(), encoding="utf-8")
        jobs = [(src, "S10", ["-DRESEARCH_S10"]), (src, "dynamic", [])]
        jobs.extend((src, "sun " + mode, ["-DRESEARCH_MODE=" + mode]) for mode in ("8", "0", "1", "2"))
        jobs.extend((HERE.parent / "Worklist.comp", stage, ["-D" + stage])
                    for stage in ("GUIDE", "RESET", "COUNT", "RESERVE", "SCATTER", "VALIDATE"))
        for source, variant, flags in jobs:
            subprocess.run([compiler, "--target-env=vulkan1.2", "-Werror", "-O",
                            *flags, source, "-o", out], **options)
            if validator:
                subprocess.run([validator, "--target-env", "vulkan1.2", out], **options)
            print(f"{variant}: glslc OK" + (", spirv-val OK" if validator else ""))


if __name__ == "__main__":
    main()
