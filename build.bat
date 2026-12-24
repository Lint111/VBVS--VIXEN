@echo off
setlocal EnableDelayedExpansion
REM ===========================================================================
REM VIXEN Windows build launcher (tracked, path-agnostic).
REM
REM Discovers the toolchain instead of hardcoding paths, so it works on any
REM machine / VS edition / clone location:
REM   - vcvars64.bat  : located via vswhere (ships with every VS 2017+ at a
REM                      fixed Installer path); no VS year/edition assumptions.
REM   - cmake         : taken from PATH (where cmake), with a well-known
REM                      install-dir fallback.
REM   - repo root     : derived from this script's own location (%~dp0).
REM   - ccache/sccache: CCACHE_DIR / CCACHE_MAXSIZE (ccache) and SCCACHE_DIR /
REM                     SCCACHE_CACHE_SIZE (sccache fallback) default here but a
REM                     user-set value wins (shared compiler cache; see the
REM                     vixen-ninja preset, which sets /Z7 so MSVC debug builds
REM                     are cacheable). ccache is preferred when present/auto-
REM                     provisioned (ProvisionCcache.cmake) because sccache
REM                     cannot cache MSVC precompiled headers — see
REM                     CMakeLists.txt's USE_CCACHE block.
REM
REM Usage:
REM   build.bat [provision^|configure^|build^|all] [preset-name] [target-name]
REM     provision   check the pinned Windows-native toolchain; stop with exit code 40 if a tool is not found
REM     provision install   download and install the pinned tools that are not found
REM     configure   run only the CMake configure/generate for the preset
REM     build       run only the build for the preset (configure first)
REM     all         configure then build (DEFAULT)
REM   preset-name defaults to vixen-ninja.
REM   target-name  optional CMake target to build instead of the full graph
REM                (e.g. VixenApp, or a single test binary). Omit to build
REM                everything, as before.
REM
REM From WSL (including SSH shells, whose PATH has no cmd.exe) use tools/vixen-native.sh instead of
REM calling cmd.exe by hand: it finds cmd.exe, keeps the Windows batch path intact, syncs a per-lane
REM checkout under /mnt/c/vixen-native, runs 'provision' when the pinned tools are missing and then
REM runs this script. See its --help.
REM
REM The gitignored _ninja_*.bat launchers are personal overrides; this is the
REM shared, committed entry point.
REM
REM Env vars honored by the configure/build steps (see run_configure_locked.ps1 /
REM run_build_with_summary.ps1):
REM   VIXEN_BUILD_LOCK_TIMEOUT  seconds to wait for the machine-wide configure OR build lock
REM                             before giving up (default 1800 = 30 min; one knob for both --
REM                             they are separate locks, see run_configure_locked.ps1's header)
REM   VIXEN_SKIP_BUILD_LOCK=1   bypass BOTH locks entirely (the box queue's UT_QUEUE_CREDITS bypasses only the build lock)
REM   VIXEN_BINARY_DIR         configure and build in this directory instead of the preset's binaryDir.
REM                             A fresh one sidesteps a build tree whose Ninja metadata is unusable
REM                             (e.g. "ninja: error: failed recompaction: Permission denied").
REM   VIXEN_MAX_BUILD_JOBS      cap on concurrent ninja jobs (default ~75% of
REM                             logical cores; tools/vixen-native.sh derives it as node
REM                             width capped by the Windows memory available when the build
REM                             starts, R847.4; the queue grant sets admission only)
REM   VIXEN_QUEUE_TICKET_ID     if you registered a build_queue.ps1 ticket before
REM                             calling this script, set this to its TicketId and
REM                             it is auto-released when the build finishes/fails/
REM                             crashes - you do not need to call -Release yourself.
REM   VIXEN_BUILD_ID            distinguishes this build's log/status among concurrent
REM                             builds from other worktrees/agents. Defaults to this
REM                             checkout's own directory name (so a worktree's builds
REM                             are self-identifying with zero setup); set explicitly
REM                             for something more specific (e.g. a task/ticket name).
REM                             Printed as the first line of build output and in the
REM                             BUILD SUMMARY footer - note it so you can find your
REM                             build's log (%%TEMP%%\vixen_build_<id>.log) later.
REM ===========================================================================

set "ACTION=%~1"
if "%ACTION%"=="" set "ACTION=all"
set "PRESET=%~2"
if "%PRESET%"=="" set "PRESET=vixen-ninja"
set "TARGET=%~3"

REM --- repo root = this script's directory (VIXEN/ is the CMake source dir) ---
set "REPO_ROOT=%~dp0"
if "%REPO_ROOT:~-1%"=="\" set "REPO_ROOT=%REPO_ROOT:~0,-1%"

REM A worktree reached by a WSL UNC path (\\wsl.localhost\...) is refused for everything but provision:
REM there the compiler reads every source and header over 9P. Measured on ws (2026-12-21): the same 264
REM units took 262125 unit-seconds on such a tree and 2791 on C: (median 88x per unit), and six
REM framegate0b-w3 builds ran into the queue's 3 h limit.
if "%REPO_ROOT:~0,2%"=="\\" if /i not "%ACTION%"=="provision" (
    echo [build] ERROR: refusing to %ACTION% from a WSL or network path: %REPO_ROOT%
    echo [build] Every compile would read its headers over the network share, about 88 times slower than on C:.
    echo [build] Build the committed tip in the native checkout instead ^(run in WSL, from this worktree^):
    echo [build]   tools/vixen-native.sh --lane NAME build %ACTION% %PRESET% %TARGET%
    echo [build] On a detached HEAD, name the commit first and pass it:
    echo [build]   git branch native/NAME HEAD
    echo [build]   tools/vixen-native.sh --lane NAME --branch native/NAME build %ACTION% %PRESET% %TARGET%
    exit /b 3
)
REM cmd.exe cannot use a UNC path as its working directory, so provision re-runs from a pushd-mapped
REM drive letter; the guard variable stops the re-run from mapping again.
if "%REPO_ROOT:~0,2%"=="\\" if not defined VIXEN_BUILD_MAPPED (
    pushd "%REPO_ROOT%"
    if errorlevel 1 (echo [build] ERROR: could not map "%REPO_ROOT%" to a drive letter. & exit /b 1)
    set "VIXEN_BUILD_MAPPED=1"
    echo [build] mapped   : %REPO_ROOT% -^> !CD!
    call "!CD!\build.bat" %*
    set "MAPPED_RC=!errorlevel!"
    popd
    exit /b !MAPPED_RC!
)
set "SRC_DIR=%REPO_ROOT%\VIXEN"
if not exist "%SRC_DIR%\CMakePresets.json" (
    echo [build] ERROR: CMakePresets.json not found under "%SRC_DIR%".
    echo [build] Run this script from the repository root ^(it locates itself via %%~dp0^).
    exit /b 1
)

REM Provision before checking for CMake or Visual Studio; this command must work on a
REM machine that has neither installed. It is the single Windows-native setup entry point.
if /i "%ACTION%"=="provision" goto :do_provision

REM Bring pinned tool paths into this process without changing the machine environment.
REM The provisioner owns these ignored cache files and records only verified versions.
for %%T in (git python ninja dotnet) do (
    set "TOOL_BIN_FILE=%SRC_DIR%\.win-native-toolchain\%%T-bin.txt"
    set "TOOL_BIN_DIR="
    if exist "!TOOL_BIN_FILE!" (
        set /p "TOOL_BIN_DIR="<"!TOOL_BIN_FILE!"
        if exist "!TOOL_BIN_DIR!" set "PATH=!TOOL_BIN_DIR!;!PATH!"
    )
)
set "CMAKE_PIN_FILE=%SRC_DIR%\.win-native-toolchain\cmake-exe.txt"
set "CMAKE_EXE="
if exist "%CMAKE_PIN_FILE%" set /p "CMAKE_EXE="<"%CMAKE_PIN_FILE%"
if defined CMAKE_EXE if not exist "%CMAKE_EXE%" set "CMAKE_EXE="
set "VULKAN_ROOT_FILE=%SRC_DIR%\.win-native-toolchain\vulkan-sdk-root.txt"
if exist "%VULKAN_ROOT_FILE%" set /p "VULKAN_SDK="<"%VULKAN_ROOT_FILE%"

REM The native preset's build directories mirror CMakePresets.json. Passing the binary path
REM explicitly lets CMake/Ninja run while cmd.exe stays on a drvfs cwd, even when this
REM worktree itself is reached through the WSL UNC share.
set "BUILD_DIR="
if /i "%PRESET%"=="vixen-ninja" set "BUILD_DIR=%SRC_DIR%\..\build\ninja"
if /i "%PRESET%"=="vixen-ninja-release" set "BUILD_DIR=%SRC_DIR%\..\build\ninja-release"
if /i "%PRESET%"=="vixen-wsl" set "BUILD_DIR=%SRC_DIR%\..\build\wsl"
if /i "%PRESET%"=="vixen-wsl-debug" set "BUILD_DIR=%SRC_DIR%\..\build\wsl-debug"
set "BINARY_DIR_ARG="
if defined VIXEN_BINARY_DIR set "BUILD_DIR=%VIXEN_BINARY_DIR%"
if defined VIXEN_BINARY_DIR set "BINARY_DIR_ARG=-BinaryDir \"%VIXEN_BINARY_DIR%\""

REM CMake binds a build tree to the source path that configured it. A tree left by an earlier run
REM through the UNC path or under another mapped drive letter would be rejected, so move it aside
REM (never delete it) and let this run configure a fresh one under the current path.
if defined BUILD_DIR for %%I in ("%BUILD_DIR%") do set "BUILD_DIR=%%~fI"
if defined BUILD_DIR if exist "%BUILD_DIR%\CMakeCache.txt" (
    set "CACHED_SRC="
    for /f "tokens=1* delims==" %%A in ('findstr /b /c:"CMAKE_HOME_DIRECTORY:INTERNAL=" "%BUILD_DIR%\CMakeCache.txt"') do set "CACHED_SRC=%%B"
    set "WANTED_SRC=%SRC_DIR:\=/%"
    if defined CACHED_SRC if /i not "!CACHED_SRC!"=="!WANTED_SRC!" (
        set "STALE_DIR="
        for /l %%N in (1,1,99) do if not defined STALE_DIR if not exist "%BUILD_DIR%.stale-%%N" set "STALE_DIR=%BUILD_DIR%.stale-%%N"
        if not defined STALE_DIR (echo [build] ERROR: no free "%BUILD_DIR%.stale-N" name; remove old ones. & exit /b 1)
        echo [build] build tree at "%BUILD_DIR%" was configured for "!CACHED_SRC!", not "!WANTED_SRC!".
        echo [build] moving it aside to "!STALE_DIR!"; delete it once it is no longer needed.
        move "%BUILD_DIR%" "!STALE_DIR!" >nul
        if errorlevel 1 (echo [build] ERROR: could not move the stale build tree aside. & exit /b 1)
    )
)

REM --- discover vcvars64.bat via vswhere ---
set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
if not exist "%VSWHERE%" (
    echo [build] ERROR: vswhere.exe not found at "%VSWHERE%".
    echo [build] Install Visual Studio 2017 or newer ^(the C++ workload^), or run from a
    echo [build] Developer Command Prompt so vcvars is already in the environment.
    exit /b 1
)
set "VSINSTALL="
for /f "usebackq tokens=*" %%i in (`"%VSWHERE%" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VSINSTALL=%%i"
if "%VSINSTALL%"=="" (
    echo [build] ERROR: no Visual Studio install with the C++ x64 toolchain was found.
    echo [build] Install the "Desktop development with C++" workload.
    exit /b 1
)
set "VCVARS=%VSINSTALL%\VC\Auxiliary\Build\vcvars64.bat"
if not exist "%VCVARS%" (
    echo [build] ERROR: vcvars64.bat not found at "%VCVARS%".
    exit /b 1
)
call "%VCVARS%" >nul
if errorlevel 1 (echo [build] ERROR: vcvars64.bat failed. & exit /b 1)

REM --- discover cmake (verified provisioner pin, then PATH, then standard install) ---
if not defined CMAKE_EXE for /f "usebackq tokens=*" %%c in (`where cmake 2^>nul`) do (set "CMAKE_EXE=%%c" & goto :cmake_found)
if not defined CMAKE_EXE if exist "%ProgramFiles%\CMake\bin\cmake.exe" set "CMAKE_EXE=%ProgramFiles%\CMake\bin\cmake.exe"
:cmake_found
if "%CMAKE_EXE%"=="" (
    echo [build] ERROR: cmake not found on PATH or under "%ProgramFiles%\CMake\bin".
    echo [build] Install CMake 3.21+ and ensure it is on PATH.
    exit /b 1
)

REM --- shared compiler-cache defaults (user-set values win) ---
if not defined CCACHE_DIR set "CCACHE_DIR=%SystemDrive%\ccache"
if not defined CCACHE_MAXSIZE set "CCACHE_MAXSIZE=60G"
if not defined SCCACHE_DIR set "SCCACHE_DIR=%SystemDrive%\sccache"
if not defined SCCACHE_CACHE_SIZE set "SCCACHE_CACHE_SIZE=20G"

REM --- build ID default: this checkout's own directory name (e.g. a worktree folder like
REM     "graph-node-linkage-inc1"), so builds are self-identifying with zero setup. A bare
REM     "VIXEN" (the main checkout) is also a valid, distinguishing default. ---
if not defined VIXEN_BUILD_ID (
    for %%D in ("%REPO_ROOT%") do set "VIXEN_BUILD_ID=%%~nxD"
)

echo [build] VS       : %VSINSTALL%
echo [build] cmake    : %CMAKE_EXE%
echo [build] source   : %SRC_DIR%
echo [build] preset   : %PRESET%
echo [build] action   : %ACTION%
if not "%TARGET%"=="" (echo [build] target   : %TARGET%) else (echo [build] target   : ^(full build^))
echo [build] buildId  : %VIXEN_BUILD_ID% ^(distinguishes this build's log/status among concurrent builds^)
echo [build] ccache   : %CCACHE_DIR% ^(max %CCACHE_MAXSIZE%^; preferred - caches MSVC PCH^)
echo [build] sccache  : %SCCACHE_DIR% ^(max %SCCACHE_CACHE_SIZE%^; fallback only^)

if /i "%ACTION%"=="configure" goto :do_configure
if /i "%ACTION%"=="build"     goto :do_build
if /i "%ACTION%"=="all"       goto :do_all
echo [build] ERROR: unknown action "%ACTION%" ^(expected provision^|configure^|build^|all^).
exit /b 1

:do_provision
set "PROVISION_ARG="
if /i "%~2"=="install" set "PROVISION_ARG=-Install"
powershell -NoProfile -ExecutionPolicy Bypass -File "%SRC_DIR%\cmake\provision-windows-native.ps1" %PROVISION_ARG%
exit /b %errorlevel%

:do_configure
call :run_configure_locked
exit /b %errorlevel%

:do_build
call :run_build_locked
exit /b %errorlevel%

:do_all
call :run_configure_locked
if errorlevel 1 (echo [build] configure FAILED. & exit /b 1)
call :run_build_locked
exit /b %errorlevel%

REM ---------------------------------------------------------------------------
REM run_configure_locked: run `cmake --preset` (Fix 11) holding a SEPARATE
REM machine-wide configure lock (Global\VixenConfigureLock, distinct from the
REM build lock below) for its duration. Closes a real race: FETCHCONTENT_BASE_DIR
REM is ONE shared directory across every worktree on this machine (see
REM CMakeLists.txt), and CMake's FetchContent clone/recompaction runs during
REM CONFIGURE, not build -- two worktrees configuring at the same moment could
REM both write into the SAME shared FetchContent subbuild unserialized, since
REM this action previously called `cmake --preset` directly with no lock at
REM all. Uses the same VIXEN_BUILD_LOCK_TIMEOUT/VIXEN_SKIP_BUILD_LOCK env vars
REM as the build lock (one pair of knobs, not two) -- see
REM run_configure_locked.ps1 for why this is a SEPARATE lock from the build one
REM (different contended resource; must not serialize configure behind another
REM worktree's multi-minute build, and cannot deadlock since the two locks are
REM never held simultaneously).
REM ---------------------------------------------------------------------------
:run_configure_locked
if not defined VIXEN_BUILD_LOCK_TIMEOUT set "VIXEN_BUILD_LOCK_TIMEOUT=1800"
set "SKIP_LOCK_ARG="
if "%VIXEN_SKIP_BUILD_LOCK%"=="1" set "SKIP_LOCK_ARG=-SkipLock"
powershell -ExecutionPolicy Bypass -File "%SRC_DIR%\scripts\build\run_configure_locked.ps1" -CMakeExe "%CMAKE_EXE%" -Preset "%PRESET%" -SourceDir "%SRC_DIR%" %BINARY_DIR_ARG% -LockTimeoutSeconds %VIXEN_BUILD_LOCK_TIMEOUT% %SKIP_LOCK_ARG%
exit /b %errorlevel%

REM ---------------------------------------------------------------------------
REM run_build_locked: run the build (Fix 7/8), holding the machine-wide build
REM lock for its duration (Fix 9 — only one build runs at a time across all
REM worktrees/agents on this machine; concurrent builds contend for the same
REM CPU/IO and make ALL of them slower, not faster). The lock acquire/release
REM lives INSIDE run_build_with_summary.ps1 (same process, plain try/finally on
REM a Mutex) rather than a separate wrapper script shelling out to this one —
REM an earlier design with a separate acquire_build_lock.ps1 passing the build
REM command through as a string hung indefinitely on nested argument quoting
REM across 3 process layers. VIXEN_BUILD_LOCK_TIMEOUT overrides the default
REM 30-minute wait; set VIXEN_SKIP_BUILD_LOCK=1 to bypass entirely (e.g. a
REM machine known to be otherwise idle, or CI with its own scheduling).
REM ---------------------------------------------------------------------------
:run_build_locked
if not defined VIXEN_BUILD_LOCK_TIMEOUT set "VIXEN_BUILD_LOCK_TIMEOUT=1800"
set "SKIP_LOCK_ARG="
if "%VIXEN_SKIP_BUILD_LOCK%"=="1" set "SKIP_LOCK_ARG=-SkipLock"
REM Under the box queue (UT_QUEUE_CREDITS is forwarded by tools/vixen-native.sh) the queue has already
REM admitted this as the one full-width build on the node (R847) and sized -j to its grant, so waiting on
REM the machine-wide mutex here only adds a second, blind queue. Direct runs keep the lock.
if defined UT_QUEUE_CREDITS set "SKIP_LOCK_ARG=-SkipLock" & echo [build] build lock skipped: running under the box queue ^(UT_QUEUE_CREDITS=%UT_QUEUE_CREDITS%^)
set "TARGET_ARG="
if not "%TARGET%"=="" set "TARGET_ARG=-Target \"%TARGET%\""
set "TICKET_ARG="
if not "%VIXEN_QUEUE_TICKET_ID%"=="" set "TICKET_ARG=-QueueTicketId \"%VIXEN_QUEUE_TICKET_ID%\""
set "BUILDID_ARG="
if not "%VIXEN_BUILD_ID%"=="" set "BUILDID_ARG=-BuildId \"%VIXEN_BUILD_ID%\""
set "BUILD_DIR_ARG="
if not "%BUILD_DIR%"=="" set "BUILD_DIR_ARG=-BuildDir \"%BUILD_DIR%\""
powershell -ExecutionPolicy Bypass -File "%SRC_DIR%\scripts\build\run_build_with_summary.ps1" -CMakeExe "%CMAKE_EXE%" -Preset "%PRESET%" %BUILD_DIR_ARG% -LockTimeoutSeconds %VIXEN_BUILD_LOCK_TIMEOUT% %SKIP_LOCK_ARG% %TARGET_ARG% %TICKET_ARG% %BUILDID_ARG% -StreamProgress
exit /b %errorlevel%
