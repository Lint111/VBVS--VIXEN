# Lighting integration on 3e1ec3af4

The assigned branch fast-forwarded from 7941bf441 to 3e1ec3af4. The local origin/wave/authoring-convergence and velocity-2 were already ancestors. No merge commits were added.

- f43b88ebc applies the merged L1 tree through c6324bb92 as one commit, retaining budgets1, the colour fix and both hand resolutions. The editor include resolution matches fca913a74. Comparing this result to fca913a74 left only occl1 and WSL provisioning differences.
- 3bd653ecc through 24368f0bb replay 32d227fb5, d1595d083 and 46e684e99. The scope is the supplied L3b commits. The per-output certificate limitation documented in [L3b](integl3b.md) still applies.
- b5851aee4 through ad480a0ad replay fca913a74..6bb69203e. This excludes the merge with b4877513c and its hot reload history. BodyOctreeSceneNode.cpp matches 6bb69203e byte for byte. The B1 fixture matches 3e1ec3af4 byte for byte.
- Git applied the shell registration loop without reporting a conflict, leaving a reference to the removed pendingRecipeAnalyses_. The frame thread now reads the active IDs selected by RecipeEdits::Begin. This registers new candidate shells before publication and excludes unrelated pending or rejected drafts. The worker still prepares its private candidate and hot reload controls acceptance and retry.

## Verification

The witness uses the combined VIXEN tree, WSL Debug, offline sources, the pinned kernel and the read-only Undertow text provider. No timing runs.

- Build 8a90cac078af4674932948cb937efbec passed the settings schema and store, light layout and merged SDI checks. Kernel pin 8e0c03a85339eb2bdf02ead563647042753be706. The build linked the launcher, editor, capture host and affected suites. Build 2b582e3be2174188ad27e06daf4a5b8c added preview, splice and recipe codegen coverage.
- Offline configuration used the vixen-wsl-debug preset, FETCHCONTENT_FULLY_DISCONNECTED=ON, worktree-local FetchContent output with links to cached sources, UNDERTOW_ROOT=/home/liory/projects/undertow and YEROKET_ROOT=/home/liory/Github/Yeroket-Fantasy. The test manifests live in ignored scratch directories. The GPU manifest serializes the generated capture and editor commands and the affected binaries on display :0 with the Dozen loader.

### Debug settings failure

CPU job 706a3f44df924a668d1d510ed15fb8eb exited 8. Eight suites passed (324 cases). Settings passed 15 of 17. OffRecordDiffersFromNoRecordOnlyByTransport reported db63062f415d1716 versus f1d8728378f0addd. FileFreeStartupMatchesACommandLineWithoutTheFlag isolated the only difference to render_path_settings.quality, index 0 versus unassigned 4294967295. DescribeRenderSettings tried to omit this source identifier by comparing C-string addresses across translation units. Comparing both names with string_view implements the intended exclusion regardless of string pooling. RenderSettingsHash consumes that same description. Neither preset resolution nor the tests changed.

Rebuild 9e24ea5fc7864518ad354683e347b0d3 compiled RenderSettings.cpp and relinked the settings suite. Job 01b87e9b588544cc9bf1418484a68dbc passed all 17 settings tests including both original failures. The nine CPU suites now account for 341 passing cases (132 core, 104 tracking, 24 budget, 17 settings, 11 baker, 10 codegen, 6 GLSL, 30 splice and 7 preview/edit).

### First GPU run

Job ac3731367d6746c8a75fcdfe8992a692 passed all 11 groups on the RTX 3060 Laptop via Dozen. B1 passed on its first attempt with the original occl1 fixture, identical pixels, camera mask 0x7 and iterations 7 to 4. Ten infrastructure cases skipped because the device lacks VK_KHR_acceleration_structure. The run used the binaries linked before the settings description correction.

### Final verification on 3c5b065e8

The wave merge was already current. Job 622323ceeca4487eb3f5603283170f20 passed generation checks and relinked the affected hosts and test binaries. The expanded GPU selection includes four-frame launches of VIXEN and vixen_editor with file-free, off and medium settings, using sample_tri_layer.vxd in the editor. The six fixed-exposure readbacks exercise budget views 1–3, indirect history off and launch shares 0.01 and 1.0 with a 60,000-ray target.

Final CPU job 7574aef04df64cbe9eb0318d199d189a passed all 341 enabled cases across nine binaries, including both settings regressions. The existing UberShaderSplice.DISABLED_CompileDiagnosticShaderDirectory diagnostic remains disabled. No cases skipped.

Final GPU job cd3dd2a4900d4b3184b4916ef2855045 passed 23 of 23 groups. There were 176 passing test cases and six successful host launches. The same ten hardware ray-query cases skipped on Dozen. No hardware ray-query coverage is claimed. B1 again reduced iterations from 7 to 4 with identical pixels. All 14 GPU render, 138 supported infrastructure and 10 procedural render cases passed. Recipe swap replay, isolated draft rejection and live shell replacement passed. The fixture replaced ff000005 and ff000006 with ff000007 before launch, then published ff000008 and ff000009 during live edits.

The launcher and editor reported matching hashes for default (21a99c265e2b432b), off (5052d01c5e7dd762) and medium (3a2a64c68cb998e4). Only default and medium scheduled walks. All six control PNGs had distinct SHA-256 values. Adaptive schedules varied between budget views, so picture differences alone do not isolate history. At the fixed target both launch shares scheduled 1,385 walks. Share 0.01 completed 292 and share 1.0 completed 333.

Readbacks from the queue capture directory `integrebase3/20270101T211657.3100115` give these summed linear luminance values.

| Case | Completed / scheduled | Sky | Bounced direct | Cached | Sampled emitter |
|---|---:|---:|---:|---:|---:|
| Default | 490 / 3655 | 45.107 | 3.466 | 3.704 | 0.104 |
| Growth | 539 / 3994 | 50.978 | 2.647 | 3.593 | 0.119 |
| Edited shells | 623 / 2888 | 60.670 | 3.480 | 3.710 | 0.138 |
| Secondary surfaces | 885 / 3680 | 82.262 | 5.323 | 7.090 | 0.189 |
| Cel shadow hue | 3369 / 14400 | 307.557 | 20.731 | 26.881 | 0.732 |

The series has no merge commits above 3e1ec3af4. The four consolidation proposals are in `.spt-proposals/integrebase3.jsonl`. Nothing was pushed.
