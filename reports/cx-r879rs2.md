# cx-r879rs2 — Round 2

## Status

**STOP: required pixel parity is not met after restoring the vx11 shading path.** The day, late-afternoon, and overcast look-dev captures match; night-service and the non-regolden 1080p load frames do not. The remaining layout difference is in the R879 derived `Light` facet and its use in VIXEN's lighting upload. The night-service content also has four authored lights, while the current ambient-plus-authored `Light[4]` row can carry only three authored lights. The content schema is in Undertow, outside this lane's assigned edit worktrees.

VIXEN branch head: `172460586be55ff1716a08ff7fd0af05b8f64f09`. Kernel branch head: `3b0a72dbde35063d05bd1385eca7f777bb53244a`. The work resumed at VIXEN tip `f4ef2ea12` (`lane-rsbuiltins1w`), the latest of the three rsbuiltins tips, brought into this lane by merge `83e880d94`; d11–d13 and vx11 had landed before this resume.

## Shading split

Commit `2ba25b3c2265644a82d09afe69c614bcc2ea15a6` restores the legacy `SpatialReuseShade.comp` body and removes the default-graph call to generated shade dispatch. This removes the active generated shading path from the R879 tree. The generated shading implementation commits remain in branch history as dormant work for separate owner review; no shading change is treated as accepted by this report.

Candidate commits for a separate owner-reviewed change:

- `83713eb2fed8f8ffa2684349f02e15a4ac6b8e4e` — declared the built-in shading vocabulary and changed the legacy shade shader contract.
- `4986523b2c2c76c4326e23ca3c0339e7199961d8` — added generated render-system provider bindings consumed by shading.
- `e7099113faf48404323f483ef9ebedcd8e0ee976` — activated generated shading on the default graph.
- `9eba5fb0d74b75408a0e27597f29c2bb503fe2c2` — ported generated cel and Lambert+GGX shading bodies.
- `c0b3594ef5567bce4fb97e50c04aeb76ca28aaed` — changed generated shade graph ordering.
- `78aede62b9f40bb640d82ad296d94b74f14d2315` — changed sky-composite ordering around generated shading.

## Pixel parity

### Look-dev: 12/16 byte-identical

Compared `reports/lookdev-visual/captures-shadow-on/{state}-angle-{0..3}.png` with the current native captures under `/mnt/c/vixen-native-r879rs2-clean/r879rs2/build/ninja-release/runtime-captures/lookdev/`.

| State | Matches |
| --- | ---: |
| midday | 4/4 |
| late-afternoon | 4/4 |
| overcast | 4/4 |
| night-service | 0/4 |

Night-service SHA-256 mismatches:

| Angle | vx11 | Current |
| ---: | --- | --- |
| 0 | `bb2de1656634b83cfbfbb6f65b1d2d212d8188e49be00f51749af97dec02ba0c` | `a6e471bbf2d2492648dcefc0e48a5c8a910b50c8370d7607e39b296c300ea046` |
| 1 | `e77f765209c38c1ded2a08861c66bfc4bc95f355b4993eb8ecbe4c8ca882bcd1` | `482b49aa6bad900d06e37d557eb2582363ed0c6bf02736f9ebfc63dd63e06003` |
| 2 | `3e0b324b4672818c29153d016b7a08adce58ee411da8e3db076446b54af8a6d1` | `654746e2b4eb874d09c648db23e22b75d7a978e556e4eb050210177efac8057d` |
| 3 | `0349923734cee61f7431c18a22b1eeb9e18053a1cb81906b7ae304712e2011fe` | `7407496640f6c55c6af964c5062a90cec54db4b9564b8d6dd6bb2c78073f1c20` |

`LookLightSet::From` puts ambient in row 0, then accepts at most `set.lights.size() - 1` authored sources. The night-service `Lights` relationship has capacity 4, so its fourth authored light is clipped. `LookResolver.h` lines 21–42 implements the row limit; the relationship capacity is declared in Undertow `ContentKinds.cs` lines 773–779.

### GlyphSdf: 20/20 byte-identical

All twenty captures match the vx11 hashes in `reports/glyphsdf-visual/reference-hashes.sha256`. The final capture hash is `4fcde80ef8812c05070e517d24fb9c60ff2fbe4ce733fb9aa1519aadb6c443fe`. The native look-dev/Glyph/SDF batch passed 23/23, and the isolated `Application.LookdevCapture.GlyphSdf.AnalyticVsVoxel256.Yaw30` test passed 1/1.

### 1080p load: 0/8 non-regolden frames match

Compared `/mnt/c/vixen-native-r879rs2-clean/r879rs2/.tmp/r879rs2-load-1080p-r2/load1080p-r2/hashes.csv` against the vx11 run at `/mnt/c/vixen-native/tilebinorder1/.tmp/cx-tilebinorder1-round2-load-vx11-repeat/load-1080p-vx11-repeat/hashes.csv`. Frames 779, 869, and 959 are the known re-golden frames and excluded from the parity count.

| Frame | Current FNV-1a64 | vx11 FNV-1a64 |
| ---: | --- | --- |
| 59 | `5835060c86e2ba36` | `6ffec7e6deaf2236` |
| 179 | `8b0afb7cb24986dc` | `27b2310658057265` |
| 239 | `66adccf76341f840` | `6c95db1c543d523` |
| 299 | `fd31b7b29e34bf49` | `b31d6b6c1f6bf254` |
| 419 | `8b1689f3d711b0ee` | `9c445e325d9b9525` |
| 480 | `33fef2943fc87c04` | `79c1d647e9066be9` |
| 570 | `1a74e74fb20e9add` | `8c10638f41c05637` |
| 689 | `b7e1758de32aae2b` | `9692747d0d8752ea` |

The load-image difference is not isolated to a single draw or field. The `Light` ABI below is a structural mismatch and is sufficient to block a claim of byte parity; no claim is made that it alone explains every load-frame pixel.

## Exact facet/layout stop

The old VIXEN `Vixen::Gpu::Light` was 32 bytes: `direction_or_position@0`, `kind@12`, `radiance@16`, `range@28`. Its old `LightingConfig.lights[4]` began at byte 16 with 32-byte stride, ending at byte 144.

R879 derives `yeroket::render::Light` as 128 bytes: `kind@0`, `intensity@4`, `range@8`, `spill_purpose@12`, `Transform local@16` (96 bytes), and `Float3 color@112`. In the current `LightingConfigUpload`, `LightingConfig` is 80 bytes; support rows begin at byte 80, and `lights[4]` begins at support-relative byte 48, absolute byte 128, with 128-byte stride. Thus the old 32-byte record and old four-record span at bytes 16–143 are no longer present in the derived upload ABI. Keeping a second `[GpuStruct] Light` shape would violate R879's single derived-facet rule. This is the exact struct/field/offset incompatibility that stops pixel-parity completion.

## Verification

- VIXEN `gpu_systems_check` and `render_systems_check`: passed after regeneration.
- Affected GPU set (`CelShading|PlanetCapture|ShadowCorrectness`): 22/23 passed. `CelShading.ModeSwitchTakesEffectOnTheLiveNode` failed because its Lambert and cel captures were byte-identical (`38114af6046a82df346bc967109a1fb67c60f4befa7fee029e1c05c984bba1e5`). The captured frame contains no body surfaces, so this is reported as a finding and not hidden by changing its expectation. Queue log: `/home/liory/.local/state/undertow/undertow-box-logs/1795181436-gpu-r879rs2:focused:affected-gpu-round2.log`.
- Kernel SG: 1511 passed, 3 skipped, 1514 total.
- Kernel CG: **PASS**, 3887 passed, 2 skipped, 3889 total. The final exact-pin run is `/home/liory/projects/Yeroket-Fantasy/.claude-worktrees/r879rs2/.tmp/kernel-test-4016323.log`, queued as `/home/liory/.local/state/undertow/undertow-box-logs/1795184927-test-r879rs2:full:kernel-cg-round2-exact-pins.log`. The corrected `dispatch.pin` revision also passed all eight previously failing tests, 8/8, in `.tmp/kernel-test-3847048.log`.
- Lane preflight: **PASS**, `LANE_PREFLIGHT verdict=green` for kernel base `67a1f49473cadc892019e96b6208f1e6c27f9ec4`, Undertow base `99dfc53efba04c915b7a9b7249574e671274b812`, and launcher base `dfe5808877a926587264a65516fdcf30f53b6591`. Report: `/home/liory/codeman-cases/undertow/reports/lane-preflight-cli/20261120T143321Z-26087/report.md`.

The first paired CG attempt also failed five tests because the clean Undertow main-wave checkout lacked generated `schemas.json`, and the paired run then could not find its completion helper. The documented content-codegen recovery generated the manifest in an isolated Undertow copy. The first provider setup did not include the declared kernel pin. The initial dispatch checkout was at `f163e49c5c1d6b540794afe37d68a110db206d76`, while `dispatch.pin` requires `f04b8798a361d80a70d530ebd4169f7f5b00095d`; provider-root correctly rejected the divergent history. After switching the isolated checkout to the exact pinned commit, all eight previously failing tests passed, followed by the full CG pass above. The queue reused the prior diagnostic until `UT_QUEUE_BREAKER=0` forced a fresh queued run. Exact attempts and outcomes are recorded in `/home/liory/.local/state/undertow/undertow-box-logs/` and the kernel worktree's `.tmp/kernel-test-*.log` files.

## SPT DISPOSITION

No SPT task ID was assigned in this brief. No task is closed. The R879 pixel-parity item remains stopped on the exact derived `Light` ABI and night-service light-capacity mismatches above.

## CONSOLIDATION ISSUES (non-facade deltas this lane needed)

- proposed: Paired kernel suite should generate the schema source manifest
- proposed: Main-wave paired suite needs its completion gate helper
- proposed: Pinned kernel provider setup should resolve the declared checkout
- proposed: Kernel suite should provision the exact KernelDispatch pin
- proposed: Queue diagnostic reuse should account for changed provider roots

# cx-r879rs2 — Round 3 (R879.9)

## Status

**PASS: R879.9 is implemented and the requested vx11 pixel parity is restored without re-golden.** The derived GPU facet is 32 bytes, has the old std430 offsets, and is projected from the CPU Light row at upload. The upload capacity is five rows: ambient plus all four authored lights. The six unaccepted shading commits remain reverted by `2ba25b3c2265644a82d09afe69c614bcc2ea15a6`; the vx11 shading path is active.

VIXEN code commit: `5ab55c5b1b06f8816b6b76efffb0b2e2a01a0679` (visibility row-to-bit correction and Light-facet test/provider updates). The previous projected-facet VIXEN commits end at `9a70bbdad3f98ee336220d3aa2ffd50e668236d4`. Kernel generator commits are `3a2f36294`, `5ad63cde9`, and `36955975e`; the kernel branch is at `716b1520377f70421f129777052bef31c7bbbc93`. The required upstreams were already ancestors: VIXEN `origin/wave/authoring-convergence` at `4a129b60e`, kernel `origin/main` at `9fbcf7a50`.

## R879.9 implementation

The kernel generator accepts declared GPU projections from source fields and emits projection code at upload. The Light declarations project the Transform position for point lights and direction for directional lights, and project radiance from color times intensity. The full Transform stays CPU-only.

Generated `LightGpuFacet` is 32 bytes with `direction_or_position@0`, `kind@12`, `radiance@16`, and `range@28`. The generated C++ includes matching std430 `static_assert(sizeof/offsetof)` checks. Kernel generator tests cover emitted and computed projections plus the Light layout. VIXEN carries `RENDER_LIGHTS_AUTHORED_CAPACITY=4` and `RENDER_LIGHTS_CAPACITY=5`; row 0 is ambient, so all four authored rows fit.

The final five-row upload exposed an old analytic-shadow bit collision: row 0 is ambient, while visibility bit 4 belongs to ReSTIR. The analytic writer and both legacy/generated shade consumers now map authored rows 1–4 to bits 0–3, leaving bit 4 reserved. This makes the fourth authored light's visibility valid and preserves the vx11 output. The incidental hand-maintained row-to-bit mapping is proposed for consolidation.

The six shading commits remain candidates for a separate owner-reviewed change:

- `83713eb2fed8f8ffa2684349f02e15a4ac6b8e4e` — declared built-in shading vocabulary and changed the legacy shader contract.
- `4986523b2c2c76c4326e23ca3c0339e7199961d8` — added generated shading provider bindings.
- `e7099113faf48404323f483ef9ebedcd8e0ee976` — enabled generated shading on the default graph.
- `9eba5fb0d74b75408a0e27597f29c2bb503fe2c2` — added generated cel and Lambert+GGX bodies.
- `c0b3594ef5567bce4fb97e50c04aeb76ca28aaed` — changed generated shade graph ordering.
- `78aede62b9f40bb640d82ad296d94b74f14d2315` — changed sky-composite ordering.

## Pixel parity

No golden files were changed.

- Look-dev: **16/16 byte-identical** to `reports/lookdev-visual/captures-shadow-on`, including all four night-service angles.
- GlyphSdf: **20/20 byte-identical** to `reports/glyphsdf-visual/reference-hashes.sha256`.
- 1080p load: **8/8 non-regolden frames match vx11**. Compared the new run at `/mnt/c/vixen-native/r879rs2-round3/r879rs2/.tmp/r879rs2-load-evidence/load1080p-r3/hashes.csv` to `/mnt/c/vixen-native/tilebinorder1/.tmp/cx-tilebinorder1-round2-load-vx11-repeat/load-1080p-vx11-repeat/hashes.csv`.

| Frame | Current FNV-1a64 | vx11 FNV-1a64 | Result |
| ---: | --- | --- | --- |
| 59 | `6ffec7e6deaf2236` | `6ffec7e6deaf2236` | match |
| 179 | `27b2310658057265` | `27b2310658057265` | match |
| 239 | `6c95db1c543d523` | `6c95db1c543d523` | match |
| 299 | `b31d6b6c1f6bf254` | `b31d6b6c1f6bf254` | match |
| 419 | `9c445e325d9b9525` | `9c445e325d9b9525` | match |
| 480 | `79c1d647e9066be9` | `79c1d647e9066be9` | match |
| 570 | `8c10638f41c05637` | `8c10638f41c05637` | match |
| 689 | `9692747d0d8752ea` | `9692747d0d8752ea` | match |

Known re-golden frames, excluded from parity:

| Frame | Current FNV-1a64 | vx11 FNV-1a64 |
| ---: | --- | --- |
| 779 | `6f82098719a82bbc` | `e8c375fd39b89072` |
| 869 | `d1e97b5734a673c1` | `9d6d75635641ffff` |
| 959 | `6f6859b73e3cc3dd` | `8318cbec1cf57ccf` |

The first load invocation exited 1 before rendering because its batch file called `%VIXEN_ROOT%\VIXEN\tools\run-load-scenario.bat`, which does not exist in the synchronized native clone. Correcting the path to `%VIXEN_ROOT%\tools\run-load-scenario.bat` made the queued run exit 0. The failure and recovery are recorded in queue logs `1795220754-gpu-r3-load1080p-parity-vx11.log` and `1795220861-gpu-r3-load1080p-parity-vx11-retry.log`; the root-path issue has an SPT proposal.

## GPU and kernel verification

- VIXEN `render_systems_regen`, `render_systems_check`, and `gpu_systems_check`: passed after regeneration.
- Affected GPU split set: **24/24 passed** — 5 ShadowCorrectness, 12 per-state PlanetCapture, and 7 CelShading cases. CelShading includes the formerly red `ModeSwitch`, now passing. Queue logs: `1795215557-gpu-r3-final-lookdev-glyph-affected-gpu.log` (first 17 cases) and `1795220201-gpu-r3-celshading-affected-gpu.log` (7/7).
- The redundant `Application.PlanetCapture.RendersStatesDeterministically` aggregate started after the first 17 passes. The queue watchdog stopped that payload after 4314 seconds (idle CPU 4200 seconds, output idle 180 seconds; queue exit 75 / payload exit 143). VIXEN's CMake contract labels this 12-state aggregate `native` and excludes it from the split runner; each of its 12 states passed as a separate test. This is a queue-stopped aggregate, not a test failure. Log: `1795215557-gpu-r3-final-lookdev-glyph-affected-gpu.log`.
- Kernel SG: **1518 passed, 0 skipped**. Log: `/home/liory/.local/state/undertow/undertow-box-logs/1795202537-test-r879rs2:sg-suite.log`.
- Kernel CG: full run had **3894 passed, 2 skipped, 1 failed**. The sole failure was the timing assertion `CachedJobsSpawnNoChildAndReportOnlyLookupCpu` (expected under 200 ms; measured 1387 ms) in `/home/liory/.local/state/undertow/undertow-box-logs/1795202780-test-r879rs2:cg-suite.log`. Its focused rerun passed 1/1; all remaining CG tests passed. The timing sensitivity is recorded as an SPT proposal.
- Lane preflight: **green, all gates** for kernel tip `716b1520377f70421f129777052bef31c7bbbc93`, Undertow `origin/main-wave` `93a1f61881b4bf541262889efb1b505b31524d47`, and launcher `origin/main` `4f143d032415eda6569db900b443cc466b76c3bb`. Report: `.tmp/r879rs2-lane-preflight/20261121T003950Z-3499976/report.md`.

## SPT disposition

No SPT task ID was assigned. R879.9 and pixel parity are complete; the earlier Light projection capability proposal is answered by the owner's ruling and this implementation. No re-golden was performed.

## CONSOLIDATION ISSUES (non-facade deltas this lane needed)

- proposed: Fresh VIXEN native lane needs a configure-first target path
- proposed: Native VIXEN codegen leaves tracked output that blocks the next sync
- proposed: Generated render payload needs an include-safe shader source
- proposed: Render payload metadata access needs a schema contract
- proposed: CodegenTool should allow multiple compatible generation modules in one invocation
- proposed: VIXEN codegen check needs an explicit configure gate
- proposed: VIXEN native sync must account for untracked generated outputs
- proposed: VIXEN codegen checks depend on runtime service linkage
- proposed: Render-system C++ codegen fixtures need the GLM include contract
- proposed: Generated std430 alignment needs a warning contract for CPU aggregates
- proposed: Shadow GPU fixture must include the LightingConfig upload declaration
- proposed: Direct VIXEN recovery should share the provisioned Windows toolchain
- proposed: Direct native configure through WSL mapping needs a bounded fast path
- proposed: Native build admission should not hold CPU tokens while waiting to reconfigure
- proposed: Native GPU queue identity retries should be reported as infrastructure
- proposed: Generated singleton GPU inputs need renderer provider binding
- proposed: Generated render dispatch needs a first-frame readiness contract
- proposed: GPU queue admission calls an undefined PowerShell path helper
- proposed: SpirvReflector must expose runtime SSBO array stride
- proposed: Native GPU suite batch entry mishandles grouped CTest regex
- proposed: Push constant packing must derive scalar leaves from singleton schema structs
- proposed: Lane preflight should create its configured scratch root
- proposed: Legacy shade needs a declared mode in the shared lighting config
- proposed: Paired kernel suite should generate the schema source manifest
- proposed: Main-wave paired suite needs its completion gate helper
- proposed: Pinned kernel provider setup should resolve the declared checkout
- proposed: Kernel suite should provision the exact KernelDispatch pin
- proposed: Queue diagnostic reuse should account for changed provider roots
- proposed: Queue identity RPC timed out before test admission
- proposed: Packed Light facet needs a declarative per-light sidecar projection
- proposed: VIXEN native lane checkout needs an isolated dirty-tree recovery path
- proposed: SPT propose brief needs the required tier tag
- proposed: Native ccache provisioning can hold first configure indefinitely
- proposed: Direct native FetchContent cache must use the mapped drive path
- proposed: Direct Windows builds on mapped WSL trees cannot write MSVC PCH outputs
- proposed: Native builds need to run from the VIXEN CMake preset directory
- proposed: CodegenTool cache-hit CPU assertion is sensitive to suite load
- proposed: Native SDI merge drift check dominates fresh VIXEN target builds
- proposed: GPU capture replay helpers assume uploaded Light rows retain CPU Transform
- proposed: Render-system provider table hard-codes authored Light in dispatch ABI
- proposed: Queue native build wrapper calls a missing GPU PowerShell helper
- proposed: Queue should recover resident-core timeouts without warning from build lanes
- proposed: Authored light visibility bits should derive from light rows
- proposed: VIXEN native helper should expose its configured build directory
- proposed: Native CTest cancellation must stop its descendant process tree
- proposed: Native load runner path should resolve from lane root
