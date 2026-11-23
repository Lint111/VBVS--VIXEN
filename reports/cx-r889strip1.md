# cx-r889strip1 — Round 2 report

The prior report path did not exist in this worktree, so this file records the Round 2 follow-up and its witnesses.

## Regression confirmation

Reproduced both reported regressions on the lane tree containing `e8c34dbc8` (Round 2 starting tip `a36686828`) and verified both pass on the vx11 base `4a129b60e`, using queued Windows-native Release builds and only the two requested tests:

- `BodyInstanceRayMarchRenderTest.SkipMaskExcludesOnlyTargetedInstance`: failed on the lane (49/50); passed on vx11.
- `ShaderCompilerTest.DumpDir_WritesGlslAndSpirvForFreshAndCachedCompiles`: failed on the lane because it expected a dump directory while Release telemetry was compiled out; passed on vx11.

The CPU run that stopped after its first case did not crash or abort. The first case reported an ordinary assertion failure, and the native CPU runner's default stop-on-failure policy ended that run. The full final CPU run completed successfully after the test contract fixes below.

## Changes

- Retargeted the skip-mask test to the visibility data exercised by the surviving dispatch path; it still verifies that only the targeted instance is excluded.
- Updated the dump-directory test to require no dump output when `UNDERSET_NATIVE_BENCHMARK=0` in Release, while preserving the positive fresh-and-cached `.glsl`/`.spv` assertions in the benchmark-enabled build. The positive macro-on case passed independently.
- Aligned NodeLogging and ShaderSourceDir environment-override tests with the R889 Release compile gate: Release verifies the controls are absent, while the enabled build retains positive behavior coverage.
- Fixed the native UI reload fixture and source URL handling discovered during full-suite recovery. It now supplies the complete fragment set and converts filesystem paths to valid `file:///...` source URLs for RmlUi.
- Fixed native runner selection of the configured Release test tree and forwarding of stop/timeout controls through the WSL-to-Windows runner.

## Final witnesses

- **Release build:** queued Windows-native `build.bat all vixen-ninja-release` succeeded (163 build steps); codegen golden checks passed and generated source remained unchanged.
- **R889 benchmark keyword on:** configured the Release `vixen-wsl-benchmark` preset with `UNDERSET_NATIVE_BENCHMARK=ON`, built `ShaderManagementTests`, and ran `ShaderCompilerTest.DumpDir_WritesGlslAndSpirvForFreshAndCachedCompiles`: 1/1 passed. The macro-off behavior was exercised in the full Release CPU suite.
- **UI reload repair:** `test_ui_document_reloader` built successfully; its targeted native test passed 1/1.
- **Full native CPU Release suite:** 1,679 passed, 0 failed; 22 registered cases were disabled/skipped (1,701 CTest entries discovered). No test filter was applied. The final lane's registered CPU inventory is 1,701 entries, versus the 1,776 vx11 count in the dispatch; this reports the full CPU-labeled set available in the final lane tree. Log: `/home/liory/.local/state/undertow/undertow-box-logs/1795292024-test-r2-r889-native-cpu-full-release-final.log`.
- **Full native GPU Release suite:** 1,688 passed, 0 failed; 12 registered cases were skipped (1,700 CTest entries discovered). No test filter was applied. Log: `/home/liory/.local/state/undertow/undertow-box-logs/1795293419-gpu-r2-r889-native-gpu-full-release-final-c7.log`.
- **Long compile case:** `DeclaredPositionRenderTest.CorpusInlineLiteralsMatchRuntimeOperandsAndTape` passed in an isolated queued run with the documented timeout raised to 2,400 seconds (1,312.96 seconds). It also passed in the final full GPU run.

## Recovery notes

- The first full GPU attempt used the default WSL UNC capture root and failed while creating the GlyphSdf cache. The exact test passed after setting `VIXEN_CAPTURE_ROOT` to the lane's local Windows build capture directory; the final full suite used that root.
- An initial full GPU run with that root exposed `ResourceDependencyTrackerTest.ClearPerformanceWithManyResources` at 5,425 μs against its 1,000 μs threshold while 14 CTest workers were active. The isolated test passed, and the final unfiltered full GPU rerun passed all 1,688 runnable tests, including that timing case.
- The native queue refused two admission requests because the requested widths lacked a width-pin explanation; both were retried through the same global queue with its accepted default width / a stated width-pin reason. There were **no resident-core identity timeout refusals**.
- The final Release build and suites ran through `/home/liory/.local/bin/with-test-lock.sh`; no raw build or test command was used.

## Commits and integration state

Round 2 regression repair: `ef8a87493`. Additional suite-contract and native test infrastructure fixes are recorded in the lane history, including `0d2c75e7b`, `dadcb9464`, `63e20f296`, `4d0806f72`, and `ba2f3671d`. The corrected consolidation inbox is included with this report commit. `fd894cfe0` and `origin/wave/authoring-convergence` are ancestors of the lane; no merge was needed. Nothing was pushed and nobody was messaged.

## CONSOLIDATION ISSUES (non-facade deltas this lane needed)

- VIXEN Release build can lose generated target directories after CMake reconfigure
- VIXEN configure workflow accepts repository-root -S without an actionable error
- VIXEN codegen gate needs an explicit merged-SDI regeneration path
- VIXEN native provisioning must supply the pinned Ninja tool automatically
- VIXEN native Release build auto-provisions ccache during configure
- VIXEN affected-test resolver expands a narrow regex to the full correctness build edge
- native GPU suite must rebase queue capture roots onto Windows
- native phase runner can abort on GPU output backpressure
- native VIXEN build can fail at the WSL vsock handoff before payload
- native process-root registration can collide with a stale winroot marker
- native wrapper lacks a focused CTest filter route
- lane worktrees lack a CodeGraph index for required first-pass queries
- Native PowerShell base-comparison builds must inherit UNDERTOW_ROOT
- Native CPU and GPU suite runners should select the configured lane build tree
- Native Windows suite path overrides must bypass WSL path translation
- Native PowerShell test runners must preserve queue setup for Windows suites
- UI reload fixtures must duplicate the registered kit fragment list
- RmlUi stream source URLs need a shared native filesystem path adapter
- Native GPU suite needs a per-test timeout for long shader compile cases
- Native GPU suite stop policy is not forwarded through the WSL runner
- Native mirror sync ignores untracked lane-local suite wrappers
- GPU-labelled test batches can make CPU microbenchmarks exceed their thresholds
