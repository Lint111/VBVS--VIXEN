@echo off
REM Resolve one photon-sampling benchmark configuration into the environment.
REM This file is called (not executed) by run-capture.bat and run-load-scenario.bat,
REM so its environment changes remain inside the caller's setlocal scope.

set "VIXEN_HIT_ACCUM="
set "VIXEN_HIT_ACCUM_RESOLVE="
set "VIXEN_HIT_ACCUM_LEAN="
set "VIXEN_HIT_ACCUM_PREMERGE="
set "VIXEN_HIT_ACCUM_TEMPORAL="
set "VIXEN_HIT_ACCUM_DETAIL="
set "VIXEN_HIT_ACCUM_CLEAR="
set "VIXEN_HIT_ACCUM_FUSED="
set "VIXEN_PHOTON_CELLS="
set "VIXEN_PHOTON_CELL_SIZE="
set "VIXEN_PHOTON_CELL_ALPHA="
set "VIXEN_PHOTON_CELL_MAX_AGE="
set "VIXEN_PHOTON_RADIANCE_CLAMP="
set "VIXEN_PHOTON_CELLS_CLEAR="
set "VIXEN_PHOTON_CELLS_DIAG_FRAME="
set "VIXEN_PHOTON_CELLS_PROBE_LOG="
set "VIXEN_HIT_ACCUM_DIAG_FRAME="
set "VIXEN_HIT_ACCUM_PROBE_LOG="

set "_photon_config=%~1"
if not defined _photon_config set "_photon_config=base"

if /i "%_photon_config%"=="base" goto done
if /i "%_photon_config%"=="hit-accum" (
    set "VIXEN_HIT_ACCUM=1"
    goto done
)
REM R897.7 (owner 11-17): the hit-accum resolve rows (+resolve, +lean, +premerge, +temporal,
REM +detail), photon-cells and full are out of the matrix until A7: no shader reads the photon
REM cells and the resolve never engages at look-dev distances, so they timed stages that cannot
REM change the image (opus-photonvis1). Their measured costs (cx-photonbench1) are A7's baseline.

echo configure-photon-bench: unknown configuration "%_photon_config%" 1>&2
exit /b 2

:done
set "VIXEN_BENCH_CONFIG=%_photon_config%"
set "_photon_config="
exit /b 0
