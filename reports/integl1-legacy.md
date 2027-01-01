# Legacy lighting inventory for L1

Base: VIXEN d02d61927. Read from source on 1 January 2027. Nothing was deleted, built or rendered for this report. Paths are relative to `VIXEN/`. "Graph" is `application/main/source/graph/BuildRenderGraph.cpp`, "App" is `application/main/source/VulkanGraphApplication.cpp`, "RG" is `libraries/RenderGraph`.

## Summary

- **Photon cells:** no application graph creates them. Only the library, its shaders and two test programs remain. Safe to delete now.
- **Hit-cell resolve:** no application graph creates it or compiles its shader variant. Only a guarded shader block, generated interfaces, one test program and one shader name in a second test remain. Safe to delete after one shared-test edit.
- **Probe grid:** still reachable. Its three passes are built in every session and are skipped at dispatch, except in two diagnostic scenes. It adds no light to the picture, but ordinary sessions still pay for its memory, shader compiles and recipe-edit rebuilds.
- **Leak coverage:** no automated test runs the leak or edit-loop scene. Those scenes only write log lines. The sampled light that replaced the probes has no thin-wall leak test, so write that test before deleting the probe scenes.

Three things look like probe code but must stay: `ProbeAtlasNode`, `ShadowRayTrace.comp` with `ShadowRayQueue.glsl`, and `ProbeUpdateSmokeTest`. The reasons are in the probe section.

## Photon cells: isolated

| Stage | Evidence | State |
|---|---|---|
| Registration | `VIXEN_REGISTER_NODE` in RG `src/Nodes/PhotonCellClearNode.cpp:39`, `PhotonCellDepositNode.cpp:28`, `PhotonCellFoldNode.cpp:24`, `PhotonCellParamsConfigNode.cpp:140`, `PhotonCellTableNode.cpp:267` | Types are registered at startup |
| Graph use | No `AddNode<PhotonCell…>` anywhere in `application` or `libraries` | Never created |
| Build | RG `CMakeLists.txt:87, 252-254, 327-331, 791-800`; SVO `CMakeLists.txt:21` | Compiled into every build |
| Shaders | `PhotonCellClear.comp`, `PhotonCellFold.comp`, `PhotonDeposit.comp`, `PhotonCellsCommon.glsl`. They are not in `sdi-variants.json` | Compiled only if a photon node is created |
| Settings | `photon_gi_settings.enabled` and `cell_size` are read only in `PhotonCellParamsConfigNode.cpp:48-53` | No effect on rendering |

Live neighbours to keep: the rest of `photon_gi_settings` drives the sampled light (RG `src/Nodes/BodyOctreeSceneNode.cpp:1507-1554`, Graph:2441-2443).

**Deletion set A**

- RG: `include/Nodes/PhotonCellParamsConfigNode.h`, `PhotonCellPassNodes.h`, `PhotonCellTableNode.h`; `include/Data/Nodes/PhotonCellParamsConfigNodeConfig.h`; the five `src/Nodes/PhotonCell*.cpp`; `src/Nodes/PhotonCellShaderRegistration.h`; the CMake lines above, including the whole `_photon_node_target` loop.
- SVO: `include/PhotonCells.h` and its CMake line.
- The four shaders above.
- Tests: `test_photon_cell_nodes.cpp` (RG `tests/CMakeLists.txt:1126-1139`), `test_photon_cells_mirror.cpp` (SVO `tests/CMakeLists.txt:366-383`), and `tests/gpu-class-manifest.tsv:1491-1500`.
- Same commit: `test_render_settings.cpp:7, 168, 182-185, 189` use the photon config node. Replace them with direct checks of the stored settings values.

Keep the setting fields and the `photon-gi.json` fixture. Saved records and Undertow's presets still name them, and strict loading refuses unknown fields.

## Hit-cell resolve: isolated

| Stage | Evidence | State |
|---|---|---|
| Registration | `HitAccumParamsConfigNode.cpp:92` | Registered |
| Graph use | No `AddNode<HitAccum…>` and no `HitAccum` text in `application/main/source` | Never created |
| Producer shaders | `HitAccumulate.comp`, `HitAccumClear.comp`, `HitAccumCellShade.comp`, listed at `shaders/sdi-variants.json:257, 264, 325` | Interfaces generated, never dispatched |
| Consumer | `shaders/SpatialReuseShade.comp:252-258, 295-350, 1067-1073, 1083-1089`, all under `VIXEN_SRS_CELL_RESOLVE` | Compiled out |
| Variant switch | `ShaderFeature.h:101` and `:106` declare the two features. Nothing uses them. Graph:2157-2161 adds only the mining-beam feature to this shader | No production path can turn it on |
| Settings | No renderer code reads `hit_accumulation_settings` | No effect |

**Deletion set B**

- RG: `HitAccumParamsConfigNode.h`, `.cpp` and its config header; `CMakeLists.txt:290`; both features in `ShaderFeature.h` with their comments (`:91-106`).
- SVO: `include/HitAccumulation.h`.
- Shaders: the three programs, `HitAccumulationCommon.glsl`, and the guarded blocks in `SpatialReuseShade.comp`. At line 247, reduce the condition to `VIXEN_MINING_BEAM` only. Do not remove the include under it.
- `sdi-variants.json`: the three program entries and the four variants at `:173, 177, 188, 193`. Then run `sdi_merged_regen`. This removes the `HitAccum*` files in `generated/sdi/merged`, removes `HitAccumCellShade.bindings.g.glsl`, and renumbers the `SpatialReuseShade` bindings.
- Tests: `test_hit_accumulation_mirror.cpp` (SVO `tests/CMakeLists.txt:349-364`) and `gpu-class-manifest.tsv:1017-1032`.
- Same commit: remove `HitAccumCellShade.comp` from the shader list in `test_uber_shader_splice.cpp:192`.

Keep `RayFootprint.glsl`. `HitAccumulationCommon.glsl` includes it, but so do `TraceWorld.glsl`, `SceneBindings.glsl`, `ESVOTraversal.glsl` and `SVOTypes.glsl`.

## Probe grid: reachable, but adds no light

| Stage | Evidence | State |
|---|---|---|
| Switch | `ProbeGridConfigNode.cpp:35-40`: on only with `VIXEN_DDGI_LEAK_GATE_DEMO` or `VIXEN_DDGI_EDIT_LOOP_DEMO`. The saved `enabled` setting is ignored | Diagnostic only |
| Graph | Graph:915 (config), 957-975 (two atlases, two gatherers), 998-1023 (three passes, three buffers), 1085 (debug buffer) | Built in every session |
| Dispatch | `BuildLightingShadowGraph.cpp:76-82` disables all three passes when the switch is off. `ComputeStageNode.cpp:517-530` still records an empty command buffer for each and hands it to submission | Three empty command buffers per frame |
| Picture | `SpatialReuseShade.comp:974-980` gathers probe light into a debug maximum only. It never adds to `outColor` | No light contribution |
| Bindings | `SpatialReuseShade.comp:209-210, 214-218, 242-244` declare both atlases, the config and the debug buffer without a guard | Bound in every session |

**What ordinary sessions still pay.** These are computed from source, not measured:

- At the default 8×8×8 grid there are 131,072 ray slots. At 32, 4 and 16 bytes each (`ProbeLayout.h`, Graph:953-955) that is 6.5 MiB of buffers. The two atlases add 0.75 MiB.
- The `count_x/y/z` settings still size this memory although they do nothing else. `ProbeLayout.h:19` caps the grid at 16,383 probes, so a large setting can take up to about 208 MiB of buffers.
- `ProbeGather.comp` and `ShadowRayTrace.comp` carry the recipe splice marker, so both join the recipe shader list (Graph:2074-2077). `VulkanGraphApplicationRecipes.cpp:772` rebuilds every shader on that list for a recipe edit. Live edits therefore compile two programs that never run.

**Runtime consumers**

- Leak scene: geometry at `BuildRecipeSvoGraph.cpp:3812-4045`, readback at App:1145-1286.
- Shade check on the same scene: App:1000-1140, needs `VIXEN_M5_SHADE_GATE_DEMO`.
- Edit loop: App:1298-1396, and the global at App:68.
- Amortization log: App:1212-1225.
- The four Cornell scenes do **not** use probes now. They set `VIXEN_PROBE_GRID_CONFIG_ENABLED` (`BuildRecipeSvoGraph.cpp:3197, 3392, 3618, 3806`), which no code reads. Their log lines saying the probe grid is on are false. Remove those blocks and keep the scenes.

**Deletion set C, in one commit after the leak test below exists**

- Graph: remove by handle name, not by line range. **Live code sits between the probe lines.** The handles are `probeGridConfigNode`, `probeIrradianceAtlasNode`, `probeVisibilityAtlasNode`, `probeAtlasGatherer`, `probeGather*`, `probeApply*`, `shadowRayTrace*`, `shadowRayRequestBuffer`, `shadowRayResultBuffer`, `probeRayPayloadBuffer`, `ddgiLeakGateDebugBuffer` and the gatherers that serve only them.
  - Creation 910-1023 and 1077-1085. Parameters 1385-1421 and 1452-1460. Shader registration 2217-2226. Gatherer slots 2495-2498 and 2525. Sizes 2554-2577. Device and atlas wiring 3280-3326 and 3358-3387. Providers 4013-4025. Stage wiring from 4709. Buffer hazards 4956-4986. Atlas write 5040-5045. Final switch from 5185.
  - Live code inside those ranges: the sky image (3301-3303), the instance skip mask and stencil buffers (3363-3376), the reservoir debug and sky providers (4010-4019), and the shadow visibility wave (4789-4814), which is the production shadow pass.
- `BuildLightingShadowGraph.cpp`: everything except the `directLightingNode` switch at lines 73-75. That switch must move, not disappear.
- RG: `ProbeGridConfigNode.*`, its config header, `ProbeLayout.h`, `Generated/ProbeGridConfig.g.h`.
- Shaders: `ProbeGather.comp`, `ProbeApply.comp`, `ProbeUpdateCommon.glsl`, `Generated/ProbeGridConfig.glsl`, and the probe code in `SpatialReuseShade.comp` (209-210, 214-244, 364-440, 823-831, 974-980).
- Generation: `codegen/config-schemas/ProbeGridConfig.cs`, `codegen/CMakeLists.txt:504-505, 640-641, 1728-1746, 2223`, and the `ProbeGather` and `ProbeApply` entries in `sdi-variants.json:278, 291`. Then regenerate the interfaces.
- App: the readback blocks above, their flags (`VulkanGraphApplicationLifecycle.cpp:45-48`) and the header members.

**Keep these**

- `ProbeAtlasNode` and its config. Graph:1153 uses it for the occlusion tile image. Rename it to a neutral image node in the same commit or a later one.
- `spatialReuseProbeAtlasReadGatherer` (Graph:975). Slot 2 is the sky image (Graph:3328). Shrink it from three slots to one and renumber the sky slot.
- `ShadowRayTrace.comp` and `ShadowRayQueue.glsl`. `test_b1_occlusion_ab.cpp:1501-1524` uses them to prove that camera culling never removes a shadow caster. Its build rule is `tests/test_critical_nodes.cmake:978-992`. Only the graph node goes now. The shader can go once that check runs through `ShadowVisibilityWave.comp`.
- `ProbeUpdateSmokeTest.comp` and its test. Despite the name, it only proves that the scene tracing code compiles from a separate shader.
- The `probe_gi_settings` and `hit_accumulation_settings` schema fields, for the same saved-record reason as above.

## Affected tests and their replacement

| Test | What it proves today | After deletion |
|---|---|---|
| `PhotonCellNodes.*` (2) | Node types can be created | Delete. Nothing to replace |
| `PhotonCellsMirror.*` (10) | Key, rounding, folding and reset arithmetic of the old table | Delete. **Gap:** the light cache that replaced it has no CPU test of its key or of its halving at 1,024 samples (`LightNodes.glsl`, `LightNodeStore.glsl`). `light_nodes_check` only compares generated files with their source |
| `HitAccumMirror.*` (16) | The same for the hit-cell table | Delete. Same gap. The Toksvig normal-widening cases have no live user |
| `ProbeGridConfigLayout.*` (3) | Struct layout | Delete with the struct. Edit the source list at RG `tests/CMakeLists.txt:1182-1203` |
| `ProbeLayoutTest.*` (2, `test_distance_bins.cpp:522-550`) | Queue bounds of the probe grid | Delete with `ProbeLayout.h`, and remove the include at line 6 |
| `UberShaderSplice.SharedTraversalConsumersCompileTheSameRegisteredFields` (`:186`) | Recipes compile in every tracing shader | Keep. Drop `HitAccumCellShade.comp` (set B) and `ProbeGather.comp` (set C) |
| `UberShaderSplice.ElevenPlacementsStayUnrolledAcrossColdAndWarmBuilds` (`:398`) | No recipe tape in generated code | Keep. Drop `ProbeGather.comp` at line 430 |
| `UberShaderSplice.ClosedUnionCallsKeepSmoothGroupsAndShareEditedPrograms` (`:795`) | Edited programs are shared | Keep. Drop `ProbeGather.comp` at line 818 |
| `UberShaderSplice.EditorLayerChangesUseTheLiveLibraryAndReturnToTheOriginalFamily` (`:919`) | Undo returns to the first program | Keep. Drop `ProbeGather.comp` at line 977 |
| `B1OcclusionAbTest.OccludedInstancesDropIterationsAndPixelsStayIdentical` (`:1161`) | Culled bodies still cast shadows | Keep unchanged, with its shader |
| `ShadowCorrectnessTest.*` (10) | Shadows, thin blocker, falloff | Keep. Remove the dummy probe and debug bindings: `test_shadow_correctness.cpp:194-219, 929-948, 957-960, 1063-1067, 1143`, the matching binding writes and the cleanup near 1388 |
| `RenderSettingsTest.*` | Settings resolve correctly | Keep. Set A changes the lines named above. Set C removes the `ResolveProbeGridEnabled` and `ResolveDdgiAmortizationFactor` checks at 43, 167, 169, 177, 188 and the one added by commit 185b0077f |
| `HeadlessCornellGraph.*`, `HeadlessStarfieldGraph.*`, `CelShading.CaptureCornell` | Seams, beams, repeatable images and cel bands. They run in the Cornell scene | Keep. None checks probe light. Only the dead environment blocks change |

## Leak and visibility scenes

**Leak scene.** A small emitter and a thin wall. It logs the light gathered behind the wall with the visibility test on, then with it forced off. It has no assertion, no ctest entry and no mention in `tools/`. Deleting it loses a manual check, not an automated one.

What covers part of this already:

- `ShadowCorrectnessTest.ThinBlockerBetweenReceiverRaysMarksSunEdge` (`:1679`) compares shared sun visibility with exact rays past a thin blocker. It covers direct sun only.
- `ShadowCorrectnessTest.OccludedPixelMatchesCpuReferenceShadowRay` (`:1675`) covers a solid direct blocker.
- `LookdevCapture.DefaultSessionLaunchesWalks` (`test_lookdev_capture.cpp:3725`) proves walks complete. It does not check where their light lands.

None of these would catch cached indirect light leaking through a wall. **Write this first:** the same emitter and wall, rendered with the sampled light until the cache is warm. Compare the far side of the wall with an exact reference or with the emitter off, and require no added light beyond the noise limit. Repeat with the wall removed and require a clear increase, so a black result cannot pass.

**Edit-loop scene.** It switches the emitter on at tick 30 and logs how fast the probes respond. Replace it with a sampled-light test that switches a light mid-run and requires the cached light to rise, then fall after switching it off. Judge it by frame count, not time. `keepAfterSources` in `LightNodeStore.glsl` is the code under test.

Both belong in the look-dev or shadow tests, which are outside my allowlist.

## Suggested order

1. Set A, then set B. Each stands alone. Run `test_render_settings` and `test_uber_shader_splice`, plus the generated-interface check after set B.
2. Add the leak and light-switch tests.
3. Set C. Run the shadow suite, `test_b1_occlusion_ab`, the splice tests, the Cornell and starfield captures and the default-session walk test.

If set C has to wait, skipping the two unused programs during recipe edits is the most useful partial step. It needs no shader or binding change.

## How this was checked

`git grep` at the base for every type, shader, feature flag, setting and test name above, then a read of the cited lines. CodeGraph was not used: this repository has no `.codegraph` folder. Absence claims cover tracked files under `VIXEN/` and `tools/`, excluding documentation. Deletion sets have not been compiled.
