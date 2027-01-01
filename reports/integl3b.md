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
