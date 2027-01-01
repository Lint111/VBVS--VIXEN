# L2 publication, residency and device budget

## Baseline

Started at 7941bf441. Merged c6324bb92 and b4877513c to fca913a74, retaining both editor include sets. The local velocity-2 tag and origin/wave/authoring-convergence (16c0b234e) were ancestors. The known test_b1_occlusion_ab failure belongs to occl1 and remains unchanged.

The laptop had load 11.84 on 16 CPUs versus 167.22 on 32 for ws. Used the assigned Linux checkout and vixen-wsl-debug. Logs live under ~/scripts/codex-runs/codex-integl2-0101.jobs/20270101T154111Z-1913468-*.log.

Job 3ca36a2960ac49129f8c23ee61e78b18 exited 2 before configure. The queue refused explicit --parallel even with the grant. Removed that argument for job 84955844f7434fe5b87f2330d3cb9079. Both requested render_settings_check, light_nodes_check, test_rendergraph_core and test_rendergraph_criticalnodes_gpurender2b.
