@echo off
setlocal EnableExtensions EnableDelayedExpansion
REM Run the comparable correctness GPU list from a Windows-native checkout.
REM Overrides: VIXEN_NATIVE_BUILD_DIR (configured tree), VIXEN_NATIVE_CTEST (full ctest.exe path).
REM The build is intentionally separate: run build.bat all vixen-ninja-release first.
REM Pass the literal selector "lookdev-hud" to run the four default look-dev states and the HUD
REM producer together. Keeping the exact test list in a file avoids cmd.exe re-parsing regex args.

set "ROOT=%~dp0.."
if defined VIXEN_NATIVE_BUILD_DIR (
    set "BUILD_DIR=%VIXEN_NATIVE_BUILD_DIR%"
) else (
    set "BUILD_DIR=%ROOT%\build\ninja-release"
)
set "CTEST_EXE="
if defined VIXEN_NATIVE_CTEST set "CTEST_EXE=%VIXEN_NATIVE_CTEST%"
if not defined CTEST_EXE for /f "delims=" %%C in ('where ctest 2^>nul') do if not defined CTEST_EXE set "CTEST_EXE=%%C"
if not defined CTEST_EXE if exist "%ProgramFiles%\CMake\bin\ctest.exe" set "CTEST_EXE=%ProgramFiles%\CMake\bin\ctest.exe"
if not exist "%CTEST_EXE%" (
    echo [native-gpu-suite] ERROR: ctest.exe not found: "%CTEST_EXE%". Set VIXEN_NATIVE_CTEST to its full path, or put it on PATH / Program Files\CMake\bin.
    exit /b 2
)
if not exist "%BUILD_DIR%\CTestTestfile.cmake" (
    echo [native-gpu-suite] ERROR: build tree is not configured: %BUILD_DIR% ^(set VIXEN_NATIVE_BUILD_DIR to the configured tree^)
    echo [native-gpu-suite] Run build.bat all vixen-ninja-release first.
    exit /b 2
)

REM VixenRunCTest.cmake runs CTest and fails when an enabled test has no result, which CTest itself does not report.
for %%C in ("%CTEST_EXE%") do set "CMAKE_EXE=%%~dpCcmake.exe"
if not exist "%CMAKE_EXE%" (
    echo [native-gpu-suite] ERROR: cmake.exe not found next to ctest.exe: "%CMAKE_EXE%". Set VIXEN_NATIVE_CTEST to the ctest.exe of a CMake install.
    exit /b 2
)
set RUN_CTEST=-DVIXEN_CTEST_COMMAND="%CTEST_EXE%" -P "%ROOT%\VIXEN\cmake\VixenRunCTest.cmake" --
echo [native-gpu-suite] ctest=%CTEST_EXE%
echo [native-gpu-suite] build=%BUILD_DIR%
echo [native-gpu-suite] device test list: label gpu, excluding native and nightly
REM A lost device leaves every later case hanging until its timeout (T-7061): bound each case, and stop at
REM the first failure or timeout so the queue slot is released. VIXEN_GPU_STOP_ON_FAILURE=0 keeps going.
set "CASE_TIMEOUT=%VIXEN_GPU_CASE_TIMEOUT%"
if not defined CASE_TIMEOUT set "CASE_TIMEOUT=600"
set "STOP_ARG=--stop-on-failure"
if "%VIXEN_GPU_STOP_ON_FAILURE%"=="0" set "STOP_ARG="
REM R884: GPU cases share the device. --parallel is the CTest process width (logical cores); the build's GPU
REM resource spec (vixen-gpu-resources.json: VIXEN_GPU_TEST_SLOTS slots, RESOURCE_GROUPS gpu:1 per GPU case)
REM bounds how many GPU cases run at once. The queue CPU grant (VIXEN_MAX_BUILD_JOBS) is a build width: for a
REM GPU job it is 1-2, which ran the suite one case at a time while each case spent most of its wall in
REM single-threaded driver pipeline compiles (opus-gputest1).
set "TEST_JOBS=%NUMBER_OF_PROCESSORS%"
if not defined TEST_JOBS set "TEST_JOBS=1"
set "SPEC_FILE=%BUILD_DIR%\vixen-gpu-resources.json"
if not exist "%SPEC_FILE%" (
    echo [native-gpu-suite] ERROR: GPU resource spec missing: "%SPEC_FILE%" ^(reconfigure the build tree^)
    exit /b 2
)
echo [native-gpu-suite] test jobs: !TEST_JOBS! ^(GPU cases bounded by the slots in %SPEC_FILE%^)
if /i "%~1"=="lookdev-hud" goto :lookdev_hud
if defined VIXEN_NATIVE_ARGS (
    set VIXEN_PHASE_ARGS=!RUN_CTEST! --test-dir "%BUILD_DIR%" -L "^gpu$" -LE "^(native^|nightly)$" --parallel !TEST_JOBS! --resource-spec-file "!SPEC_FILE!" --timeout %CASE_TIMEOUT% %STOP_ARG% --no-tests=error --output-on-failure !VIXEN_NATIVE_ARGS!
) else (
    set VIXEN_PHASE_ARGS=!RUN_CTEST! --test-dir "%BUILD_DIR%" -L "^gpu$" -LE "^(native^|nightly)$" --parallel !TEST_JOBS! --resource-spec-file "!SPEC_FILE!" --timeout %CASE_TIMEOUT% %STOP_ARG% --no-tests=error --output-on-failure %*
)
goto :run_phase
:lookdev_hud
set "VIXEN_PHASE_ARGS=!RUN_CTEST! --test-dir "%BUILD_DIR%" -L gpu --parallel !TEST_JOBS! --resource-spec-file "!SPEC_FILE!" --timeout %CASE_TIMEOUT% %STOP_ARG% --no-tests=error --output-on-failure --tests-from-file "%ROOT%\tools\native-lookdev-hud.tests""
:run_phase
REM The phase wrapper prints "[phase:native-gpu-suite] alive ..." while the ctest tree uses CPU, so the
REM WSL queue watchdog does not mistake a long silent device test for a dead payload (and still
REM sees a hung one: no CPU growth stops the heartbeat). Arguments travel in an env var, not quoting.
powershell -ExecutionPolicy Bypass -File "%ROOT%\VIXEN\scripts\build\run_with_phase_progress.ps1" -Phase native-gpu-suite -Exe "%CMAKE_EXE%" -ArgLineEnv VIXEN_PHASE_ARGS
exit /b %errorlevel%
