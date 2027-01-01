# Recipe hot reload · hotreload1

placement: VIXEN owns the generic renderer, its registered readers, per-frame storage and GPU retirement.
workaround: The dispatcher started in production main without the assigned branch or worktree. The work is committed on detached HEAD in .claude-worktrees/hotreload1. Keep that worktree until the commits land.
workaround: CTest skipped the affected GPU case in its default translated-device selection. Selected it as the family smoke case with VIXEN_GPU_TEST_SMOKE=1 and a case filter.

## LANDABLE NOW

Base 99b914059239be9b1525818fecaa098c52fafca2 matches the local origin/wave/authoring-convergence. The merge was already up to date. No branch was created or switched, and nothing was pushed.

- fac362b04 prepares and publishes compatible readers and operand buffers, with event-driven CPU and GPU tests.
- ace7041b0 refreshes stale scene data on the same worker before publication. This depends on fac362b04.

The worktree-only instruction excludes the requested external report directory /home/liory/codeman-cases/undertow/reports. This copy is under reports/hotreload1.md in the assigned VIXEN worktree.

## What happens on an edit

The editor and game use RecompileProceduralShader and the existing update poll. The worker analyzes the edited rows, lowers the registry, binds material inputs and camera bounds, assembles the view and uploads the operands into a private ring. Reclaimed rings can reuse unchanged words. A value edit with unchanged compiled code skips reader compilation. A structural edit prepares shader bundles and compute pipelines for the registered readers. The old generation remains drawable throughout.

The frame owner validates all descriptor interfaces and pipeline layouts before exchanging the handles, scene tables and storage together. The downstream dirty graph rebuild and its rollback rebuild have been removed. The prior buffers, shader bundles, pipelines and specialized modules retire with the scene's queue completion and last bound frame slot. An incompatible or broken edit reports failure and keeps the previous generation. A new request supersedes queued input and obsolete completions cannot publish. Explicit capture can still wait for readiness.

A changed camera or instance epoch during compilation triggers one background refresh with the existing upload and readers. Later motion uses normal per-draw validation and binning. If host rows change again, publication still rebinds the current rows. No timing claim is made for this work or driver activity.

The design evidence was Undertow origin/main-wave reports/editstall1/README.md and renderer.patch (blob c2ccf525d7a07db0545bb664c4793a18a81aa2a9). Current VIXEN already had background lowering, per-reader warmers, per-slot changes and queue-based retirement. The staged replay host, scheduling changes and content-specific emission optimization were left out. No parallel loader or authoring switch was added.

## Checks

All jobs went through lane-job.sh and the live queue with agent hotreload1. Logs are in /home/liory/scripts/codex-runs/codex-hotreload1-0101.jobs/ with the identifiers below.

| Check | Result | Log identifier |
|---|---|---|
| vixen-wsl Release configure with BUILD_TESTS=ON and FETCHCONTENT_FULLY_DISCONNECTED=ON | Shared source store and cached SDK reused. No dependency clones observed | bf3d70c5 |
| Base VixenApp, preview fence, two recipe codegen targets and procedural render | Built. Baseline CTest had 21 passes and 9 skips | 48ffd8b3, 0ad74162 |
| Initial application and RenderGraph build and focused checks | Built. 26 passed and 17 skipped. Affected GPU case passed when selected as smoke | 1eee819c, 03a25e68, d957c0c2 |
| VixenApp and vixen_editor_session with six affected test targets | Built. 167 passed, 27 skipped, 2 disabled and 0 failed. Selected publication smoke passed separately | c3cf701e, b2303dc9, 88e713f2 |
| Final view refresh and editor rebuild, then focused CTest | Built. 10 of 10 passed including the selected GPU case with a scene change during reload | c295625b, c6c000f6 |

The CPU worker test uses latches to hold a build while replacing queued input and verifies failure preserves the last program. The GPU lifetime test executes every scene slot while an edit is held, inspects mapped words, bounds, glyphs and materials, refreshes after SetInstances, then rejects a later activation. Its reader activation is a test callback. The preview-fence and warmer tests also passed. No timing matrix, profiler, or fixed-sleep verdict was used.

## Remaining verification and integration

- The editor session executable built. VIXEN/cmake/VixenTesting.cmake disables direct GPU session tests on translated Dozen. Native editor reader exchange and visual continuity remain unverified. Useful native cases include EditorSession.StructuralEditPublishesOnceWithoutAnExpiryCompile, InputValuesGoLiveTogetherWithTheProgramThatReadsThem and FailedShaderActivationKeepsThePreviousPictureAndAllowsRetry.
- Only compatible interfaces can swap. An incompatible edit leaves the old picture available. The full native VIXEN suite remains a batch check.
- The committed gipipeline1 branch overlaps VIXEN/libraries/RenderGraph/include/Nodes/DistanceBricks.h and VIXEN/libraries/RenderGraph/src/Nodes/BodyOctreeSceneNode.cpp. Preserve the prefix flag, upload lifetime, layout keys and light data when integrating. No files in that worktree were accessed.
- No outstanding design decision. The controller needs to land the detached commits by SHA.

## CONSOLIDATION ISSUES (non-facade deltas this lane needed)

- proposed: Let a lane select its affected GPU smoke case on translated Vulkan
- proposed: Update the lane proposal command to supply required tier and effort tags
- proposed: Provision the assigned VIXEN lane branch and worktree before dispatch
