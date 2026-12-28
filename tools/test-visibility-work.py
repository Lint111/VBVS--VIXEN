#!/usr/bin/env python3
"""Count work in the actual visibility passes. Run inside the GPU test environment."""
import argparse
from array import array
import os
from pathlib import Path
import shutil
import subprocess
import sys


def instrument(shaders):
    # Compile counters into a private copy only. The post-wave snapshot already
    # includes the two scratch triplets in each 24-word FrameHitPayload.
    # Keep the pinned host shader byte-identical. Install stores only on
    # the test copies and fail if either production write moves or disappears.
    for name, anchor, stores in (
        ("BodyInstanceRayMarch.comp", "PAYLOAD_SHADOW_VISIBILITY(hitRecords[slot]) = policyStencilWord;", """
    hitRecords[slot]._pad1[0] = visibilityCandidates;
    hitRecords[slot]._pad1[1] = visibilitySteps;
    hitRecords[slot]._pad1[2] = rankReads;
    hitRecords[slot]._pad2 = uint[3](0u, 0u, 0u);"""),
        ("ShadowVisibilityWave.comp", "uint afterWord = (beforeWord & ~0xFu) | (visBits & 0xFu);", """
    PAYLOAD_DEBUG_WORD(hitRecords[slot], 0) = visibilityCandidates;
    PAYLOAD_DEBUG_WORD(hitRecords[slot], 1) = visibilitySteps;
    PAYLOAD_DEBUG_WORD(hitRecords[slot], 2) = visibilityRays;"""),
    ):
        path = shaders / name
        version, source = path.read_text().split("\n", 1)
        if source.count(anchor) != 1:
            raise ValueError(f"Expected a single visibility store in {name}")
        source = source.replace(anchor, anchor + stores)
        path.write_text(f"{version}\n#define VIXEN_TEST_VISIBILITY_WORK 1\n{source}")


def capture(executable, output, tier):
    shaders = output / "shaders"
    shutil.copytree(Path(__file__).resolve().parents[1] / "VIXEN/shaders", shaders)
    instrument(shaders)
    environment = dict(os.environ, VIXEN_SHADER_SOURCE_DIR_OVERRIDE=str(shaders),
                       VIXEN_LOOKDEV_LOAD_TIER=str(tier), VIXEN_SHELL_TOLERANCE_PX="0.125",
                       VIXEN_LOOKDEV_DEPTH_READBACK="1",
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


def check(mode, folder, tier, reference):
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
    if reference:
        control = reference / str(tier) / mode / "midday-angle-0.hits.bin"
        before = array("I", control.read_bytes())
        for i, name in ((14, "primary steps"), (22, "shadow steps"), (23, "shadow rays")):
            if before[i::24] != values[i::24]:
                raise ValueError(f"tier {tier} {mode} changed {name}")
    # One rank word covers the single scene. Reject misses before loading
    # bodies, including at the smallest tier where a single range covers all
    # casters. These budgets are averages over the fixture, never ray caps.
    return ((tier != 0 or counts[2] == pixels) and counts[0] < 4 * pixels
            and counts[3] < 4 * counts[5])


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("executable", type=Path)
    parser.add_argument("output", type=Path)
    parser.add_argument("--tiers", nargs="+", type=int, choices=(0, 1, 2, 3), default=(0, 3))
    parser.add_argument("--reference", type=Path, help="Compare steps and images with a previous work capture")
    args = parser.parse_args()
    results = []
    for tier in args.tiers:
        output = args.output.resolve() / str(tier)
        for mode, folder in capture(args.executable.resolve(), output, tier):
            results.append(check(mode, folder, tier, args.reference))
        if args.reference:
            comparator = Path(__file__).with_name("compare-visibility-captures.py")
            subprocess.run([sys.executable, comparator, args.reference / str(tier), output], check=True)
    raise SystemExit(0 if all(results) else 1)
