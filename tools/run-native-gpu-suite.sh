#!/usr/bin/env bash
set -euo pipefail

# Queue one Windows-native GPU suite as one shared (non-benchmark) GPU job.  The native checkout and
# cmd.exe invocation are owned by vixen-native.sh; this wrapper owns only GPU admission.  Inside the job
# the GPU cases run concurrently, bounded by the build's GPU resource spec (run-native-gpu-suite.bat, R884).
#
# Usage: tools/run-native-gpu-suite.sh [--agent ID] [--label LABEL] [CTEST SELECTION ARGS...]
#   --agent ID      queue fairness identity (default: the native lane name)
#   --label LABEL   queue label (default: <agent>:full:native-gpu-suite); use <lane>:focused:<what> for a
#                   selected subset, e.g. --label mylane:focused:lookdev -R 'Application\.LookdevCapture\.'
# Selection args (-R/-E/-L ...) reach ctest through VIXEN_NATIVE_ARGS, so a regex with | survives cmd.exe.
root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd -P)"
lane="${VIXEN_NATIVE_LANE:-$(basename "$root")}"
native_root="${VIXEN_NATIVE_ROOT:-/mnt/c/vixen-native}"
system32="${VIXEN_NATIVE_SYSTEM32:-/mnt/c/Windows/System32}"
log="${VIXEN_NATIVE_SUITE_LOG:-$root/.tmp/vixen-native/$lane-suite-$(date +%Y%m%d-%H%M%S).log}"
agent="$lane"
label=""
while (( $# )); do
  case "$1" in
    --agent) agent="$2"; shift 2 ;;
    --label) label="$2"; shift 2 ;;
    *) break ;;
  esac
done
[[ -n "$label" ]] || label="$agent:full:native-gpu-suite"

exec bash /home/liory/.local/bin/with-test-lock.sh \
  --agent "$agent" --resource gpu --label "$label" -- \
  env VIXEN_NATIVE_ROOT="$native_root" VIXEN_NATIVE_SYSTEM32="$system32" \
    bash "$root/tools/vixen-native.sh" --lane "$lane" --log "$log" \
      bat tools/run-native-gpu-suite.bat "$@"
