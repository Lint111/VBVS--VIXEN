# cx-rsbuiltins1-r7

## STATUS

`STOPPED: required native look-dev/parity witness unobtainable in this lane; implementation, pairing, regeneration, and target builds are committed.`

R877 L3 was rebased onto the d10 VIXEN coupling and the generated render-system dispatch was rebuilt against the paired d10 kernel row. The declarative/codegen work is complete. The required native capture never produced a valid image: the Windows capture child opened an `Assertion Failure` dialog and emitted no PNG or post-start diagnostic. The required aggregate RenderGraph witness also did not become green: two shadow correctness tests failed and the run later stalled in `UiDocumentReloaderTest.KitFragmentsAreDependenciesOfEveryDocumentAndABrokenOneIsLocated`.

No before/after parity claim is made. In particular, the current HUD images are not used as a substitute for the requested before capture from the `lane-vxcouple10` tip.

## SHAs AND PAIRING

- VIXEN implementation tip: `be3d1e4c5e1aeffd52d713d1ddbfc447cdab83e8`; r6 base `9eba5fb0d74b75408a0e27597f29c2bb503fe2c2`, merged coupling tip `6444d7c2bcb3bdee03275e0fc808c58ddedb0565`. The lane report/proposal commit is intentionally separate.
- Yeroket kernel: `a1986bc9f04abf87da33a52d36362cb48fdab392`, from d10 row `17a31db041293c7d0b91fc1562f3046845f136a1` merged with `lane-rsbuiltins1k` `322f5e0de601dab8b54b52dd6c1233c36293ae7a`.
- Undertow pairing: detached `lane-lightkinds1` at `704cc85d115d228b99cd984c3adfc1529f9798b8`.
- `origin/wave/authoring-convergence` was already up to date in VIXEN; `origin/main` was already up to date in the kernel.

Generated files were regenerated through `render_systems_regen`; no generated file was hand-merged or hand-edited. The regeneration was a no-op on the paired inputs, and `tools/check-vixen-codegen.sh` passed all 40 checks.

The only source addition in this lane is a fail-loud diagnostic around the generated dispatch lifecycle in `VIXEN/application/main/source/VulkanGraphApplicationRecipes.cpp:1034-1042`; it reports a null render graph or invalid dispatch handle before the generated pre-tick returns.

## VERIFICATION

All build, test, and native capture commands were submitted through `/home/liory/.local/bin/with-test-lock.sh` with agent `cx-rsbuiltins1-r7`.

### Generation and build

- Paired WSL configure: pass after reconfiguring with the explicit paired Undertow schema catalog and paired kernel root.
- Render-system regeneration: pass, no generated diff.
- VIXEN codegen check: pass, 40/40.
- Native Windows configure: pass.
- Native RenderGraph target build: pass, 1151/1151 steps.
- Native look-dev target build: pass; the committed diagnostic rebuild passed 4/4 steps.
- No product compiler warnings were observed. CMake emitted only existing third-party/configuration notices.

### Kernel suite

Source generator suite: `1500 passed, 0 failed, 0 skipped`.

The full CodegenTool suite was `3823 passed, 2 skipped, 2 failed` out of 3827. Both failures were the same `Text file busy` dispatcher fixture race:

- `CompositionEntersTheGeneratedPlanAndItsOwnerDrainsAfterTheSeal(1,False)`
- `CompositionEntersTheGeneratedPlanAndItsOwnerDrainsAfterTheSeal(4,False)`

The serial focused recovery (`--test-workers 1`) passed 3/3. Matching `Text file busy` signatures are documented in the paired `sn-nidsave2`, `cx-fix-stocksettle`, and `op-condcatalog` reports, but this red is not registered in `base-reds.md`; therefore the full-suite result remains a STOP, not an accepted baseline.

### Native RenderGraph

The correct native CTest executable was discovered at `C:\Program Files\CMake\bin\ctest.exe`; the initial probe using a nonexistent build-tree `ctest.exe` failed before test execution and was retried with the documented installed path. The RenderGraph label selected 1557 tests.

The aggregate run reached approximately 1412 tests before the following failures/stall:

- `ShadowCorrectnessTest.OccludedPixelMatchesCpuReferenceShadowRay`: luma was zero; the log also reports the shader/storage-image format mismatch (`Rgba16f` shader versus `R8G8B8A8` view).
- `ShadowCorrectnessTest.RegisteredRecipesCastAndReceiveThroughLastDeclaredLight`: same format mismatch and zero-luma result.
- `UiDocumentReloaderTest.KitFragmentsAreDependenciesOfEveryDocumentAndABrokenOneIsLocated`: no output and no CPU progress for more than four minutes. The explicitly validated WSL relay PID was terminated after confirming it had no active Windows child.

The native adapter was `AMD Radeon(TM) 8060S Graphics` (the requested Radeon 8060S adapter). CPU+GPU RenderGraph suites are therefore not green or established by this lane.

### Generated dispatch runtime observation

The native aggregate log validated the provider table and then reported `generated-render-system pipeline is not ready`; it never emitted the expected `[R877] generated-render-system pipeline bound...` line. The new diagnostic did not fire before the modal assertion, so no speculative dispatch fix was made.

## PARITY TABLE

The requested states are the four `[Relaxed]` look-dev states. The required before capture from coupling tip `6444d7c2b...` and the after capture from this lane both remain unavailable.

| `[Relaxed]` state | Cel | Lambert + GGX | Unlit sanity |
|---|---|---|---|
| Midday | STOP — no valid before/after PNG | STOP — no valid before/after PNG | Not run |
| Late afternoon | STOP — no valid before/after PNG | STOP — no valid before/after PNG | Not run |
| Overcast | STOP — no valid before/after PNG | STOP — no valid before/after PNG | Not run |
| Night/service | STOP — no valid before/after PNG | STOP — no valid before/after PNG | Not run |

CPU span-face == GPU on the requested parity fixture: **not run**.

Look-dev goldens and HUD 5/45/75 before/after identity: **not established**. The current HUD artifacts were opened for inspection, but they are not a valid paired witness.

## TIMINGS

| Measurement | Result |
|---|---|
| Shade pass, 1080p, before | Not captured; capture stopped at native assertion dialog |
| Shade pass, 1080p, after | Not captured; capture stopped at native assertion dialog |
| Adapter | AMD Radeon(TM) 8060S Graphics |
| Native RenderGraph build | 1151/1151 build steps passed |
| Native aggregate RenderGraph run | 1557 selected; incomplete after failures and UI-reloader stall |

No timing delta is fabricated from the failed capture.

## IMAGE REVIEW

The supplied visual references were opened and used as visual context:

- `visual/images/C16.png`: four time-of-day looks of a machine in a lush canyon—midday, late afternoon, overcast, and night/service.
- `visual/images/C17.png`: painterly lush waterfall canyon reference.
- `visual/images/S55.png`: blue/gray cel-shaded industrial cockpit reference with hard tonal bands and ink-like edges.
- `visual/iterations/lighting/r3-01-bimodal-floodlight-nature.png`: night machine with strong floodlight spill across rock, foliage, and water.

The five native images that exist in this lane were also opened:

- `runtime-captures/hud/hud_capture_5.png`: dark navy frame with central black circular/spherical silhouette and translucent blue panels; empty HUD state. SHA-256 `2c1d24e1babdc686038de958bd769c03bc118d67f14c842b5553e50f2ffd3a14`.
- `runtime-captures/hud/hud_capture_45.png`: same composition with `acme 3.5` and `T1 raid` text. SHA-256 `a9e87b064a85a39dcaa5ff6d6ee8cfd216f208ab1c471d9fd1ab8df3030dbd41`.
- `runtime-captures/hud/hud_capture_75.png`: same composition with `umbra 0.2` text. SHA-256 `665b168ada7f37c6c59fd6cc516fff5067432a526a7ac4a249747b1055803511`.
- `runtime-captures/textshader/hud_capture_5.png`: same dark HUD composition with `HUD: READY` and `She remembers the stars.`. SHA-256 `fff925d86fedaf4f76e8aa8f159d8ed0ab29330dbf9c628a47f9656e648e876a`.
- `runtime-captures/textshader/hud_capture_45.png`: text-shader variant with the same panel/silhouette treatment and the frame-45 HUD content. SHA-256 `fdfd1dbf44bc6f70089d473b92ce7a90cbecae741d4009e29f044516d056d664`.

These are current aggregate-capture outputs, not the requested before/after look-dev or HUD witness; no visual parity conclusion is drawn from them.

## LEGACY `LightingConfig` CONSUMERS

No legacy light/cel fields were deleted in R7. The generated systems consume appended provider rows, but active legacy passes, bindings, fixtures, and readback contracts still consume the `LightingConfig` record.

Remaining consumers and why they remain:

- `VIXEN/libraries/RenderGraph/src/Nodes/LightingConfigNode.cpp:50-75` reads the legacy light/cel fields to bridge the record into generated `CelProfile`, `Light[]`, and `Uv` provider rows. `:92-108` creates the default legacy record, and `:196-250` writes the light/cel fields from `LookLightSet` and node parameters. This is the current compatibility bridge, not removable without changing the provider source contract.
- `VIXEN/shaders/HitAccumCellShade.comp:153,162-163` reads `ambientIntensity`, `lightCount`, and `lights[]` in the legacy cell-shade path.
- `VIXEN/shaders/PhotonCellsCommon.glsl:208-210` reads `lightCount` and `lights[]` for photon deposit/fold.
- `VIXEN/shaders/ShadowVisibilityWave.comp:287-288` reads `lightCount` and `lights[]` in the active shadow wave.
- `VIXEN/shaders/SpatialReuseShade.comp:631-632` reads `lightCount` and `lights[0]` in the shadow-debug branch.
- `VIXEN/shaders/Lighting.glsl:56-61` implements the data-driven `LightingConfig` overload used by legacy callers; it reads `ambientIntensity`, `lightCount`, and `lights[]`.
- `VIXEN/shaders/DirectLighting.comp:62-65` declares the legacy `LightingConfigSSBO` descriptor contract even though this file does not directly read the fields.
- `VIXEN/shaders/BodyInstanceRayMarch.comp:137-150` retains the legacy binding as plumbing-only. It is a possible future deletion, but only after the reflected descriptor/graph contract and all generated consumers are migrated together.
- `VIXEN/application/main/source/VulkanGraphApplicationRecipes.cpp:983,1276` and `VIXEN/application/main/source/graph/BuildRenderGraph.cpp:667-669` consume `defaultRenderSystem` through the node parameter to select the generated system.
- `VIXEN/libraries/RenderGraph/tests/Nodes/test_shadow_correctness.cpp:1210-1237,1363-1375,1455-1473` constructs and mutates legacy lights/cel thresholds for shadow correctness fixtures.
- `VIXEN/libraries/RenderGraph/tests/Nodes/test_body_instance_raymarch_render.cpp:456-469,600` and `test_baked_vs_virtual_parity.cpp:818-831,892` construct legacy default lighting for shader fixtures that bypass `LightingConfigNode`.
- `VIXEN/libraries/RenderGraph/tests/Nodes/test_mip_fallback_render.cpp:373-386,509` constructs and binds legacy default lighting for the fallback fixture.
- `VIXEN/libraries/RenderGraph/tests/test_lightingconfig_parity.cpp:52-87` and `VIXEN/libraries/RenderGraph/tests/Nodes/test_lightingconfig_sdi_parity.cpp:69-169` assert the generated C++/GLSL layout and every light/cel field offset.
- `VIXEN/application/main/tests/test_lookdev_capture.cpp:2484-2593` and `VIXEN/application/main/tests/test_planet_capture.cpp:289-339` read back and serialize `LightingConfig` bytes as capture contracts.

The generated `ExposureTonemapSystem` mirror (`VIXEN/shaders/Generated/ExposureTonemapSystem.comp:28-42`) carries the struct but reads only exposure/presentation fields, not the legacy light/cel fields; it is not a reason to retain or delete the light/cel members independently.

## RECOVERY RECORD AND STOPS

- **A: invocation/provisioning recovery.** The first kernel suite invocation failed before `dotnet` because the assigned kernel worktree `.tmp` did not exist; creating that documented private scratch directory allowed the unchanged queued command to run. The first native target attempt found no native `build\\ninja`; native configure was rerun, then the target build passed. The first CTest path probe used a nonexistent build-tree `ctest.exe`; the installed CMake path was located and the test-list probe passed.
- **B: fresh generation.** Paired VIXEN configure, render-system regeneration, and the 40-check codegen gate passed. No generated churn was folded into the commit.
- **C: isolation.** The CodegenTool `Text file busy` race reproduces in the full suite and passes serially, but is unregistered, so it cannot be classified as an accepted base red. The native RenderGraph aggregate was not safely isolatable to a green CPU/GPU scope because the required aggregate itself failed and stalled.
- **STOP 1 — unregistered CodegenTool full-suite race.** Required full result is 3823 pass / 2 skip / 2 fail on the dispatcher fixture. Owner action: fix or register the file-replacement race, then rerun the full suite.
- **STOP 2 — native RenderGraph aggregate.** Two shadow tests fail with the storage-image format mismatch, followed by the UI reloader deadlock. Owner action: repair the shadow image contract and the UI reloader/headless fixture before rerunning the aggregate.
- **STOP 3 — native look-dev capture.** Both the aggregate capture and one-angle debug capture opened a Windows `Assertion Failure` child with no PNGs. The explicit Windows PID was validated and killed; no source-level assertion diagnosis was available. Owner action: make the native launcher surface/reap the assertion child and repair the underlying startup assertion, then capture the required before/after set.

## CONSOLIDATION ISSUES (non-facade deltas this lane needed)

- proposed: Kernel suite harness should provision its private TMPDIR
- proposed: Native capture launcher should surface and reap assertion-dialog children
