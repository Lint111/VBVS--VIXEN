#!/usr/bin/env python3
"""Compare adjacent lookdev builds with depth readback in off/ and taa/."""
import argparse
from array import array
import json
from pathlib import Path

# FrameHitPayloadAccess.glsl, in words. Reserved alignment and optional debug
# scratch have no value in a presentation capture. Compare all live bits,
# including the footprint and the shadow mask written after primary visibility.
FIELDS = {
    "albedo.r": 0, "albedo.g": 1, "albedo.b": 2, "roughness": 4,
    "flags": 5, "instance": 6, "distance": 7, "normal.x": 8, "normal.y": 9,
    "normal.z": 10, "footprint": 11, "emission": 12, "position.x": 16,
    "position.y": 17, "position.z": 18, "visibility": 20,
}
IMAGES = {"view-depth.f32": 4, "normalized-depth.f32": 4, "picking.rg32ui": 8,
          "motion.f32": 8, "motion-validity.f32": 4, "history-source.f16": 8, "rgba8": 4}


def compare(control, candidate, mode, name):
    stems = [root / mode / name for root in (control, candidate)]

    def pair(suffix):
        return [Path(f"{stem}.{suffix}").read_bytes() for stem in stems]

    def buffers(suffix, stride):
        data = pair(suffix)
        if any(len(b) != pixels * stride for b in data):
            raise ValueError(f"{mode} {suffix} expected {pixels * stride} bytes per image")
        return data

    sampling, actual = map(json.loads, pair("sampling.json"))
    if sampling != actual:
        raise ValueError(f"{mode} different camera samples or picking results")
    jitter = sampling["jitter_input_pixels"]
    if len(jitter) != 2 or any(jitter) != (mode == "taa"):
        raise ValueError(f"{mode} unexpected jitter {jitter}")
    width, height = sampling["pick_width"], sampling["pick_height"]
    pixels = width * height
    left, right = (array("I", data) for data in buffers("hits.bin", 96))
    hits = sum(flags & 1 for flags in left[5::24])
    if not 0 < hits < pixels or len(set(left[20::24])) < 2:
        raise ValueError(f"{mode} expected hits, misses and differing shadow masks")
    for depth in map(json.loads, pair("depth.json")):
        if (depth["width"], depth["height"], depth["hits"], depth["misses"], depth["failures"]) != (
                width, height, hits, pixels - hits, 0):
            raise ValueError(f"{mode} depth readback disagrees with visibility")

    differences = {}
    for field, offset in FIELDS.items():
        a, b = left[offset::24], right[offset::24]
        if a != b:
            differences[field] = sum(x != y for x, y in zip(a, b))
    for suffix, stride in IMAGES.items():
        a, b = buffers(suffix, stride)
        if a != b:
            differences[suffix] = sum(a[i:i+stride] != b[i:i+stride] for i in range(0, len(a), stride))
    print(f"{name} {mode} {width}x{height} {hits} hits, {len(FIELDS)} fields and "
          f"{len(IMAGES)} images, different pixels {differences}")
    return not differences


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("control", type=Path)
    parser.add_argument("candidate", type=Path)
    parser.add_argument("--name", default="midday-angle-0")
    args = parser.parse_args()
    results = [compare(args.control, args.candidate, mode, args.name) for mode in ("off", "taa")]
    raise SystemExit(0 if all(results) else 1)
