# L3a and L3b

## L2 publication and identity contract

Use a uint64 publication generation for the accepted registry, executable readers, operands, bounds, comparison results and summary rows. Carry the candidate request serial through the worker and install it only on successful frame publication. Reject results for another generation. A failed or superseded candidate leaves the live generation unchanged.

Key hits and picks by the stable instance, base recipe and terminal part. Keep signed spatial cell coordinates and level for light lookup. Preserve the existing uint32 shape and look revisions in summary words 11 and 12. Shape covers the full drawn program, geometry inputs, edits, placement and motion envelope. Look covers resolved channels, defaults, table contents and emission. A form key, resident slot or selected band must never substitute for base identity. A band switch alone changes neither revision. Generation gates publication coherence, while matching identities and revisions permit reuse across generations. This is the proposed handoff to L2, pending integration.

## Typed outputs

| Output | Exact source and fallback | Summary rule |
|---|---|---|
| Signed field, float in recipe units | Full composed recipe including edits, required | Bound the field error separately from surface displacement. Scale to world units before projection. |
| Identity and material, uint32 components | Exact winner and terminal part, recipe material falling back to the instance default, zero means no table modulation | Preserve categorical values only on unanimous agreement. Refine ambiguous picks. |
| Albedo, linear float3 | Instance tint times surface albedo, white multiplier when absent | Area-weighted first and second moments after resolving material |
| Normal, unit float3 | Transformed surface normal or geometric gradient | Area-weighted vector and angular spread. Refine a degenerate direction. |
| Roughness and metalness, unit floats | Surface override then material then 0.5 and 0 respectively | Area-weighted mean and variance |
| Emission, linear float3 | Resolved colour times positive recipe intensity, then declared or instance intensity, default zero | Preserve integrated power, including dropped operands |
| Directional coverage and depth, fraction and world distance | Exact silhouette and first intersection | Projected-area estimate with overlap error and conservative depth interval. Only a proven inner solid can block a ray. |

These are requested semantics for generated lowering. The pinned GPU field request currently exposes only material ID and emission (RecipeServices.h lines 926–929). TraceWorld.glsl currently leaves procedural roughness at 0.5. New summaries need an availability bit, conservative interval, measured moments and certified error per requested output. Missing proof requires finer detail. No new cache read is authorized by a geometric error alone.

## Verification scope

Starting checkout 7941bf441 fast-forwarded to c6324bb92. Both origin/wave/authoring-convergence and velocity-2 were ancestors. The known test_b1_occlusion_ab failure belongs to occl1. No relaxation or timing runs. The laptop had load 8.67 on 16 cores against ws 167.59 on 32. The WSL worktree uses build-wsl.sh with offline sources and the L1 provider roots. Scope covers the capture host and its recipe worker, kernel analysis, SVO registration, RenderGraph bands, summaries and publication.

## Edit path and witnesses

The initial build d615f389b5614052814e507ba265cb77 linked vixen_lookdev_capture, test_recipe_baker and test_rendergraph_core from c6324bb92 plus the test. CPU job 19fb30ed1c704eeabfecf3b8be9e317f passed 24 SpatialTree, LodBandMirror and InstanceBoundDerivation cases. Its baker selector matched zero cases, so no baker baseline is claimed. GPU job 9fe3d7619f4b4d21a2319054c5b2df9b ran LookdevCapture.EditedAndAddedRecipesPublishCurrentShells. The initial fixture had two keys. Pre-launch replacement, runtime structural replacement and runtime addition each failed the missing-key assertion at test_lookdev_capture.cpp line 3733 (exit 1).

The worker requests shells whenever the published tolerance permits them, bypassing the geometry-only cache. Registration uses the same closed-field check, digest sharing and shell analysis as startup. Unreferenced shell programs leave the candidate after all dirty rows have installed their new keys, before compilation. The frame thread handles content-cache registration. The exact preset keeps shells disabled. No Scene node, shader, timing setting or publication protocol changed.

Fetched and merged origin/wave/authoring-convergence again before verification (already current). Build 25c55dd078d247239f0ef1f659a57420 linked all three targets. The laptop was the less loaded host at build dispatch. Load shifted before test execution. The assigned worktree was absent on ws, so the matching binary witnesses stayed on the laptop.

CPU job c6afada2ee204313a90434fa9c0d43b0 ran both binaries without filters. All 11 recipe baker and registry tests and all 127 RenderGraph core tests passed. No cases were skipped.

GPU job 74b55ba578a84ba296f36a2defd969b9 passed the same regression on the laptop through Dozen. The initial keys ff000005 and ff000006 became ff000007 before launch. Runtime addition received ff000008 and structural replacement received ff000009. The test checks the current radius in every registered shell and absence of the replaced fixture’s old entries. This verifies current geometry and publication for the fixture. It does not compare all surface outputs or establish visual equivalence for arbitrary shells.

## Kernel dependency for L3b

The generated provider at 8e0c03a85339eb2bdf02ead563647042753be706 was verified in build/wsl/vixen-kernel-pin.json without an override. In build/wsl/codegen/recipe-services/YkRecipeAnalysis.h lines 138–187 the request accepts channel dependencies and parameter extrema, while the returned bound is a sphere and occupancy returns grid values. Lines 208–244 provide one geometric certificate per shell. The API at lines 255–287 has no per-output intervals, inner box proof, moments, dropped-output folding or comparison record. YkRecipeRuntime.h lines 124–133 can evaluate outputs and gradients at points. Samples cannot certify a solid or a worst-case error throughout a cell.

A kernel lane must extend the generated analysis service and publish a compatible pin. Return a result keyed by full program, form digest, output defaults, domain and kernel revision. Include conservative outer bounds, a proven interior if available, per-output availability, range, moments and error, and deterministic comparisons against full detail for every form. Reject failed forms before installing their keys. Until that exists, the two fixed lists in NodeSummary.h and DistanceBricks.h remain in place. No new summary or cache path was enabled. This dispatch assigns only the VIXEN worktree.

## CONSOLIDATION ISSUES (non-facade deltas this lane needed)

- proposed: Reject empty GoogleTest selections in scoped VIXEN witnesses
