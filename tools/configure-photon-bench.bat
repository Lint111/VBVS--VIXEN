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
if /i "%_photon_config%"=="hit-accum+resolve" (
    set "VIXEN_HIT_ACCUM=1"
    set "VIXEN_HIT_ACCUM_RESOLVE=1"
    goto done
)
if /i "%_photon_config%"=="hit-accum+resolve+lean" goto resolve_lean
if /i "%_photon_config%"=="+lean" goto resolve_lean
if /i "%_photon_config%"=="hit-accum+resolve+premerge" goto resolve_premerge
if /i "%_photon_config%"=="+premerge" goto resolve_premerge
if /i "%_photon_config%"=="hit-accum+resolve+temporal" goto resolve_temporal
if /i "%_photon_config%"=="+temporal" goto resolve_temporal
if /i "%_photon_config%"=="hit-accum+resolve+detail" goto resolve_detail
if /i "%_photon_config%"=="+detail" goto resolve_detail
if /i "%_photon_config%"=="photon-cells" goto photon_cells
if /i "%_photon_config%"=="full" goto full_stack
if /i "%_photon_config%"=="full-stack" goto full_stack

echo configure-photon-bench: unknown configuration "%_photon_config%" 1>&2
exit /b 2

:resolve_lean
set "VIXEN_HIT_ACCUM=1"
set "VIXEN_HIT_ACCUM_RESOLVE=1"
set "VIXEN_HIT_ACCUM_LEAN=1"
goto done

:resolve_premerge
set "VIXEN_HIT_ACCUM=1"
set "VIXEN_HIT_ACCUM_RESOLVE=1"
set "VIXEN_HIT_ACCUM_LEAN=1"
set "VIXEN_HIT_ACCUM_PREMERGE=1"
goto done

:resolve_temporal
set "VIXEN_HIT_ACCUM=1"
set "VIXEN_HIT_ACCUM_RESOLVE=1"
set "VIXEN_HIT_ACCUM_LEAN=1"
set "VIXEN_HIT_ACCUM_PREMERGE=1"
set "VIXEN_HIT_ACCUM_TEMPORAL=0.25"
goto done

:resolve_detail
set "VIXEN_HIT_ACCUM=1"
set "VIXEN_HIT_ACCUM_RESOLVE=1"
set "VIXEN_HIT_ACCUM_LEAN=1"
set "VIXEN_HIT_ACCUM_PREMERGE=1"
set "VIXEN_HIT_ACCUM_TEMPORAL=0.25"
set "VIXEN_HIT_ACCUM_DETAIL=0.02"
goto done

:photon_cells
set "VIXEN_PHOTON_CELLS=1"
set "VIXEN_PHOTON_CELL_SIZE=0.5"
set "VIXEN_PHOTON_CELL_ALPHA=0.25"
set "VIXEN_PHOTON_CELL_MAX_AGE=1024"
set "VIXEN_PHOTON_RADIANCE_CLAMP=256"
goto done

:full_stack
set "VIXEN_HIT_ACCUM=1"
set "VIXEN_HIT_ACCUM_RESOLVE=1"
set "VIXEN_HIT_ACCUM_LEAN=1"
set "VIXEN_HIT_ACCUM_PREMERGE=1"
set "VIXEN_HIT_ACCUM_TEMPORAL=0.25"
set "VIXEN_HIT_ACCUM_DETAIL=0.02"
set "VIXEN_PHOTON_CELLS=1"
set "VIXEN_PHOTON_CELL_SIZE=0.5"
set "VIXEN_PHOTON_CELL_ALPHA=0.25"
set "VIXEN_PHOTON_CELL_MAX_AGE=1024"
set "VIXEN_PHOTON_RADIANCE_CLAMP=256"
goto done

:done
set "VIXEN_BENCH_CONFIG=%_photon_config%"
set "_photon_config="
exit /b 0
