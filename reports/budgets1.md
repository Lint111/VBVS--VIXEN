# Renderer budgets and station lamps

## Native baseline

The assigned branch fast-forwarded from 7941bf441 to e702399560bd27843951427fa25dd549c78ebacd. It already contained origin/wave/authoring-convergence at 99b914059. The scope covers RenderGraph core, settings schema and store, light-node layout, VixenApp and planet capture. Jobs used lane-job and the live queue with agent budgets1. Log IDs below identify files under ~/scripts/codex-runs/codex-budgets1-0101.jobs/20270101T090545Z-2858122-*.log.

- A. `bash tools/vixen-native.sh --lane budgets1 build all vixen-ninja-release test_rendergraph_core` exited 1 at libraries/Text/CMakeLists.txt:5 (e750a5c4). The Codex checkout depth defeated provider discovery. Verified both generated text shader files, set UNDERTOW_ROOT=/home/liory/projects/undertow and forwarded the handoff's RestoreFallbackFolders through WSLENV using the native lane's empty .tmp/nuget-fallback. The same command built fresh (9a3fbcce). Core passed 122/122 (30ba749f).
- B. No missing generated inputs after provider resolution. The native render_settings_check (d813199b) and light_nodes_check (3a9e3b6d) built and verified the settings schema, store, render systems and light layout. No golden updates.
- C. No exclusion needed. The first `bash tools/vixen-native.sh --lane budgets1 build build vixen-ninja-release vixen_planet_capture` (2e130032) returned 0 with a shared log IOException and no executable. The isolated build linked the executable (7420685a).

## Probe addressing

With 9×8×8 probes and amortization 3, the old dispatch launched 171 groups. Group 170 on rotation 2 selects probe 512, below the shader's 576-probe guard. Ray 0 then writes slot 131072 in a 131072-slot buffer. At the default amortization of 8 the old 64 groups instead leave the extra probes unvisited. Blindly allocating the full 64³ grid would require a 65536-wide visibility atlas and a 2 GiB request buffer.

## Station

439191975 moved the two lamps from local x = −6.5 m to −10.5 m. Both are visible as small bright points around (410,317) and (309,402) in both new 720×720 images. The hull remains dark. The 150-lamp lattice, camera and exposure stayed unchanged. Inspected all four original frames from separate GPU jobs.

| View | e70239956 | 439191975 |
|---|---|---|
| C4b | [before](budgets1-visual/before-C4b.png) e4c80441 | [after](budgets1-visual/after-C4b.png) c151ee7c |
| C4c | [before](budgets1-visual/before-C4c.png) f68ef994 | [after](budgets1-visual/after-C4c.png) a5f9e939 |

## Budget resolution

The only new settings kind is [DeviceBudgets](../VIXEN/application/main/modules/device/DeviceBudgets.cs). It declares lighting, staging and upload shares. The generated settings store loads the shares alongside the existing photon settings. A positive frame_ray_cap pins the target. Zero selects automatic sizing.

- The visibility wave supplies the previous measured mean time per 64-lane group from TiledDispatch and GpuChunkCost. The lighting share of the timeline frame divided by that cost estimates affordable groups. Above 100% average GPU utilization the estimate falls proportionally. Changes inside the existing 25% hysteresis band keep the last value. Cold devices use the lighting share of the number of generated hit records fitting maxStorageBufferRange. That is a capacity estimate. The wave measures visibility work and does not isolate time per bounced ray.
- Mandatory visibility always runs. For nonempty views the rotating set takes at least one whole walk, scaling by target divided by full demand up to complete coverage. Full demand includes three rays per bounce per potential walk. The existing four samples per cell describe the shader's four spatial strata. The actual walk dispatch follows the resolved count. Overload reduces sampling density, including before mandatory rays exhaust the target. The target is soft. A change logs target, mandatory work, selected and available walks and the estimated overrun. The overrun is an estimate based on bounce limits.
- DeviceBudgetManager receives frame events for its live budget refresh. Its staging quota follows local heap size. The pending byte threshold is the smallest of the storage range, the upload share of staging, and a submission's share of staging. The frame and submission windows determine the command buffer count. The device allocation limit constrains pending upload count. Pool buckets and prewarming follow the same quota and batch size. Overlarge individual copies fail admission before copying. Transfer bandwidth is not measured by this path. Synchronous mapped scene publication remains atomic.
- MultiDispatch uses the graph timeline unless an explicit frame override is present. Capped queues admit one batch when its calibrated upper bound plus the newest outstanding batch exceeds two submission windows. Missing estimates reserve a full window. R503's ceiling and native frame pacing remain intact.
- Probe dimensions and rotation are frozen when the graph creates the config node. Both atlases, all three buffers and the dispatches share those values. The graph precedes device creation, so grids beyond portable Vulkan limits shrink with a warning. This preserves anisotropic grids such as 64×1×1. The existing shader workgroup size is unchanged.

## Checks after implementation

The native app linked the probe fix (1b6dfc41). Both initial probe regressions passed (bbec4a05). Native render_settings_regen (3a8c1797) emitted three files. Copied those outputs to source, committed them in da2e441a3 and restored only those generated outputs in the native build copy for clean synchronization. Both settings checks passed (4f066909). The budget core build (97024b63) passed six focused tests (760da656). The settings suite passed 10/10 (48c5fd15). Before changing queue depth all 12 existing SubmitRecord tests passed (2c7556db).

## GPU overload witness

The tracking suite passed 104/104 (e05486f4), including the new fake-timeline test across submission records. The app rebuilt (46690fdc) and C4b with indirect transport and enabled 9×8×8 probes passed (9c6ec54a). The output confirmed probe gather and apply. The capture did not relay the graph's node log, so 739b66d5f also emits changed budgets to stderr. Rebuilt the native app (78537844), then ran two separate GPU correctness jobs. No timing matrix or profiler was run.

| C4b settings | Target | Walks out of 32,400 | Estimated overrun | Picture |
|---|---:|---:|---:|---|
| [Auto](budgets1-auto.json), cold | 22,369,621 | 32,400 | 0 | |
| Auto, first adjustment | 844,457 | 19,192 | 422,647 | |
| Auto, last adjustment | 631,649 | 14,355 | 577,411 | [Auto](budgets1-visual/resolved-C4b.png) |
| [Pinned](budgets1-overload.json) | 500,000 | 11,363 | 673,156 | [Overload](budgets1-visual/overload-C4b.png) |

Both 720×720 runs passed and had 1,036,800 mandatory rays. The whole hull is easier to see with indirect transport enabled. Both views retain orange light on the hull discs and differ in the shading along the spine. The images are separate samples, so individual pixels can vary. Job logs 6b18eddd and 90532a06 report settings hashes 4dd2d962c2156446 and 01c246e00dbc5dcb respectively. The budget lines are in the raw queue logs under ~/.local/state/undertow/undertow-box-logs/1798797513-gpu-budgets1:{resolved,overload}-C4b.log. Neither contained a Vulkan validation diagnostic.

## Landing notes

All 264 CPU tests passed across core (126), tracking (104), settings (10) and budget manager integration (24, build 7bb1dabe and run 31fbb7f9). The final light_nodes_check passed (0f752a1b). All seven native GPU capture jobs passed, including the first automatic check and both final budget witnesses.

The lane includes origin/wave/authoring-convergence at 99b914059. The lander's sun comparison removal was absent from that ref and lane-gipipeline1 when checked. This lane does not edit the comparison path. No push. The final core build (d8982289) passed 126/126 (6fbfaaf8). The scoped native checks cover the changed renderer, generated contracts, CPU suites and GPU captures. No standalone Undertow or kernel changes.

The code commits after the station move were 9a1e3fc94 (probe layout), 97ff147da and da2e441a3 (declaration and generated store), 1d99356c0 (budget resolution), e668bfdf5 (settings test), 8a725dea7 (queue depth), fd37c70eb (multi-dispatch timeline) and 739b66d5f (capture reporting).

## Consolidation issues

- Resolve the Undertow provider for native builds from .codex-worktrees
- Provision the native NuGet fallback directory in the build wrapper
- Reject native build log collisions that report false success
- Return generated settings from the native build to the source checkout
- Expose measured group cost to dependent work budgets through graph declarations
- Provide a tracked location for selected visual witnesses
- Route budget changes to headless capture logs
