# L2 publication, residency and device budget

## Landing

The assigned lane includes hot reload through b4877513c and L1 through c6324bb92. The only merge conflict was the editor include list. The L2 slices are 99f9583fd (ray target), 612611dc6 (publication), cd3cbcdb3 (directory and feedback), 7990af44f (GPU witness), 1b021695f (history allocation) and 340664b21 (parent selection and pressure). No timing campaign or push.

## Scene coordination with L3

- In BodyOctreeSceneNode.h, LightStorage records the atlas and history commitments. In BodyOctreeSceneNode.cpp, PrepareUpload and PublishRecipes check the mandatory prefix, tree and root without requiring optional rows to fit. Existing readers, bindings and retirement still follow the hot reload path.
- AvailableHeap and LightStorage use the device manager, live budget when available, binding range and settings shares. BuildRenderGraph supplies the two probe atlas sizes and actual extent. The history hash table shrinks by powers of two. The sun and part arrays retain their generated maxima. The memory estimate conservatively reserves atlas and history bytes even if live usage already reflects them.
- DistanceFrame funds scouts from spare capacity, checks the retired slot against world identity, recipe serial and instance epoch, applies forecasts, publishes the compact rows and records loads, evictions, peak rows and overrun. A pressured slot can shrink after retirement. Assemble and recipe form selection are unchanged. NodeSummary.h propagates the published serial through both signatures. Each recipe publication invalidates recipe light revisions conservatively, including unchanged recipe readers.
- GPU residency covers optional summary rows. CPU source summaries, full recipes, bounds, signed edits and links remain available. The shader uses a valid parent only within its footprint test and otherwise evaluates the full recipe. Scout words carry one-based terminal part IDs from actual secondary hits. They have no independent queue or new binding. No extra rays are launched. The L5 directional atlas and L7 planet page producers are outside this lane.

## Final verification

Job 36678ef88f404e73b6b53946eb38a56a reproduced a forecast retaining rows 0 and 7 when row 0 alone sufficed. The regression now checks a distant view, a jump back to near detail, an empty view, tight capacity, duplicate and invalid feedback, a predicted turn and return.

The pre-witness wave merge was already current. Job 99ba21a2138043729f7c2b67ad8ee2bc passed render_settings_check, light_nodes_check, the capture build and all four affected test binaries. Recipe preview and edits passed 7, RenderGraph core 132, GPU render 14 and infrastructure 138. Ten hardware ray-query cases skipped because Dozen on the RTX 3060 Laptop lacks VK_KHR_acceleration_structure. Total 291 passed, 10 skipped. The separate test_b1_occlusion_ab remains the dispatched known red (37 vs 22, see integl1.md), excluded and unchanged for occl1.

Final readback job f275a0566b2c4da6bea7fa5a1f2cf24e passed all four cases on 340664b21. The queue stored the results in integl2/20270101T201710.1651877. Default completed 591 of 3504 scheduled walks, growth 555 of 4067, secondary 885 of 3680 and cel 3369 of 14400. Secondary bounced direct and cached luminance sums were 5.3232 and 7.0911. The automatic target varies with observed stage costs. These four checks bring the total to 295 passes.

## CONSOLIDATION ISSUES

- Align VIXEN baseline instructions with native queue jobserver width
- Derive merged SDI refresh from shader access changes
- Generate the variable history and feedback address calculations for both readers
- Expose the four lookdev readback checks through the translated GPU queue

## Baseline

Started at 7941bf441. Merged c6324bb92 and b4877513c to fca913a74, retaining both editor include sets. The local velocity-2 tag and origin/wave/authoring-convergence (16c0b234e) were ancestors. The known test_b1_occlusion_ab failure belongs to occl1 and remains unchanged.

The laptop had load 11.84 on 16 CPUs versus 167.22 on 32 for ws. Used the assigned Linux checkout and vixen-wsl-debug. Logs live under ~/scripts/codex-runs/codex-integl2-0101.jobs/20270101T154111Z-1913468-*.log.

Job 3ca36a2960ac49129f8c23ee61e78b18 exited 2 before configure. The queue refused explicit --parallel even with the grant. Removed that argument for job 84955844f7434fe5b87f2330d3cb9079. Both requested render_settings_check, light_nodes_check, test_rendergraph_core and test_rendergraph_criticalnodes_gpurender2b.

The automatic-width build exited 0 on kernel 8e0c03a85339eb2bdf02ead563647042753be706. No regeneration or exclusions were needed. Job 63dfd9d4512443f5a118083b598366a5 passed 25 focused core tests and all 10 ShadowCorrectnessTest cases on the Dozen route with no skips.

## Work budget

Job 91eea9105290465ead9db3243822d51b reproduced a one-ray target instead of 2000 when a visibility cost arrived without a frame period. Require both inputs before replacing the adapter estimate.
Job 18b0412b00ec453baced330c52ff80f9 rebuilt core and passed all six ray and upload budget tests.

## Publication

Job e4cf783f56304099ac4c6255d786ce40 showed unchanged shape and look revisions (1 vs 1) after a reader serial change with identical bounds. Include the full recipe serial in terminal recipe signatures. Parent revisions propagate and both light lookup and movement tracking consume the terminal revisions instead of the chunk index. Camera-only changes leave them intact. Job a3b345b8fdaa48019563c263bb71cf37 passed 15 spatial, two recipe lifetime (including rollback), and ten shadow cases.

## Level residency

Job d2ac1be50ed04ed0ba7fa1a898187096 reproduced 233 words for a cold eight-child directory, identical to dense storage. The compact directory keeps tree links, revisions and terminals. Its root and selected descendants reference packed summary rows. Missing or invalid summaries fall through to full evaluation. Job 345740f51b36453d810b626ca6248dc0 stopped at the SDI drift gate (exit 6). Job 77416bd77fde42e1861c945e312b4e95 ran sdi_merged_regen, changed only binding 16 access in ShadowVisibilityWave-SDI.g.h, then passed the gate, 23 core, two lifetime and ten shadow cases. These cases did not exercise GPU scout writes.

Job d4210c051aa54163af21f6fb0bd64de3 passed the new GPU bounce regression. An off-camera sphere absent from the resident set appeared in the mapped scout words after actual walk dispatch, entered the next directory and left all other words byte-identical.

## Device capacity

Job 131e327cc8be4149a093558d9d90baac showed 76,818,944 bytes at 64×64 and eight bytes of misalignment at 65×65. Job bc5342a2385743c3831eda5493f28669 regenerated the light layout and SDI, built the capture application and passed 24 core, two lifetime and eleven shadow cases. Only LightNodeLayout.glsl changed under generated paths for this step.

Readback job a6a50d28242c414690b2f261b42e1b38 ran the four generated CTest commands and environments directly on display :0 (WSL marks them disabled). All passed. The queue capture directory was integl2/20270101T195123.828533. Completed/scheduled walks were 166/1158 default, 549/4035 after growth to 641×361, 885/3680 secondary and 3369/14400 cel. Secondary bounced direct and cached luminance sums were 5.3232 and 7.0832. These are correctness observations only.
