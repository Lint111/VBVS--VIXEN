#!/usr/bin/env bash
# Builds and starts tools/editor-latency; see its Program.cs. VIXEN_DOTNET names the .NET launcher when it is not on PATH.
set -euo pipefail
tools="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd -P)"
dotnet="${VIXEN_DOTNET:-dotnet}"
"$dotnet" build "$tools/editor-latency/EditorLatency.csproj" -c Release --nologo -v quiet >&2
exec "$dotnet" "$tools/editor-latency/bin/Release/net8.0/editor-latency.dll" "$tools/.." "$@"
