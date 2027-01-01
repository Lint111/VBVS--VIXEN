#!/usr/bin/env bash
# Usage: provision-wsl-vulkan.sh <cache-dir> [--check-only]
# The dynamic loader reads LD_LIBRARY_PATH at process startup.
set -euo pipefail
project="$(dirname "$0")/WslVulkan"
dotnet build "$project/WslVulkan.csproj" -c Release -nodeReuse:false --verbosity quiet
exec env -u LD_LIBRARY_PATH dotnet "$project/bin/Release/net8.0/WslVulkan.dll" "$@"
