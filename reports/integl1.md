# L1 lighting integration

## Integration result

Launcher, editor and capture use the same VIXEN profile resolution. File-free, low, medium and high use sampled node-cache GI. Only core:off disables it. The photon and hit-cell producers and the duplicate resolve are retired. The probe grid contributes no displayed light. Its leak and edit scenes remain available. Ordinary sessions still allocate probe resources and record disabled passes as described in the [legacy inventory](integl1-legacy.md). Reservoir reuse and accumulation stay in place for L6.

VIXEN accepts version-one legacy records without dropping keys. No writable Undertow checkout was assigned for the preset authoring or save migration. The [L3b preparation](integl1-l3b.md) identifies edited recipes losing simplified forms, and the output and identity agreements needed from L3a and L2. Those changes are outside L1.

## Baseline

Dispatch assigned VIXEN only. The lane fast-forwarded from production 7941bf441 to e702399560bd27843951427fa25dd549c78ebacd. This includes origin/wave/authoring-convergence 99b914059. The upstream removal of VIXEN_EXACT_SUN was still pending at baseline.

The scope includes the settings schema and store, graph composition, scene walk dispatch, GPU shading, shadow and leak regressions, and look-dev captures. The matching Undertow preset and save checks require a writable Undertow lane. The sibling checkout serves as a read-only generated provider.

The launcher logs below are in /home/liory/scripts/codex-runs/codex-integl1-0101.jobs/ with prefix 20270101T092123Z-3259254-.

- First configure exited 1 on the missing Text shader provider in f4e7e831d5bd4c5183d0aaaa506af803.log. The command is recorded in proposal e48693aaf3f3.
- A. build.bat lines 79–92 reject this UNC path and no separate Windows checkout was assigned. The queued WSL build used the shared offline source store. Adding UNDERTOW_ROOT=/home/liory/projects/undertow located both generated Text files.
- B. No Text regeneration was necessary. The fresh build passed render_settings_check (schema and store) and linked test_rendergraph_core, test_rendergraph_criticalnodes_gpurender2b and vixen_lookdev_capture with tracked kernel 8e0c03a85339eb2bdf02ead563647042753be706. Exit 0 in e0940ac056ab448a8ea608aff5a56ad2.log.
- C. The configure failure cleared without excluding any dependency.

## Entry points

ConsumeRenderSettingsArgument accepts --render-settings. With no file, EnsureActive resolves the empty record. With a file, ApplyRenderSettingsRecord passes the record itself as the selected profile. Selection by name alone therefore cannot supply omitted preset values. The capture host uses strict loading. BodyOctreeSceneNode.cpp line 1405 budgets walks only for transport_enabled, while BuildRenderGraph.cpp line 1169 permits the old cells when that field is false.

## Baseline checks and images

- Five core cases ran in d4595b61cabe414e83e7aa453faacd7a.log. The translated-device launcher skipped all ten shadow cases. The selected thin-blocker family smoke passed on the RTX 3060 through Dozen in 1ea13ce4cbd743eeb2c0b104a71b6d95.log.
- The separate settings and photon node targets linked in 5ad7917dd2eb46ef93e0229fe0844f85.log. All eleven cases passed in 4504138c68e642e4a2bea0ac8c52b09c.log.
- The unmodified 640×360 medium midday angle 0 image was entirely black (61ae59c2392e426996bba8e238f3a3e5.log). The baseline binary was preserved at .tmp/before/vixen_lookdev_capture. Off and medium with readback failed identically (c3c73cd9ef764cd9adc7da21bd817a67 and 58f65504acde45efbada5ad8426d4ae5). Their PNG, hits, lighting and exposure meter files matched byte for byte in .tmp/before-readback/{off,fm}/static. The central hit carried geometry, the exposure meter returned 1.508 and all four lighting slots matched. The 500×500 presentation sample also failed the flat-image gate (04717bee51424362aaffdbb4d318fa67). These images do not establish visual equivalence.

## Integration

The first graph build (6fdb3658b1f542c1a935aa772ac283c3) failed to link because application frame, shutdown and debug capture hooks still invoked the removed cell nodes. Removed the corresponding callbacks and state. The settings revision and HDR readback remain intact.

The capture observation uses the existing light cache storage buffer. With VIXEN_LOOKDEV_READBACK the wave writes a row per candidate. The host counts only walks that passed the camera-hit and part checks. Source totals sum linear luminance returned to the first surface before albedo and history filtering. They separate sky, bounced direct lighting, cached returns and explicit emitter samples. They do not measure total displayed energy.

The graph and readback linked in 27d57ec4e2c04a3ca183b24b81d2ef02.log. All 32 focused cases passed with no skips in ea1e61830cd54d2b8cf1ab7b8d6bd09c.log, including 19 core, 10 settings, 2 legacy photon contracts and the thin-blocker GPU smoke. No test was deleted. The settings regression checks the actual scene budget function, including resetting to a file-free session. It does not by itself prove a walk got past the GPU hit check.

Before merging budgets1, the fixed 6,000,000 cap funds 14,400 candidate walks at 640×360 with one direct light. At 1920×1080, primary plus one direct plus the enabled reservoir reserves 6,220,800, leaving zero walks. At 3840×2160 primary alone requires 8,294,400. These examples are historical. The merged budget now scales the number of walks under load.

SpatialReuseShade adds a direct emitter estimate when the ReSTIR cut has a valid selected sample. The application populates that separate cut in the ReSTIR, Cornell and leak/edit demos. No ordinary look-dev producer was found. The first-surface sampleSource uses the scene emission tree, so a demo supplying the same emitter to both can overlap. Temporal and spatial reservoir reuse and frame accumulation remain unchanged for L6.

## GPU walk readback

At a2d819520, file-free midday angle 0, 640×360, 16 frames, .tmp/after-readback/default/static/midday-angle-0.walks.json reported 14,400 candidates, 14,400 scheduled and **3,364 completed** on the sampled frame. The other candidates had no usable hit or part. Summed first-surface linear luminance was 313.987691589 sky, 22.30127308 bounced direct, 28.1693695872 cached return and 0.725910976688 sampled emitter. The image still failed the flat-frame gate (45cba6defb664fb7a1d969f95a17a9b7.log). A separate off control with reference tone mapping scheduled and completed zero walks with all four terms zero (3f209d8f05814323badfb682a08ba8e1.log).

HDR-off readback requested a missing exposure meter (4c0bc5859c35440689779c6e4085f795.log). Its already-written PNG, the file-free PNG and the original off PNG share SHA-256 feb2cf82d701d2d7373cb8b49482379dcd939119b9ab4a9b1ecbee5072b7d1d5. None is a usable picture.

## Recovery and budgets1 integration

The reconstruction probe found 46,097 hits and 120,736 misses with no depth errors, yet zero positive channels in the scene radiance history (7547f71264af445cbf9777d680ee0860). The visibility wave already separated the directory bounds and tag checks because Dozen can fold their conjunction to an early return. Applying the same two checks to SpatialReuseShade restored the off image (b7058e6a97fd45678e3a6ab5291beb3c). The gate passed. The recovered baseline uses the preserved e70239956 host and the same shader guard as the integrated host.

Merged budgets1 beabcc6cf. The profile check now selects whether to enter the budget owner's unmodified ResolveRayTarget and Budget code. The capture counts actual completions from the reduced dispatch. The off profile skips all continuation dispatches, so the analytic pass records its zero count. Fresh WSL build 8c89b7942e6c443087456548801b6ebb passed the settings and light layout targets and linked all scoped suites and the capture host.

Merged run 8775c5d43e72456bb13b262a229cd932 passed 126 core, 104 tracking, 24 budget manager, 11 settings, two photon contracts, one thin-blocker and one default GPU test (269 total). The default GPU test ran the file-free application for four frames plus two drain frames. Target 144,311 against 460,800 mandatory funded 3,279 of 14,400 candidates. Of those, 583 walked from valid hits. The observed luminance totals were 61.26167 sky, 1.83330 bounced direct, 3.82021 cached and 0.20611 sampled emitter. I inspected the picture.

The subsequent settings change resolves transport in the settings store so that the effective settings hash distinguishes off from file-free. The original fl/fm/fh files remain strict legacy record witnesses. The low/medium/high VIXEN fixtures keep reservoir and accumulation choices and request transport directly. The probe leak witness measures atlas values without adding them to displayed colour. The fresh build ea6f74503f274d7e89adbe8ba2b0b824 passed.

## Landing and resize checks

The lane includes 16c0b234e, budgets1 beabcc6cf and rebased lighting 99420b585. Merge 8431a7b10 removed VIXEN_EXACT_SUN. The thin-blocker regression puts the reference sun in the second light slot with a dark first slot. This forces exact traversal. The test checks the empty reference vote table, shared-path votes and the rendered result. The automatic budget test exercises multiple lights at 1080p and 4K. It checks scheduled walks, not radiance at those resolutions.

The first growth test in 78aa8e78c0c441fc812440edd826f1e8 failed before submission. A 320×180 graph grown to 641×361 had 76,934,024 bytes and needed 77,291,808. The shadow and budget tests passed. The first fix failed compilation in d51c0272860a4fed89dd441f2db80bb4 because the gather still referenced removed dimensions. Connecting its push block to the target width and height fixed the build (5e651c053a3b4d8089614c2470e49d4f). The same three groups passed in 5ba4044771b34ad8b81847c6e992d3d4, including completed GPU walks after growth. Cache allocation follows the live target even on shrink because the observation trailer uses the runtime array length.

The editor consumes the settings argument before resolving its positional document. Earlier launcher and editor runs in d218198b823b4a4c9d9a5533558cca66 exercised file-free, off and medium startup. Both hosts initially funded 15,876 of 15,876 candidates by default and 11,800 on medium. Off disabled walks.

## Retired photon tests

The fresh baseline at b4b70bf21 passed the merged SDI check and built the affected tests in 854afd18f9e94e03a09d028a7c713e34. Run b3be3d4209df4fffa4c7c3a6031cdf43 passed 2 photon node tests, 10 photon mirror tests, 16 hit mirror tests and 30 splice tests. The optional directory diagnostic was already disabled. The [inventory](integl1-legacy.md) records the dependencies at the earlier base. The generated GPU classification manifest keys entries by test and target fingerprint. Removed targets have no consumers for their old rows.

| Removed tests by suite | Live coverage and retired contract |
|---|---|
| PhotonCellNodes — EachNodeCanBeComposedOutsideTheApplication, ContractsStayAtNodeBoundary | The five node types no longer exist. DefaultSessionLaunchesWalks and LightCacheFollowsGrowthAfterGraphConstruction exercise composition of the replacement graph and allocation. |
| PhotonCellsMirror — KnownFloorRayLandsInExpectedLevelZeroCell, WorldFloorAndLevelNestingAreStableForNegativeCoordinates, KnownRaySetProducesExpectedWorldCellSet | The world-cell key and nesting policy were removed. SecondarySurfacesReturnDirectAndCachedLight requires successful reuse of actual GPU nodes. It does not separately test negative-coordinate boundaries. |
| PhotonCellsMirror — FixedPointFluxAndThreeFoldsMatchWitnessNumbers, QuantizationClampsBeforeIntegerDeposit, PostFoldCensusComparesKeySetsNotZeroedCounts | The old integer fold and census were removed. The secondary-surface test checks positive cached and bounced energy, and capture readback rejects nonfinite and negative totals. |
| PhotonCellsMirror — GenerationSkipsEmptyAndTransientMarkers, EpochResetClearsPayloadAndShReservation, FindSlotWalksTheClaimChainAndRejectsAbsentOrTransientKeys | The photon table's epoch and reservation protocol has no live user. History-on/off captures check the replacement's reset behavior. They do not exercise individual collision chains. |
| PhotonCellsMirror — DisabledPathDoesNotTouchExistingHitRecordBytes | Off disables continuation dispatches. The off controls require zero walks and match the baseline pictures byte for byte. B1 separately compares hit records under culling. |

The photon removal build fde3905aec074282aaca55b8dcf62476 passed the settings schema, generated store and light node checks. Run 6dce260b64eb44fc86c6bb8ed79d070f passed 127 core and 17 settings tests. The shared fixture test reads retained settings directly.

## Retired HitAccumMirror tests

The hit-cell table, composite, shadow skip bit and three producer programs were removed together. The retained splice test still compiles all remaining consumers. The SDI generator (ed56cc950fa4411d9ff2112d0b7df3d2) rewrote the shade bindings. I removed the 11 obsolete generated interfaces left for the three retired programs and tightened the binding literal limit from 40 to 35.

| Removed HitAccumMirror cases | Live coverage and retired contract |
|---|---|
| SelectMip_ZeroWhenFootprintWithinDetail, SelectMip_CeilLog2Growth, CellSize_DoublesPerMip | The footprint-selected hit-cell blend no longer exists. DefaultSessionLaunchesWalks and LightCacheFollowsGrowthAfterGraphConstruction check sampling and allocation over the render extent. |
| CellKey_StableWithinCell_SplitsAcrossBoundary, CellKey_NegativeCoordinatesFloorCorrectly, CellKey_RecipeIsCategorical_NeverShared | There is no recipe-keyed hit-cell composite. SecondarySurfacesReturnDirectAndCachedLight checks secondary lookup and reuse. It does not test the retired grid boundaries. |
| PackKey2_RoundTripsInRange, PackKey2_EngagingDistanceSpan_MustPack, PackKey2_OutOfRangeFailsSoft, PackKey2_DistinctKeysDistinctWords | No packed two-word hit-cell keys remain. The new cache uses a different hash and has no equivalent packing contract. |
| SingleSample_ResolvesToItselfWithinQuantum, Merge_ExactlyAssociativeAndCommutative, ManySamples_AverageWithinQuantumOfTrueMean | The old merge arithmetic has no remaining consumer. SecondarySurfacesReturnDirectAndCachedLight and the per-source observations cover positive, finite returned radiance. They do not prove algebraic properties of the node cache. |
| Toksvig_PerfectAgreementNeverWidens, Toksvig_MonotoneInDisagreement_NeverNarrows, Toksvig_DisagreementShortensAvgDir_EndToEnd | The retired normal widening has no live equivalent. Shading uses the selected surface normal. ShadowCorrectnessTest retains the direct visibility cases. |

After removing the hit-cell programs, build efc5262775874e76af43f9bd796332ff passed the SDI, settings and light layout checks. The five suites in d9eae4c56d07437e8bf5f72187f473a9 passed 302 tests, including all 30 previously enabled splice cases. The optional diagnostic remained disabled.

All 11 post-removal GPU and application groups passed in c279a39ba93f4e5498f3082e90264390. They exercised the default graph, exact shadow reference, five reload and rollback checks, target growth, launcher and editor startup at default, off and medium, and the fixed secondary-light fixture. The fixture returned 885 completed walks with 5.353 bounced direct and 7.099 cached luminance.

## Preset parity

Merged helper commit 185b0077f in c894d99a5. The schema and generated settings checks passed in ee549d48cfb54cd9a1c9276ab4bab731. All 17 settings tests passed in 348299e792fe4d6bb009bb79a497d860. Strict capture and ordinary command-line loads agree across fl/fm/fh, low/medium/high and off. Legacy producer fields remain readable. The profile determines the effective transport flag, including conflicting saved values. Low with an explicit zero enables walks and off with an explicit one disables them. File-free startup enables transport. This covers VIXEN record resolution only. Undertow save migration remains outside the assigned checkout.

## Stored-body occlusion gate

Before the separate fix, ws job f29e7aa43e4041ed9602855eacc8e64d reproduced the lander's B1 failure. The GPU and mirror both produced camera mask 0x7. The hit records matched byte for byte. Both passes reported 26 iterations for the occluder, 11 for the control and zero for all three hidden bodies. The only failed assertion was 37 iterations against the maximum of 22 at test_b1_occlusion_ab.cpp line 1551. The unified graph keeps the default B1 chain. This lane leaves traversal and the threshold unchanged.

The laptop rerun on the post-removal code (8e81c124afbb4b5cbaa31b7dfed99d35, exit 8) reproduced exactly 37 and 37 with identical hit records and matching mask 0x7. The wave ref still pointed to 16c0b234e. The lander has yet to name the separate fix commit. Merge that commit and repeat test_b1_occlusion_ab before declaring B1 green.

## Workstation verification

The laptop build finished in 2f9f6b62746b46f9a6bcc42bc60e5735. The isolated ws checkout fetched c9907b560 from the lane. Its pending VIXEN diff matched the laptop byte for byte. The ws source store had only its CMake index. I staged the 18 pinned offline sources in lane scratch. My initial copy omitted Gaia Git metadata, causing c38238e098a143b0ab49d9040713f1fb to resolve the enclosing VIXEN revision. Restoring the source metadata verified d7c4ae16b1f34868a876f572985de3035c8eece5. The ws build passed the settings and light layout checks and linked both hosts, the capture program and scoped suites in 509576d31b31484e88b84f8270bf53a2.

The ws queue declined an explicit CTest width in 163027877bf448669b182ac4bcc4af69. I assigned a CTest GPU resource lock to the cases. All twelve baseline cases in 78281c57d6f942d2ae1f5145616c58ff then failed before rendering due to a missing SVO shader include. I staged the matching isolated baseline SVO shaders and glyph images.

The corrected baseline passed all twelve cases on ws in aaba62cceb154a0c9020ca1b24e3ab89. The device identified itself as Microsoft Direct3D12 (AMD Radeon 8060S Graphics) through Dozen. This is a correctness witness only. The ws CPU run 58928be0fa8346a0a25c941ca0010c29 passed all 269 tests across core (127), tracking (104), photon contracts (2), settings (12) and budget manager (24).

The three settings stay in the schema, so no migration drop is needed. Disabling transport_history clears indirect node flux before deposits. budget_view selects the normal composite (0), shared lookup coverage (1), log sample weight (2) or indirect light (3). Under overload launch_share distributes a fraction of the scheduled walks across the view, with the rest in a rotating block. In d4aa3af36f3a4adba0626e8d95284493 the 60,000 target and 115,200 mandatory rays funded 1,385 of 3,680 walks in both cases. A share of 0.01 completed 292 walks and 1.0 completed 333. Their pictures differed. Neither setting changed budgets1 arithmetic.

## Workstation energy finding

The ws captures at 9b621167f reported zero bounced direct and cached energy across all enabled presets. The earlier laptop run in 8775c5d43e72456bb13b262a229cd932 recorded both. On ws I repeated the 320×180 full-budget control with the pre-settings LightGather and ShadowVisibilityWave from c9907b560 (a928adad96b14eda827b3ab78b1674b9). Both runs completed 885 walks with 81.627 sky and 0.187 sampled emitter, and zero for the other two sources. This comparison holds the host fixed and isolates the two walk shaders.

I used isolated diagnostic versions of LightGather on ws to count stages in the observation lanes. Those runs are excluded from the luminance table. In f8c6558cdc77475fa4174a28e0a7e090 all 225 secondary hits reached diffuse shading. In 4bc1d18a1ddc4e87b1f6b99e44671805 all 225 had positive ray weight but only one summary provided color. In 6ca773f14b8d4af3a893ae2206a1bb32 none of the returned owners matched the selected part's body. Reading the body from the selected part restored 5.323 bounced direct and 7.040 cached at 885 completed walks (226203329a4f430d96df943953f31512). The new fixed-budget regression failed both positive-energy assertions on the original shader (c3b396beed414257938b0f95d3080fcc). The fix changes only the body used for secondary material lookup.

The laptop build passed in 8871c56b667940ee8a1b7b14aa2099a5. On the RTX 3060 Laptop GPU through Dozen the fixed regression passed in 40287f1c6f56463593bc4d832c15b3de. The same 885 completed walks returned 82.262 sky, 5.353 bounced direct, 7.065 cached and 0.189 sampled emitter. The ws before and after comparison above used the same Radeon adapter.

## Final adaptive walk observations

All 16 ws GPU and application entries passed in d0d978460de4498cb393c0a879723fb9. They cover the default GPU witness, exact shadow comparison, reload, target growth, six settings controls and six launcher/editor runs. The three budget views produced distinct images, as did history on and off. The earlier ws run 11b1b12b75ca48e7bce9423e03a499d3 predates the owner fix. The table and pictures use matched laptop captures afbcdde5d68e4a94ad36fb063b19d7a4 and 24152c22d6274d05bdb490330544ce07. All 13 integrated cases passed on c4a9095ed after deleting the unused cell variants. The earlier run 72de77e89e0e46e3a8a8e8cd20c4eea6 also passed before removal. With 14,400 possible walks per frame, the adaptive schedule changed across runs. The completed count excludes empty primary samples. Values are summed first-surface linear luminance rounded to three decimals. A cached return can include earlier light from any source.

| Preset | Scene | Scheduled | Completed | Sky | Bounced direct | Cached | Sampled emitter |
|---|---|---:|---:|---:|---:|---:|---:|
| default | static | 5439 | 1565 | 148.772 | 11.054 | 11.114 | 0.319 |
| off | static | 0 | 0 | 0.000 | 0.000 | 0.000 | 0.000 |
| off | body | 0 | 0 | 0.000 | 0.000 | 0.000 | 0.000 |
| off | sun | 0 | 0 | 0.000 | 0.000 | 0.000 | 0.000 |
| low | static | 2887 | 376 | 35.710 | 2.150 | 2.437 | 0.083 |
| low | body | 3363 | 998 | 82.041 | 6.969 | 8.872 | 0.162 |
| low | sun | 3382 | 1057 | 87.227 | 5.643 | 9.216 | 0.173 |
| medium | static | 3943 | 864 | 82.057 | 7.841 | 7.046 | 0.224 |
| medium | body | 3243 | 985 | 92.754 | 6.540 | 6.963 | 0.134 |
| medium | sun | 3341 | 1022 | 84.960 | 5.497 | 8.420 | 0.167 |
| high | static | 3976 | 964 | 93.619 | 8.179 | 8.121 | 0.264 |
| high | body | 3330 | 1024 | 84.167 | 6.685 | 9.110 | 0.157 |
| high | sun | 3341 | 1022 | 84.960 | 5.483 | 8.516 | 0.167 |

The default case uses no settings file and four frames. The twelve comparison cases use midday angle 0, 640×360, 16 frames, fixed exposure and no HUD. The body moves row 5 in +X and the sun rotates 45 degrees. The moving body smears on low and has a stippled trailing edge on medium and high. Moving shadows soften around the figure and tree. Accumulation and temporal reuse remain for L6.

I excluded the initial 12 baseline captures (57cadfa0664d4d37bb1277953ceedfb0). This configuration compiles out VIXEN_SHADER_SOURCE_DIR_OVERRIDE, so the preserved host could see later shader edits.

## Matched pictures

The isolated build 7d9a4935557a4920848b94f50dc25f66 passed the settings schema, store and light layout checks. Its compiled shader path points at .tmp/paired-base/VIXEN/shaders. The isolated e70239956 snapshot includes only the split directory guard in SpatialReuseShade. Both sides below were captured on the RTX 3060 laptop through Dozen with the same fixed exposure, pose and motion inputs.

I inspected every pair. All three off images match byte for byte. At low, medium and high the building front changes from red to orange and the roof and shaded tree are brighter. The left object visibly moves and the figure’s shadow shifts with the sun. The motion trails described above are present before and after. These are last-frame captures and do not establish flicker-free motion.

| Preset | Change | Before | After |
|---|---|---|---|
| off | static | ![off static before](integl1-visual/off-static-before.png) | ![off static after](integl1-visual/off-static-after.png) |
| off | body | ![off body before](integl1-visual/off-body-before.png) | ![off body after](integl1-visual/off-body-after.png) |
| off | sun | ![off sun before](integl1-visual/off-sun-before.png) | ![off sun after](integl1-visual/off-sun-after.png) |
| low | static | ![low static before](integl1-visual/low-static-before.png) | ![low static after](integl1-visual/low-static-after.png) |
| low | body | ![low body before](integl1-visual/low-body-before.png) | ![low body after](integl1-visual/low-body-after.png) |
| low | sun | ![low sun before](integl1-visual/low-sun-before.png) | ![low sun after](integl1-visual/low-sun-after.png) |
| medium | static | ![medium static before](integl1-visual/medium-static-before.png) | ![medium static after](integl1-visual/medium-static-after.png) |
| medium | body | ![medium body before](integl1-visual/medium-body-before.png) | ![medium body after](integl1-visual/medium-body-after.png) |
| medium | sun | ![medium sun before](integl1-visual/medium-sun-before.png) | ![medium sun after](integl1-visual/medium-sun-after.png) |
| high | static | ![high static before](integl1-visual/high-static-before.png) | ![high static after](integl1-visual/high-static-after.png) |
| high | body | ![high body before](integl1-visual/high-body-before.png) | ![high body after](integl1-visual/high-body-after.png) |
| high | sun | ![high sun before](integl1-visual/high-sun-before.png) | ![high sun after](integl1-visual/high-sun-after.png) |

## CONSOLIDATION ISSUES (non-facade deltas this lane needed)

- proposed: Derive the Undertow text provider from VIXEN .codex-worktrees
- proposed: Surface skipped shadow coverage and select the translated GPU smoke case
- proposed: Share the Dozen-safe part directory checks across lighting shaders
- proposed: Pin capture shaders to the tested build in correctness mode
- proposed: Provide cold-device budget inputs for standalone scene nodes
- proposed: Derive buffer sizes and dispatch groups from the live render target
- proposed: Prestage the pinned native source store on ws
- proposed: Preserve Gaia revision metadata during offline staging
- proposed: Declare GPU exclusivity in capture manifests
- proposed: Package the SVO shader includes with capture binaries
- proposed: Derive secondary material ownership from the selected part
- proposed: Prune obsolete shader interfaces when programs leave the manifest
