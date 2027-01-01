# L2 publication, residency and device budget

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
