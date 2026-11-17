# opus-photonvis1: do the photon passes reach the screen?

Status: **DONE** (round 2, after owner ruling R897.7). Round 1 stopped at a design question because there was no wiring defect to fix; the owner chose A7. Debug views, the diagnostic fix and the bench-row removal are on the lane branch; the review sheet is ready.

VIXEN lane branch `lane-photonvis1` (base `origin/wave/authoring-convergence` 8c0bf73c3), tip **b86924a88**. Native tree `C:\vixen-native\photonvis1`, Release (`vixen-ninja-release`).

Review sheet: `/home/liory/codeman-cases/undertow/reports/opus-photonvis1-visual/opus-photonvis1-review.png` (the single debug views are in the same folder).

## Answer in one paragraph

The photon contribution is not lost between the stages. **It never enters the shading at all.** No shader and no graph node reads `PhotonCellTable`. `PhotonDeposit.comp` and `PhotonCellFold.comp` write it, `PhotonCellClear.comp` resets it, and the CPU diagnostic readback reads it. That is the complete list of users. So turning `VIXEN_PHOTON_CELLS` on costs GPU time and can never change a pixel. This is how C0/C1 was built (merge dbcceb24a: "HitRecord-read-only deposit … default-off"). fable-planet1 §1.5 records the same "no reader" result. It is not a binding or slot mistake, so there is nothing to rewire. Also, the cache does not hold photons. It holds **camera-side exitant radiance**: the emission plus analytic direct light at each primary hit, binned into 0.5 m world cells. Reading that value back at the same point would only repeat the direct image at block resolution. It would not add indirect light. A visible bounce needs a new consumer, and choosing one is a design decision (options below). Separately, the hit-accumulation rows (the other five of the nine bench configurations) **never engage** in the test scenes. That is measured below.

## The drop-out point (MEASURED unless marked)

| stage | writes | read by | evidence |
|---|---|---|---|
| `photon_cell_deposit` (`VIXEN/shaders/PhotonDeposit.comp:11-31`) | `PhotonCellTable` binding 0: count and RGB sums of `PhotonCellClampedDiffuseFlux(rec)` (`PhotonCellsCommon.glsl`, last function: `albedo*emission + Σ_{i<4} vis·atten·N·L·albedo/π·L_i`) | fold | `git grep -n "PhotonCellsCommon\|photonCells\["`: only PhotonDeposit/Fold/Clear.comp, PhotonCells.h (CPU twin), its mirror test, and PhotonCellParamsConfigNode.h |
| `photon_cell_fold` (`PhotonCellFold.comp`) | EWMA `history` (α 0.25, weight cap 4); zeroes count and sums | **nobody** | same grep; `SpatialReuseShade.comp` binds the HitAccum table/cellRadiance at 36-38 and DDGI probes, never PhotonCellTable |
| final colour (`SpatialReuseShade.comp:900-1048`) | `sceneRadianceImage` = analytic + ambient + optional ReSTIR + optional DDGI + optional `pc.moduleIndirectIrradiance` (a constant) + optional hit-accum cell blend | — | `BuildRenderGraph.cpp:5093-5099` provides `PhotonCellTable`/`PhotonCellParamsSSBO` only to the deposit/fold/clear SDI stages (`:5946-5970`) |

**Final images, measured on this build** (shared GPU, 1920x1080, 12 frames):
- look-dev midday angle 0: base, photon-cells, and photon-cells + full hit-accum all produce `d2c21ee0330dafaa5c35f345a71097a5ce4286ecf25d2cb7ae7efcb2239187f2`.
- Cornell (virtual demo): photons off and on both produce `b45add99bed93f1fd006b588be55a1935ebc4edb0f6d5b77d02a20fecf41655d`.

This base differs from cx-photonbench1's base (it was on lane-rt6), so the hashes are not comparable to the bench's 25e31d9e.

**The cache itself works (debug view, look-dev midday, frame 10):**
- 485,289 hit pixels deposit into 464 level-0 cells (0.5 m).
- Every hit's cell is found in the table (`missingPixels=0`).
- Cell luminance: median 0.038, max 0.149.
- Up to 4,024 deposits land in one cell per frame.

The radiance view (sheet panel 3) is a blocky copy of the lit scene: lit faces bright, the dark plinth blocks dark, the figure's ground shadow visible as darker cells. 0.5 m cubes also average across box edges and across different surface orientations.

**Do the test scenes contain light the cells would change?**
- Look-dev midday: yes. It has a sun, a large lit ground and lit walls, and shadowed faces (plinth blocks, tree undersides) that currently get only `lighting.ambientIntensity * colour` (`SpatialReuseShade.comp:562,679`). One bounce from the lit ground would visibly brighten and warm them. INFERRED from the scene content and the shade code.
- Cornell: no, not even as a source. Only the emissive panel's cells hold radiance (luminance median 0, max 5.83, 13,442 cells). Its light is an emissive body (`CornellBoxSceneDefinition.h:39-44`), and the deposit sums only `lightingConfig.lights[0..3]` plus the hit's own emission. The walls therefore deposit zero even though they show lit in the final image. INFERRED: an emissive body is not an analytic light row. I did not read `lightCount` back.
- The Cornell final image itself shows no bounce today (flat walls).

**Hit-accumulation never engages here.**
- `[HitAccumDiag] CPU-predict: distinctKeys=0 engaged=0 (detail=0.020000 coef=0.000727)`, `Lean: eligible=0 of hit=485289`, `CellShade: shaded=0`.
- Cause: `primaryCoef = 2·tan(22.5°/1080)` = 7.27e-4 (`VulkanGraphApplication.cpp:494`). The resolve engages only where `hitT·coef > detailSize0` (`HitAccumSelectMip`). At detail 0.02 that means hitT > 27.5 m, and the full blend needs hitT > 55 m. The look-dev scene is closer than that.
- Even when engaged, the resolve blends the pixel toward the cell mean of the same exitant radiance. It is a far-field prefilter, not GI.

## What changed (commit b86924a88, `feat(photon): headless debug views of the photon cell cache`)

The existing photon diagnostic is a CPU readback that already runs at `VIXEN_PHOTON_CELLS_DIAG_FRAME`. I extended it. The GPU `debugMode` push-constant route would have needed new SpatialReuseShade bindings, and R896 forbids hand-picked bindings; the allocator is on lane-bind1, not on the wave.
- `PhotonCells::FindSlot` (`libraries/SVO/include/PhotonCells.h`): the read-side twin of `PhotonCellClaim`, with the same hash, stride and probe limit. Absent or transient slots return `kCapacity`. This is the lookup a consumer will mirror in GLSL (R619.1).
- `PhotonCellTableNode::BuildDebugViews`: maps each pixel's HitRecord to its cell with the deposit's own key rule, looks the cell up in a readback of the table, and fills RGBA8 radiance and density views with stats.
- `VulkanGraphApplication::WritePhotonCellDebugViews`: writes `photon-cells-radiance-f<n>.png` and `photon-cells-density-f<n>.png` beside the look-dev capture (`VIXEN_LOOKDEV_CAPTURE_DIR`, else the working directory). It also logs `[PhotonCellDebugView] … hitPixels cellPixels missingPixels cells occupiedSlots radianceMedian radianceMax depositsPerCellMax`. No new env switch; it is gated on the existing diag frame.
- `RenderTargetNode::Extent()`: an accessor, so the readback indexes at the render-target size (render scale safe).
- New test `PhotonCellsMirror.FindSlotWalksTheClaimChainAndRejectsAbsentOrTransientKeys`.

Default path unchanged (default-off, CPU only, diag frame only). Zero new compile warnings in the native build log. No binding or slot touched.

Checks:
- native build of `vixen_lookdev_capture`, `test_headless_cornell_graph`, `test_photon_cells_mirror`, `test_photon_cell_nodes`: OK (queue `opus-photonvis1:focused:native-build`)
- `test_photon_cells_mirror` 9/9 and `test_photon_cell_nodes` 2/2 passed (queue `opus-photonvis1:focused:photon-unit-tests`)
- capture matrix `opus-photonvis1:focused:capture-matrix`, all `device_lost=False`

Evidence:
- logs: `/home/liory/codeman-cases/undertow/reports/opus-photonvis1-evidence/` (`build2.log`, `unit-tests.log`, `captures-r1.log`, `run-captures.sh`)
- runs: `C:\vixen-native\photonvis1-scratch\runs\r1\<run>\` (`run.log` plus captures)

The Cornell gtest reports FAILED in both runs only because my harness forced 1920x1080 and the test asserts 500x500 (`test_headless_cornell_graph.cpp:344`). That comes from the harness, not the product. The frames themselves were captured.

## Cost per stage (shared GPU, not a benchmark; per-frame `GPU_SUBMIT_TIME`, frames 2-10 after the first-compile frame)

| stage | look-dev photon row | look-dev full row | Cornell |
|---|---|---|---|
| photon_cell_deposit | 2.4-3.8 ms (first frame 23.2) | 2.6-4.5 ms (first 13.9) | 17-60 ms |
| photon_cell_fold | 0.04-0.05 ms | 0.04-0.06 ms | 0.07-0.15 ms |
| hit_accum_accumulate | — | 1.2-1.9 ms | — |
| hit_accum_cell_shade | — | 0.04-0.09 ms | — |

The debug view adds no GPU work. It costs about 1 s of CPU on the one diagnostic frame.

The deposit is a few ALU ops per record, so 2.5-60 ms is contention, not work. INFERRED from the code plus the density numbers:
- every deposit makes 3 same-address atomics on the key words (CAS on keyLo, read on keyHi, atomicMax on keyHi) and 4 atomicAdds on the payload;
- in look-dev up to 4,024 pixels land in one cell (485k pixels into 464 cells).

Cornell's much higher cost is not explained by density (max 380 per cell) and needs a profile; it may be probe-chain length. The HitAccum path already has a subgroup premerge for this (`VIXEN_HIT_ACCUM_PREMERGE`). A7's deposit should premerge per key inside the wave before the atomics.

## STOP: design question for the owner

The cache needs a reader before photons can show. Options:

1. **Go straight to A7 (recommended).** Make the deposit light-side: photons emitted from the sources (importance-weighted, R897.4/.5), traced, and deposited at their bounce hits into this table, holding incident flux per cell area. The consumer is one lookup in SpatialReuseShade at the primary hit: `E(x)` from the pixel's cell (plus trilinear across neighbours) × albedo/π. It replaces `ambientIntensity` the way R877.3 intends. The bindings come from the R896 allocator once it lands. Until then, keep `VIXEN_PHOTON_CELLS` default-off: today it is pure cost.
2. **Interim screen-limited bounce from the current cache.** Gather one bounce from neighbouring cells' exitant radiance. Without visibility it leaks through walls, it needs cell normals (the SH words are reserved and zero), and it only knows on-screen surfaces. I do not recommend it: it would be thrown away by A7.
3. **Feed DDGI probe rays from the cells.** Same on-screen-only limit; it only helps multi-bounce on surfaces the camera sees.

A good A/B scene for whichever option is chosen is look-dev midday, which is lit ground beside shadowed faces. The Cornell demo only becomes a test once emissive bodies are photon sources: its light is not an analytic light, so today's deposit sees nothing there. The off/on sheet is therefore deferred to the consumer lane, and no reference image changed.

## What A7 can reuse

- **Table and node shape:** the 64 B entry, 131,072-slot open-addressed table, `PhotonCellTableNode`, the params ring (`PhotonCellParamsConfigNode`: generation, cell size, α, clamp, max age), the generation and lazy-reclaim claim, the EWMA fold, the clear node and the five pluggable nodes. fable-planet1 §2.4 already plans a second, planet-local volume cell kind with K-band sums on the same structure.
- **Keys and lookup:** the key and level rule, plus `FindSlot` (the read-side twin, to mirror in GLSL for the consumer).
- **Checks:** the CPU mirror and tests, the diagnostic readback and these debug views. Point them at A7's table to see its photons.
- **Replace:**
  - `PhotonCellClampedDiffuseFlux` (camera-side exitant radiance) becomes light-side photon power;
  - the meaning of `history` changes from exitant radiance to incident flux density;
  - add a subgroup premerge before the atomics;
  - drop the camera footprint level rule for photon deposits.

## Open questions

- Pick option 1, 2 or 3 above (recommendation: 1, and keep photon cells default-off meanwhile).
- Should the R853.3 bench rows that enable `VIXEN_PHOTON_CELLS` or the hit-accum resolve stay in the load-scenario matrix? They measure stages that cannot change the image.

## Defects found (pre-existing)

- FIXED in round 2 (`17a125052`): `[PhotonCellDiag]` always printed `deposits=0 … mismatchedKeys=<all keys>`. It reads the table after the fold has zeroed the counts, so its GPU-vs-CPU count comparison cannot pass (`PhotonCellTableNode.cpp` RunDiagnostic). Measured: `occupied=464 deposits=0 CPU: keys=464 deposits=485289 mismatchedKeys=464`.
- The hit-accum detail gate is vacuous at look-dev distances even at 0.02 (above). Any perf matrix that counts it as "enabled" measures a no-op resolve.

## CONSOLIDATION ISSUES

- CodeGraph: VIXEN on ws has no `.codegraph` index (`~/projects/VBVS--VIXEN` and `/VIXEN`), so the brief's step 1 query could not run. I used git grep and read the code.
- Lane rule "native builds … with `VIXEN_FETCHCONTENT_CACHE=<worktree>/.tmp/fetch`" breaks a Windows-native configure: the UNC path fails glm populate. The bad `FETCHCONTENT_BASE_DIR` then **persists in CMakeCache.txt**, so later configures without the env var still fail until the cache file is removed. This is already filed as SPT T-8417; adding the persistence detail here rather than filing a duplicate.
- `tools/vixen-native.sh rasterize` (headless Edge) wrote no screenshot for an SVG sheet at 2940x1340 or 1960x893. I composed the review sheet off-repo instead.

## SPT DISPOSITION

No SPT task assigned. T-8417: extended with a note in this report (OPEN).

## LANDABLE NOW

- VIXEN `b86924a88` (debug views + `FindSlot` + test). It is green on its targeted native build and unit tests, and the default path is unchanged.

## Round 2 (after owner ruling R897.7): DONE

The owner chose option 1 (R897.7): photon light reaches the image through A7. There is no interim gather and no DDGI feed. `VIXEN_PHOTON_CELLS` stays default-off, and the photon-cell and hit-accum resolve rows leave the bench matrix until A7. The "STOP" and "Open questions" sections above are answered by this ruling. Round 2 has three items.

### (a) PhotonCellDiag defect fixed: `17a125052`

**The bug.** `PhotonCellFold` runs in the same frame as the deposit and zeroes each slot's `count` and sums. The readback compared those zeroed counts with the CPU prediction, so it always printed `deposits=0 … mismatchedKeys=<all>`.

**The fix.** The diagnostic now runs `PhotonCells::CensusGenerationKeys`, which compares key sets instead of counts:
- every cell the CPU mirror predicts must be published at the sampled generation, or a later one (a cache hit raises `keyHi` with atomicMax);
- each such cell must carry folded history.

It logs `matched / missing / unexpected / unfolded`, and `mismatchedKeys` is now `missing + unfolded`. The per-key sum lines are gone, because they were always zero after the fold.

**Test.** `PhotonCellsMirror.PostFoldCensusComparesKeySetsNotZeroedCounts` covers:
- the post-fold healthy table, which must report fully matched;
- a key raised to a later generation;
- a stale key;
- an absent key;
- an unfolded slot.

**Measured (look-dev midday, frame 10).**
- Before: `occupied=464 deposits=0 CPU: keys=464 deposits=485289 mismatchedKeys=464`.
- After: `GPU: keys=464 CPU: keys=464 deposits=485289 matched=464 missing=0 unexpected=0 unfolded=0 mismatchedKeys=0`.

### (b) Bench matrix rows removed: `b4dd0439c` + `732fa3172`

- `b4dd0439c` is a `cherry-pick -x` of cx-photonbench1's `ee571bc86` (lane-photonbench1). It brings the harness unchanged.
- `732fa3172` is a separate commit that removes the rows:
  - removed from `tools/configure-photon-bench.bat`: `hit-accum+resolve`, `+lean`, `+premerge`, `+temporal`, `+detail`, `photon-cells` and `full` (plus their aliases);
  - kept: `base` and `hit-accum`;
  - a removed name now fails with the existing exit 2 for an unknown configuration;
  - the usage lines in `run-capture.bat` and `run-load-scenario.bat` say so.
- Native check (cmd.exe on the synced tree): `base` ok, `hit-accum` ok; `photon-cells`, `full` and `+detail` refused.
- The cost baseline A7 measures against stays in `reports/cx-photonbench1.md` (on lane-photonbench1) and in the cost table above. Neither commit touches the diagnostic variables the harness clears.

### (c) A7 reuse note

**Keeps.**
- **`PhotonCellTableNode` as the storage contract:**
  - the 64 B entry and the fixed 131,072-slot table, owned by its own resource node;
  - the generation word and the transient-publish protocol;
  - lazy stale reclaim and max age;
  - the EWMA fold (`PhotonCellFoldNode`, α 0.25, weight cap 4);
  - the clear node and the params ring (`PhotonCellParamsConfigNode`).
- **The planet volume cells** that fable-planet1 §2.4 plans: a second cell kind on the same structure, keyed planet-local, with K-band sums in place of RGB. The surface kind keeps the world key.
- **`FindSlot`:** the read path of the one-lookup consumer in SpatialReuseShade. A7 writes its GLSL twin next to `PhotonCellClaim`, and the CPU version stays the parity oracle (R619.1).
- **The debug views and the fixed census diagnostic:** they work unchanged on a light-side table. The radiance view shows whatever `history` holds. The census compares "cells the eye pass predicts" with "cells photons reached", which also measures how well the R897.5 importance weighting hits the visible set.

**Changes.**
- What is deposited: `PhotonCellClampedDiffuseFlux` (camera-side exitant radiance) is replaced by photon power = flux / mixture pdf, landed at photon hits.
- The meaning of `history`: incident flux per cell area per frame (irradiance), instead of exitant radiance.
- The level rule: the camera-footprint level is replaced by a photon-density or distance rule.
- The consumer: `E(x) × albedo/π` replaces `ambientIntensity` (R877.3).
- Bindings for the SpatialReuseShade read come from the R896 allocator.

**Per-key premerge for the same-address atomics.**

*The cost today:*
- each deposit makes 7 same-address atomics: a CAS on `keyLo`, a read and an atomicMax on `keyHi`, and 4 atomicAdds;
- up to 4,024 primary hits land in one cell per frame in look-dev, and the deposit costs 2.4-3.8 ms there and 17-60 ms in Cornell.

*The recommendation:* merge by **cell key before the claim**, not only before the adds.
- Each 64-thread workgroup writes `(keyLo, keyHiBase, quantized RGB, 1)` to shared memory.
- A leader scan sums every lane with the same key, using the same O(n) shape as HitAccum's B2 premerge (`shaders/HitAccumulate.comp:138-240`).
- Only the leader calls `PhotonCellClaim` and issues the 4 payload atomics.
- Integer fixed-point sums are order-free, so the totals are bit-identical to the per-thread path.

HitAccum's B2 merges only the payload adds after a per-thread claim. Here the claim itself is the contended part: 3 of the 7 atomics hit the key words. So the merge has to come before the claim.

*Expected effect (INFERRED; A7 measures it):* the eye-pass and primary-hit deposits are row-coherent, so one 0.5 m cell covers whole 64-pixel runs. The atomics per cell then drop from about 7 per hit to about 7 per workgroup, roughly 64×.

*Light-side photons are incoherent*, so a workgroup rarely shares a key. There, A7 should bin photon hits by key first: a keyed reduction pass (R893-style Sum/Count grouped by key), or a sort by the hashed slot, followed by the same leader merge. Plain per-photon atomics into the table are not acceptable.

The Cornell 17-60 ms is not explained by density (at most 380 hits per cell). A7's first measurement should profile probe-chain length there, because the cell grid's keys may cluster under `HashSlot`.

### Round 2 checks

- **Native build:** `opus-photonvis1:focused:native-build-diagfix` built `vixen_lookdev_capture`, `test_photon_cells_mirror` and `test_photon_cell_nodes`. Zero `warning C` lines in `build3.log`.
- **GPU witness:** `opus-photonvis1:focused:diagfix-witness` (`witness2.log`, run `C:\vixen-native\photonvis1-scratch\runs\r2\lookdev-photon`):
  - mirror tests 10/10 and node tests 2/2 passed;
  - the look-dev photon capture passed with `device_lost=False`;
  - the final image is unchanged: `d2c21ee0…87f2`, the same as round 1's base. No reference images changed.

### LANDABLE NOW (final)

VIXEN `lane-photonvis1`: `b86924a88`, `662a1aa55`, `17a125052`, `b4dd0439c`, `732fa3172`, plus the report commit on top. Never pushed.

## PREFLIGHT (round 1)

`PREFLIGHT lane-preflight-248f655d626c 248f655d626ca08f556385fc70f7f1dbf02b740a: green all-gates` (kernel 5640985e2268, undertow 248f655d626c, launcher e994efb6a706; landed tips, none changed by this lane)

## PREFLIGHT (round 2, tip 732fa3172)

`PREFLIGHT lane-preflight-248f655d626c 248f655d626ca08f556385fc70f7f1dbf02b740a: green all-gates` (kernel 5640985e2268, undertow 248f655d626c, launcher e994efb6a706)
