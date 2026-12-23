#!/usr/bin/env bash
# Builds and starts tools/windowed-captures; see its Program.cs.
set -euo pipefail
tools="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd -P)"
dotnet build "$tools/windowed-captures/WindowedCaptures.csproj" -c Release --nologo -v quiet >&2
exec env -u WAYLAND_DISPLAY dotnet "$tools/windowed-captures/bin/Release/net8.0/windowed-captures.dll" "$tools/.." "$@"
