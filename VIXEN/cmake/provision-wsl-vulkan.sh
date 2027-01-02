#!/usr/bin/env bash
# Usage: provision-wsl-vulkan.sh <cache-dir> [--check-only]
# The dynamic loader reads LD_LIBRARY_PATH at process startup.
set -euo pipefail
project="$(dirname "$0")/WslVulkan"
out="${VIXEN_WSL_VULKAN_ARTIFACTS:?set to a directory outside the source tree}"
dotnet build "$project/WslVulkan.csproj" -c Release -nodeReuse:false --verbosity quiet --artifacts-path "$out"
exec env -u LD_LIBRARY_PATH dotnet "$out/bin/WslVulkan/release/WslVulkan.dll" "$@"
