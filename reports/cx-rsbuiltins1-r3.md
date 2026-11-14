# cx-rsbuiltins1-r3

## STATUS

STOPPED: the generated render-system provider ABI is not bindable in VIXEN without a hand-written bridge. The generated dispatch executes, but the required cel, Lambert+GGX, and unlit parity witness fails because the one generated `HitRecords` binding has incompatible per-system payload layouts. The exact kernel requirement is recorded under STOPs below.

## CHANGE

- VIXEN is pinned to kernel `4c65c8d418f8aa147704e99624ec740623a68357` (the requested `lane-rsderive3` pin), on top of the prior opcode-overlay removal.
- Added the declarative `RenderSystemProviderTable`, keyed by the generated plan keys: `Camera`, `HitRecords`, `Radiance`, `RecipeTables`, `CelProfile`, `LightSet`, and `SystemIndexExtent`. It maps those keys to the existing VIXEN resources, validates the generated plan fingerprint and exact key coverage, and locates `[R796]` missing/extra/mismatched providers.
- Bound the generated `ShadedRadiance` image plan entry to the frame radiance image (`Rgba16f`, `rgba16f`, storage and sampled, binding key `Radiance`) and removed the legacy shading-mode switch/body path.
- Wired the generated compute stage to select the catalogue index and extent, retain the existing per-recipe buckets, and dispatch once per bucket. The native face is routed through the same generated catalogue/provider selection. No instruction walking and no per-system compaction were added.
- Added the generated C++ channel carrier include needed by the generated faces and retained the generated GLSL/C++ faces. This carrier is a non-facade gap and is listed in the prior lane’s consolidation inbox entry.

The generated plan fingerprint is `f405d96166a73544cf601afec1e98fa1ec32ed0679e7d0e66c8f6064908775e5`.

## PARITY

The native look-dev/HUD-offscreen producer completed all requested jobs (`GTest 1/1` each). The dispatch callback logged the generated system selection before diagnostic logging was removed: `systemIndex=2`, `recipeBuckets=13`, `extent=500x500`. Thus these are executed generated stages, not skipped captures.

| Look-dev state | System | Native capture | Image result | Parity |
|---|---|---|---|---|
| midday | cel (default) | passed 1/1 | black unshaded silhouette on purple background | FAIL |
| late-afternoon | cel | passed 1/1 | black silhouette; angle 0 has the large right-side/left-edge geometry | FAIL |
| overcast | cel | passed 1/1 | same black silhouette pattern as midday | FAIL |
| night-service | cel | passed 1/1 | black silhouette with only sparse yellow pixels at the expected emissive/light locations | FAIL |
| midday | Lambert+GGX | passed 1/1, `VIXEN_TEST_CELSHADE_LAMBERT_GGX=1` | byte-identical to the cel midday output for all four angles; black silhouette | FAIL |
| midday | unlit | passed 1/1, `VIXEN_TEST_CELSHADE_UNLIT=1` | byte-identical to the cel midday output for all four angles; black silhouette | FAIL |

Every final capture image was opened and inspected:

- `midday-generated-stage/midday-angle-{0,1,2,3}.png`: opened all four; angle 0 has the broad silhouette with side lobes, angle 1 has the rounded left lobe, angle 2 has the small left cutout, and angle 3 is the centered tapered silhouette. All surface pixels are black against the purple background.
- `late-afternoon-generated-stage/late-afternoon-angle-{0,1,2,3}.png`: opened all four; angle 0 has broad side geometry, angle 1 repeats the rounded left lobe, angle 2 has the small left cutout, and angle 3 is centered/tapered. All are unshaded black silhouettes.
- `overcast-generated-stage/overcast-angle-{0,1,2,3}.png`: opened all four; the same four angle-specific silhouettes are visible, with no surface radiance.
- `night-service-generated-stage/night-service-angle-{0,1,2,3}.png`: opened all four; black silhouettes with sparse pale-yellow pixels, varying by angle, but no generated material shading.
- `lambert-generated-stage/midday-angle-{0,1,2,3}.png`: opened all four; each is byte-identical to the corresponding cel midday image and remains an unshaded black silhouette.
- `unlit-generated-stage/midday-angle-{0,1,2,3}.png`: opened all four; each is byte-identical to the corresponding cel midday image and remains an unshaded black silhouette.

The direct pixel comparison against the accepted midday reference failed for all 250,000 pixels (`byte_equal=no`, maximum channel deltas 248–250); the comparison log is `/home/liory/.local/state/undertow/undertow-box-logs/1794652764-light-cx-rsbuiltins1:generated-parity-compare.log`. The accepted reference set is `reports/lookdev-visual/captures-shadow-on-repeat`.

## VERIFICATION

- Queued native build after the final committed source change: passed, `cx-rsbuiltins1:native-final-build-after-carriers`; the native tool reported the synchronized commit `e6ed0a4ec428` and successful `vixen_lookdev_capture` link.
- Queued WSL build of the scoped aggregate `cmake --build build/wsl --target test_rendergraph_core -j2`: passed.
- Queued focused provider suite `ctest --test-dir build/wsl -R 'RenderSystemProviderTable' --output-on-failure`: passed 3/3, including generated-plan coverage, fingerprint/provider drift location, and native generated-face self-parity.
- Queued full RenderGraph suite `ctest --test-dir build/wsl -L RenderGraph --output-on-failure`: passed 1493/1493 executed tests (1493 passed; 1514 registered with skips/disabled tests).
- The full WSL build also passed the generated render-system vocabulary/image-binding-plan golden checks after adding the generated carrier include to the two direct generated-face test consumers.
- CPU span face == GPU image parity was not claimable: the focused native test exercises the generated CPU face self-parity, but the captured GPU output is the black ABI-mismatch result. The required cross-face parity therefore remains STOPPED.
- 1080p shade-pass before/after timing was not run. The available native witness is a 500x500 offscreen capture, and no valid parity-capable generated provider exists from which to record a meaningful before/after timing.

## STOPs

`RenderSystems.glsl` declares these payloads behind the same generated `HitRecords` binding (binding 1):

- `CORE_SHADE_CEL_HIT_PAYLOAD`, array stride 48 bytes;
- `CORE_SHADE_LAMBERT_GGX_HIT_PAYLOAD`, array stride 48 bytes but a different field set;
- `CORE_SHADE_UNLIT_HIT_PAYLOAD`, array stride 32 bytes.

The catalogue dispatch selects `systemIndex` dynamically while using one descriptor set. VIXEN’s existing hit-payload SSBO is a 64-byte `HitRecord`, so it cannot be bound as all three generated arrays. The existing `BodyInstanceMaterialGpu` is also not the generated `Material` array layout, and the generated `Camera`, `CelProfile`, and `LightSet` records are not layout-compatible with the single 272-byte `LightingConfig` buffer currently available. Reinterpreting those buffers, adding a texture/struct bridge, or adding a hand-written shader path would violate the brief’s R447 constraint.

Kernel must therefore provide one of these contracts before the VIXEN provider can be completed: (a) one shared union hit-payload ABI with a common stride and generated typed support-buffer metadata for every catalogue entry; or (b) generated per-system descriptor/pipeline selection so each system can use its own payload/support layouts while retaining the catalogue dispatch contract. The exact unresolved generated symbols are `CORE_SHADE_CEL_HIT_PAYLOAD`, `CORE_SHADE_LAMBERT_GGX_HIT_PAYLOAD`, and `CORE_SHADE_UNLIT_HIT_PAYLOAD` at the common `HitRecords` key.

## CONSOLIDATION ISSUES (non-facade deltas this lane needed)

- proposed: Generated render-system catalogue needs a shared hit-payload ABI
- proposed: Native capture workflow should publish the produced executable path
- proposed: VIXEN native build should expose the supported build tree and test target

