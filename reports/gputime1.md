# GPU verification time on Dozen

**All 23 groups passed in 22m 55.53s, down from 40m 56.26s.** The difference was 1,080.73 seconds (44.0%). The GPU render group dropped from 500.40 to 108.89 seconds (78.2%). Both runs used the same WSL Debug build configuration, RTX 3060 Laptop and Dozen driver. No check, driver or build mode changed.

Workaround for measurement only — the historical CTest manifest omitted inherited SDK paths and setup for the editor picture directory. I reconstructed those in ignored worktree scratch and used a temporary CPU sampler to distinguish a seeded Vulkan cache from actual backend reuse. No probe was loaded in the final replay.

## Landable now

- c1691896b reuses the include regex. All 51 enabled ShaderManagementTests passed.
- 1eb8495aa reuses live pipelines on a suite-owned Vulkan device. The entire integration replay passed. The two commits are on the assigned branch, with no push.

## Historical witness

On 2027-01-01, LAPTOP-E8R5OAIB, RTX 3060 Laptop, WSL Debug and Mesa Dozen, the [integration witness](integrebase3.md) on 3c5b065e8 passed all 23 groups in 2456.26 s. The assigned base cdc79d229 adds only the report and proposals. It contains origin/wave/authoring-convergence at 16c0b234e. Source log under ~/scripts/codex-runs/codex-integrebase3-0101.jobs/ ends in cd3dd2a4900d4b3184b4916ef2855045.log. The earlier 11-group run had different coverage.

| CTest group | Before (s) | After (s) |
|---|---:|---:|
| test_b1_occlusion_ab | 37.34 | 24.78 |
| test_rendergraph_criticalnodes_gpurender2b | 500.40 | 108.89 |
| test_rendergraph_criticalnodes_infra2 | 223.86 | 178.58 |
| test_procedural_recipe_render | 18.03 | 13.86 |
| Application.LookdevCapture.DefaultSessionLaunchesWalks | 108.40 | 59.40 |
| Application.LookdevCapture.LightCacheGrowth | 93.23 | 49.23 |
| Application.LookdevCapture.EditedAndAddedRecipesPublishCurrentShells | 108.05 | 71.23 |
| Application.LookdevCapture.SecondarySurfaces | 99.92 | 49.71 |
| Application.LookdevCapture.CelShadowHue | 90.22 | 49.94 |
| Application.RecipeSwapReplay | 1.60 | 0.91 |
| EditorSession.RecipeEditsSurviveAnUnrelatedRejection | 86.21 | 45.50 |
| VIXEN-default | 64.23 | 31.24 |
| VIXEN-off | 74.45 | 31.34 |
| VIXEN-medium | 88.74 | 38.39 |
| vixen_editor-default | 117.56 | 39.17 |
| vixen_editor-off | 85.31 | 39.47 |
| vixen_editor-medium | 58.23 | 40.48 |
| coverage | 90.23 | 67.62 |
| weight | 105.50 | 98.12 |
| indirect | 83.88 | 80.24 |
| cold | 123.71 | 72.14 |
| spread | 100.65 | 70.22 |
| local | 96.47 | 115.04 |

The 11 ShadowCorrectness cases and three RecipeAuthoringGate cases accounted for the entire 500 s render group. In infra2, ShellCachePopulatedThroughNodeCompile alone took 96.95 s. Ten unsupported hardware ray-query cases skipped on Dozen.

Summing paired GeneratePipelines call and success timestamps for nodes containing “pipeline” gives 63.70, 52.64, 49.60, 57.44 and 47.71 s for checks 5–9. Shadow visibility alone took 36.37, 29.52, 29.98, 30.16 and 27.69 s. These intervals include host work. BootPipelineProbe recorded 12, 12, 12, 12 and 11 seeded entries respectively.

## Matched replay and remaining cost

Final queue job b8b95878c8934f4badf484adbf20e2d0 on 1eb8495aa, 2027-01-01, exited 0. CTest ran the same commands in the same order, one at a time. After replacing the absolute worktree prefix, all 23 command lines, 194 per-test environment entries and modifications, 30 settings-hash records, 176 passing case names and 10 skip names matched. All ten skips were for missing VK_KHR_acceleration_structure. The six launch tests and the six lighting controls ran. The six control PNG hashes were distinct, the editor wrote its five picture pairs and B1 still reduced iterations from seven to four with identical pixels.

- ShadowCorrectnessTest went from 400.507 to 55.994 seconds. The first fixed-program case took 18.669 seconds and the registered-recipe case took 27.672. Each of the other nine took less than four seconds. RecipeAuthoringGateTest went from 99.565 to 45.022 seconds. GoogleTest case totals exclude suite setup. CTest wall time includes it.
- Across lookdev checks 5–9, the same 59 shader bundle builds reported 72.567 seconds before and 0.721 seconds after in aggregate. These are logged builder times, which overlap the graph timings. Shadow pipeline intervals still cost 22.30, 21.14, 25.39, 19.76 and 20.69 seconds. Every separate process still has to create its own device objects.
- The local control was slower by 18.57 seconds. The interval between the selection coordinator compile log and BuildExecutionOrder grew from 45.94 to 69.82 seconds despite 11 seeded entries in both runs. The logs do not isolate its cause. This is a single comparison on a shared host. Host load and driver time varied, so the full wall-time change cannot be attributed solely to the edits.

**Existing validation findings.** Both successful logs report the same 40 Vulkan validation errors by group and identifier. These comprise 24 descriptor type 00337, seven enabledLayerCount 12384, five non-acquired swapchain image and four draw 09600 diagnostics in groups 11–17. No new signature appeared. The fixture groups had none. Device layer request counts matched, including the existing zero requests in lookdev. No validation setting was relaxed.

## Prior work

22a37b22d shares runtime SPIR-V. 9182de900 caches reflection. 32ac25a5e persists individual compute pipeline entries and coordinates writers. [Capture timings](capturespeed.md) on the 8060S showed successful Dozen reuse there. bfdf5c384 introduced the native affected GPU runner and c935b6c10 guards missing results. The measured run used a custom WSL manifest. Switching to Windows or selecting fewer checks would change the comparison.

## Diagnosis

The unchanged target build 0cf47028 succeeded after the live queue rejected explicit build width (6dc6e29e, exit 2). The preset was vixen-wsl-debug with BUILD_TESTS and FETCHCONTENT_FULLY_DISCONNECTED on, the same provider roots as the integration witness, and worktree-local .tmp/fetch links to the cached source directories. The live jobserver chose build width.

The old logs did not separate the driver stages. For that reason I profiled just DefaultSessionLaunchesWalks on the unchanged build (343f5061, passed, 66.94 s). A temporary preload probe measured vkCreateComputePipelines and sampled process CPU at 10 ms intervals. Of 7,409 samples, 4,312 landed in libnvidia-gpucomp.so, 1,948 in the executable and 416 in libvulkan_dzn.so. The seeded wave entry measured 1,291,528 bytes both before and after a 20.351 s call. The 22:25:50–22:26:05 bins were dominated by NVIDIA compiler samples. The installed Dozen implementation in dzn_pipeline.c looks up cached DXIL, then calls ID3D12Device4_CreatePipelineState even after a hit. The Vulkan store supplies driver data but cannot persist that final device object. Two later creates each started at 36 bytes and ended at 1,163,236 bytes. Identical sizes alone do not establish identical shader inputs.

## Changes

ShadowCorrectnessTest now holds a logical device and the four fixed pipelines for one suite invocation. Each case keeps fresh command resources, descriptor sets, buffers, images, input data and queue owner. Registered and edited recipe programs stay separate. Suite teardown joins outstanding compiles, releases the shared pipelines and destroys the device. RecipeAuthoringGateTest also reuses its fixed march pipeline within its own suite. Procedural render and baked versus virtual parity retain per-case device ownership.

ShaderPreprocessor used to construct its include regex for every line of every included file. CPU samples showed regex bracket matcher construction in the debug host. The scanner now skips lines without a hash character and reuses the unchanged expression for candidate lines.

## Verification setup

- Queue logs are under ~/scripts/codex-runs/codex-gputime1-0101.jobs/ with the job ID prefixes below. Rebuild 0926f70c failed because MakeTestDeviceShell takes a mutable physical-device handle reference. Binding the reference directly to the suite device fixed it. Build 85f72767 passed. ShaderManagementTests ran 51 enabled tests with 51 passes (0db830f4), including repeated guarded includes and genuine circular includes. One existing test was disabled. The shader cache test wrote its Windows-style Z: output on Linux, which I moved to ignored scratch.
- The original witness used a temporary manifest. I reconstructed the commands, working directories, environment, environment modifications and timeouts from the verbose CTest log with the worktree prefix replaced. A temporary reader linked to RenderSettings.cpp.o alone lacked the generated resolver (805f65ec). Linking libRenderGraphCore.a worked (15f117b3). Jobs 9b1d3900 and 40b1ca08 established all six control hashes. Views 1–3 have history on, cold uses view 3 with history off. Both launch controls use view 0, history on and a 60,000-ray cap. Spread uses 1.0 and local uses 0.01.
- The first replay (69f81d26) passed 22/23. I omitted the scratch picture directory. Test 11 failed on the PNG write at test_editor_session.cpp:951. I created .tmp/pictures and retained the capture variable and both PNG assertions. Its 1330.37 s total is excluded from the comparison.
- In that run the 11 shadow cases dropped from 400.507 to 72.278 s, while the three recipe cases still took 123.126 s. Their Render helper rebuilt the fixed BodyInstanceRayMarch SPIR-V pipeline for each picture. I extended suite reuse to that program too, preserving its original zero flags and the shadow suite's dispatch-base flag. Both use the existing asynchronous shadow pass preparation code, now in RenderGraphHeavyTestFixtures. MarchPipelines.h already caches arbitrary SPIR-V variants within other fixtures. These two fixtures know their fixed program slots and keep distinct mutable recipe snapshots.
- Rebuild e267a4ef linked all three consumers of RenderGraphHeavyTestFixtures, including baked versus virtual parity. Only procedural render and gpurender2b are in the historical 23 groups.
- Replay 04bb6985 passed all 23 groups in 1388.98 s, but two ray-query synchronization cases reported a missing validation layer before testing hardware capability. Six host launches requested zero device layers instead of one. The inherited environment was missing from the original CTest transcript. I excluded this timing and exported the generated capture tests’ VK_LAYER_PATH and LD_LIBRARY_PATH for all processes.


## Consolidation issues (non-facade deltas this lane needed)

- Align queued VIXEN build guidance with the live jobserver
- Preserve GPU replay inputs with the integration witness
- Expose per-pipeline driver time alongside seeded cache counts
- Provide a single offline WSL Debug setup for integration lanes
- Create the editor recipe capture directory before writing PNGs
- Propagate Vulkan validation paths to every GPU manifest entry
