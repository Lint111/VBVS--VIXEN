#!/usr/bin/env bash
# Builds and starts tools/windowed-captures; see its Program.cs. VIXEN_DOTNET names the .NET launcher when it is not
# on PATH; the build passes the one it found.
set -euo pipefail
tools="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd -P)"
dotnet="${VIXEN_DOTNET:-dotnet}"
"$dotnet" build "$tools/windowed-captures/WindowedCaptures.csproj" -c Release --nologo -v quiet >&2
exec env -u WAYLAND_DISPLAY "$dotnet" "$tools/windowed-captures/bin/Release/net8.0/windowed-captures.dll" "$tools/.." "$@"
