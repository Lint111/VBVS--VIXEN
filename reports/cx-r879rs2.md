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
