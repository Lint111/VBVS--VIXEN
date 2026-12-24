@echo off
setlocal EnableExtensions EnableDelayedExpansion
REM The affected correctness set from rt6's native GPU witness. CTest owns per-test GPU
REM reservations through the checked-in resource spec; this tracked tool starts CTest through VixenRunCTest.cmake.

set "ROOT=%~dp0.."
if defined VIXEN_NATIVE_BUILD_DIR (
    set "BUILD_DIR=%VIXEN_NATIVE_BUILD_DIR%"
) else (
    set "BUILD_DIR=%ROOT%\build\ninja-release"
)
set "RESOURCE_SPEC=%BUILD_DIR%\vixen-gpu-resources.json"
set "CTEST_EXE="
if defined VIXEN_NATIVE_CTEST set "CTEST_EXE=%VIXEN_NATIVE_CTEST%"
if not defined CTEST_EXE for /f "delims=" %%C in ('where ctest 2^>nul') do if not defined CTEST_EXE set "CTEST_EXE=%%C"
if not defined CTEST_EXE if exist "%ProgramFiles%\CMake\bin\ctest.exe" set "CTEST_EXE=%ProgramFiles%\CMake\bin\ctest.exe"
if not exist "%CTEST_EXE%" (
    echo [native-affected-gpu] ERROR: ctest.exe not found: "%CTEST_EXE%". Set VIXEN_NATIVE_CTEST to its full path, or put it on PATH / Program Files\CMake\bin.
    exit /b 2
)
if not exist "%BUILD_DIR%\CTestTestfile.cmake" (
    echo [native-affected-gpu] ERROR: build tree is not configured: %BUILD_DIR%
    exit /b 2
)
if not exist "%RESOURCE_SPEC%" (
    echo [native-affected-gpu] ERROR: GPU resource spec is missing: %RESOURCE_SPEC%
    exit /b 2
)
if not defined VIXEN_GPU_TEST_SLOTS (
    echo [native-affected-gpu] ERROR: VIXEN_GPU_TEST_SLOTS was not derived from the build's resource spec.
    exit /b 2
)
if not "%VIXEN_GPU_TEST_SLOTS%"=="" for /f "delims=0123456789" %%N in ("%VIXEN_GPU_TEST_SLOTS%") do (
    echo [native-affected-gpu] ERROR: invalid GPU slot count: %VIXEN_GPU_TEST_SLOTS%
    exit /b 2
)
if %VIXEN_GPU_TEST_SLOTS% LEQ 0 (
    echo [native-affected-gpu] ERROR: GPU slot count must be positive: %VIXEN_GPU_TEST_SLOTS%
    exit /b 2
)

REM VixenRunCTest.cmake runs CTest and fails when an enabled test has no result, which CTest itself does not report.
for %%C in ("%CTEST_EXE%") do set "CMAKE_EXE=%%~dpCcmake.exe"
if not exist "%CMAKE_EXE%" (
    echo [native-affected-gpu] ERROR: cmake.exe not found next to ctest.exe: "%CMAKE_EXE%". Set VIXEN_NATIVE_CTEST to the ctest.exe of a CMake install.
    exit /b 2
)
set "AFFECTED_INCLUDE=LookdevCapture|Recipe|UberShader|Glyph|SwitchCost|DeclaredPosition|NestedInvocation"
set "AFFECTED_EXCLUDE=HeadlessStarfieldGraph\.CompareIndependentCaptures|TextShapingFixture|SdiVariantMerge\.(PushConstantMemberGating|PushMemberOffsetConflictFails|MergedEmissionUsesTypedIntegerVectorsInPushBlock)|UiInputForwarder\.(InspectorFieldCommitsASelectorAndARefusedValueSnapsBack|KitNudgeAndScrubCommitTheSameSelectorPathAsTyping)|UiDocumentReloaderTest\.KitFragmentsAreDependenciesOfEveryDocumentAndABrokenOneIsLocated|editor_capture|CacheEnvelope\.ConcurrentWritersOnlyPublishCompletePayloads|RecipeGlslOpcodeCoverage\.CorpusCoversEveryValidOpcode|DeclaredPositionRenderTest\.CorpusInlineLiteralsMatchRuntimeOperandsAndTape|ShaderReflectionCacheTest\.(WarmBuildRestoresReflectionAndRegeneratesIdenticalSdi|CorruptOrTruncatedPayloadIsRejected)|BulkMaterializationIntegrationTest\.CpuRecipeOneVsNWorkerCanonicalHashParity|Provision\.(GdbDependencyPackages|GpuEnvironmentScript|WindowingFailure)|Native\.VixenTestClassApplyLoadContext"
echo [native-affected-gpu] ctest=%CTEST_EXE%
echo [native-affected-gpu] build=%BUILD_DIR%
echo [native-affected-gpu] resource-spec=%RESOURCE_SPEC% gpu-slots=%VIXEN_GPU_TEST_SLOTS%
echo [native-affected-gpu] selection: label gpu, excluding native/nightly; same include/exclude set as rt6-scratch suite
"%CMAKE_EXE%" -DVIXEN_CTEST_COMMAND="%CTEST_EXE%" -P "%ROOT%\VIXEN\cmake\VixenRunCTest.cmake" -- --test-dir "%BUILD_DIR%" -L "^gpu$" -LE "^(native|nightly)$" -R "!AFFECTED_INCLUDE!" -E "!AFFECTED_EXCLUDE!" --timeout 600 --no-tests=error --output-on-failure -j%VIXEN_GPU_TEST_SLOTS% --resource-spec-file "%RESOURCE_SPEC%"
exit /b %errorlevel%
