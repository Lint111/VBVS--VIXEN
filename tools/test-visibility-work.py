#!/usr/bin/env python3
"""Count work in the actual visibility passes. Run inside the GPU test environment."""
import argparse
from array import array
import os
from pathlib import Path
import shutil
import subprocess


def capture(executable, output, tier):
    # Compile counters into a private copy only. The post-wave snapshot already
    # includes the two scratch triplets in each 24-word FrameHitPayload.
    shaders = output / "shaders"
    shutil.copytree(Path(__file__).resolve().parents[1] / "VIXEN/shaders", shaders)
    for name in ("BodyInstanceRayMarch.comp", "ShadowVisibilityWave.comp"):
        path = shaders / name
        version, source = path.read_text().split("\n", 1)
        path.write_text(f"{version}\n#define VIXEN_TEST_VISIBILITY_WORK 1\n{source}")
    environment = dict(os.environ, VIXEN_SHADER_SOURCE_DIR_OVERRIDE=str(shaders),
                       VIXEN_LOOKDEV_LOAD_TIER=str(tier), VIXEN_SHELL_TOLERANCE_PX="0.125", VIXEN_LOOKDEV_DEPTH_READBACK="1",
                       VIXEN_LOOKDEV_READBACK="1", VIXEN_RECONSTRUCTION_DEPTH="1",
                       VIXEN_LOOKDEV_CAPTURE_STATE="midday", VIXEN_LOOKDEV_CAPTURE_ANGLE="0",
                       VIXEN_LOOKDEV_CAPTURE_FRAMES="4", VIXEN_LOOKDEV_CAPTURE_SAMPLING="presentation",
                       VIXEN_HDR_EXPOSURE="1", VIXEN_HDR_EXPOSURE_FIXED="1", VIXEN_HUD_SUPPRESS="1")
    for mode in ("off", "taa"):
        folder = output / mode
        folder.mkdir()
        subprocess.run([executable, "--gtest_filter=LookdevCapture.RendersFourStatesAtFourAnglesDeterministically"],
                       env=dict(environment, VIXEN_ANTI_ALIASING=mode, VIXEN_LOOKDEV_CAPTURE_DIR=str(folder)),
                       check=True)
        yield mode, folder


def check(mode, folder, tier):
    values = array("I", (folder / "midday-angle-0.hits.bin").read_bytes())
    pixels, extra = divmod(len(values), 24)
    if not pixels or extra:
        raise ValueError("incomplete hit records")
    counts = [sum(values[i::24]) for i in (13, 14, 15, 21, 22, 23)]
    print(f"tier {tier} {mode} per pixel  " + "  ".join(
        f"{name} {count / pixels:.4f}" for name, count in zip(
            ("primary candidates", "steps", "rank words", "shadow candidates", "steps", "rays"), counts)))
    if not all(counts):
        raise ValueError("missing instrumented work")
    # One leaf covers the single scene. Repeated scenes should reject
    # distant groups before loading instances, even with active LOD ladders.
    if tier == 0:
        return counts[2] == pixels
    return counts[3] < counts[5] * 192


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("executable", type=Path)
    parser.add_argument("output", type=Path)
    parser.add_argument("--tiers", nargs="+", type=int, choices=(0, 1, 2, 3), default=(0, 3))
    args = parser.parse_args()
    results = [check(mode, folder, tier) for tier in args.tiers
               for mode, folder in capture(args.executable.resolve(), args.output.resolve() / str(tier), tier)]
    raise SystemExit(0 if all(results) else 1)
