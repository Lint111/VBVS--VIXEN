#!/usr/bin/env bash
set -euo pipefail

# Run the tracked affected GPU set on the Windows driver under exclusive benchmark admission.
# CTest's resource spec comes from this native build tree, so its slot count matches the node config.
root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd -P)"
lane="${VIXEN_NATIVE_LANE:-cx-bootvel1-vx}"
native_root="${VIXEN_NATIVE_ROOT:-/mnt/c/vixen-native}"
system32="${VIXEN_NATIVE_SYSTEM32:-/mnt/c/Windows/System32}"
build_dir="${VIXEN_NATIVE_BUILD_DIR:-$native_root/$lane/build/ninja-release}"
resource_spec="$build_dir/vixen-gpu-resources.json"
run_id="$(date +%Y%m%d-%H%M%S)"
log="${VIXEN_NATIVE_SUITE_LOG:-$root/.tmp/vixen-native/$lane-affected-gpu-$run_id.log}"
# The glyph cache nests long content-key filenames below the capture root. Keep the per-run
# directory unique but short enough for Windows' classic path limit (the full default path crossed
# MAX_PATH for the RTL submit-guard test).
capture_root="$build_dir/r/$run_id"

[[ -f "$resource_spec" ]] || {
  echo "[native-affected-gpu] missing node GPU resource spec: $resource_spec" >&2
  exit 2
}
gpu_slots="$(sed -nE 's/.*"gpu":\[\{"id":"[^"]+","slots":([1-9][0-9]*)\}\].*/\1/p' "$resource_spec")"
[[ "$gpu_slots" =~ ^[1-9][0-9]*$ ]] || {
  echo "[native-affected-gpu] resource spec must declare one positive GPU slot count: $resource_spec" >&2
  exit 2
}
mkdir -p "$capture_root"

exec bash /home/liory/.local/bin/with-test-lock.sh \
  --agent "$lane" --resource gpu --gpu-benchmark --no-replay --label "$lane:affected-gpu" -- \
  env VIXEN_NATIVE_ROOT="$native_root" VIXEN_NATIVE_SYSTEM32="$system32" \
    VIXEN_NATIVE_BUILD_DIR="$build_dir" VIXEN_GPU_TEST_SLOTS="$gpu_slots" VIXEN_CAPTURE_ROOT="$capture_root" \
    bash "$root/tools/vixen-native.sh" --lane "$lane" --log "$log" \
      bat tools/run-native-affected-gpu-suite.bat
