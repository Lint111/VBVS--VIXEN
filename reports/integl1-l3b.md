# L3b: derive far forms from the recipe

Base: VIXEN d02d61927 with its pinned kernel 8e0c03a85. Read from source on 1 January 2027. No code changes, builds, captures or timings. Paths are relative to `VIXEN/`. **N** is `libraries/RenderGraph/include/Nodes`, **Scene** is `libraries/RenderGraph/src/Nodes/BodyOctreeSceneNode.cpp`, **Recipes** is `application/main/source/VulkanGraphApplicationRecipes.cpp`. "Kernel analysis" is the recipe analysis service in `RecipeAnalysisServiceText.cs`.

## Summary

Most of L3b can extend existing code. The kernel already derives simpler versions of a recipe with a proven geometric error ("shells"), and VIXEN already switches to them by projected size. The gaps are:

1. **Edited recipes lose their shells.** An edit, or a recipe added while running, goes back to full detail permanently. This is safe but slow, and it is the first thing to fix.
2. **Shells prove shape only.** Nothing bounds the change in colour, emission or normals. When a part is dropped, its colour is lost.
3. **Node summaries recognise a fixed list of shapes.** Recipes with shells, materials, emission or most operations get no usable summary.
4. **Plants use hand-written far rules**, which L3b must replace.

Recommended first step: fix gap 1, then replace the fixed lists with one kernel result that states validity, error and bounds for every requested output.

## The path today

| Step | Where | What it does |
|---|---|---|
| Derive | Kernel `DeriveShells`, called from `RecipeServices.h:665-822` | Up to three simpler programs per recipe, each with `certifiedError` in recipe units |
| Register | Recipes:572, 625, 671-706 | Each shell becomes its own recipe, keyed by content digest, with its own bound and grid |
| Switch distance | `N/RecipeLodBandTable.h:61-102` | Turns error and the pixel tolerance into a threshold |
| Select | `N/DistanceBricks.h:629-646`, called at 661-662 | Picks one form per instance per view, including off-screen shadow casters |
| Bound | `N/InstanceBoundDerivation.h:102-131` | The shadow radius covers every form that could be selected |
| Summarise | `N/NodeSummary.h:49-206`, called at Scene:1429 | One 64-byte row per tree node: inner solid, size, coverage, mean colour, emission, revisions |
| Upload | `N/PartDirectory.h:27-58` | Rows, parent links and part lookup in the frame's directory |
| Read | `shaders/PartDirectory.glsl:19-46` | `summaryLevel` climbs while a node is valid and smaller than the ray footprint |
| Use | `TraceWorld.glsl:426-439, 514`, `LightGather.glsl:128`, `LightNodes.glsl:29-35` | Summaries replace colour after an exact hit, stop shadow rays at the inner solid, and key stored light |
| Publish | Recipes:869-944, Scene:642-683, 784-905 | The worker builds registry, code, tables and layout. The frame swaps them together or keeps the old version |

The hot-reload branch named in `integplan1.md` (16c0b234e) is already in this base. L3b can use its atomic publication now.

Two useful properties already hold. Coverage estimates never block light: only `summarySolid` does. And each row carries separate shape and look revisions (words 11 and 12) that survive tree rebuilds.

## Gaps to close

**G1. Edits drop shells.** `AnalyzeEdit` (Recipes:473-516) calls `AnalyzeEntry` without asking for shells, and its cache clears them. Recipes with baked text still derive them there, but the edit path never registers them. `RecipeRegistry::Replace` erases the old shell keys. Only the pre-launch path at Recipes:625 registers new ones. `ReplaceProceduralRecipe` (Recipes:724) has the same omission before launch.

**G2. The error covers geometry only.** The kernel drops a union operand by radius and distance. It does not look at the operand's material or emission, so a small bright part can vanish. Owner ruling R860.2 asks for the dropped colour and emission to be folded into what remains.

**G3. Fixed lists decide validity.** These need to go:

- `N/NodeSummary.h:145-152` accepts only Sphere, RoundedBox, Ellipsoid, Union and Subtract.
- `N/DistanceBricks.h:42-70` (`RecipeSolid`) accepts only chains of spheres and boxes.
- `N/NodeSummary.h:110-111` rejects any recipe that has shells, so the two systems exclude each other.
- `N/NodeSummary.h:119` reads the instance colour, not the recipe's material output.

**G4. Plant rules.** `N/DistanceBricks.h:719-720` switches crowns at a fixed 45-pixel rule. `N/NodeSummary.h:123-136` projects plant ellipsoids and uses a hard-coded bark tint.

**G5. Unused fields.** Row words 7 and 8 are constants, so normal spread and roughness are not derived. Coverage (word 4), brightness variance (word 6) and emission (words 9 and 10) are stored, but no shader reads them.

**G6. Recipes with runtime inputs never get shells** (`RecipeServices.h:645-660`). The kernel request already accepts declared minimum and maximum values for each input, and its bound is then valid over that range. VIXEN does not pass them. `DeriveShells` also ignores them and must learn to use them.

**G7. Switching forms disturbs stored light.** The light key and change tracker both use the part's program index (`LightNodes.glsl:37`, `LightNodeStore.glsl:48-55`). A shell switch changes that index, so stored light restarts and nearby walks are told the scene moved.

## Design

### One result per recipe

Extend the kernel analysis result. Do not add a second analyser in VIXEN. For a recipe, its requested outputs and its input ranges, return up to three forms. Each form has:

| Field | Meaning | If it cannot be proven |
|---|---|---|
| Program and digest | The simpler recipe, as today | No form |
| Domain | Input ranges and frame types it holds for | Full detail outside the domain |
| Geometric error | Two-sided surface distance, as today | No form |
| Outer bound | Encloses this form and everything it replaces | No form |
| Inner solid | A box proven to be inside the surface | Empty, so it never blocks light |
| Per output: mean, spread, error | Area-weighted colour, emission, roughness and normal spread | That output is marked unavailable |
| Coverage by direction | Estimated projected area | Estimate only, never used for shadows |
| Reason | Why a field is missing | Shown in the log and the editor |

**How each part is derived, with no shape names**

- **Forms:** keep the existing search. Every operation already declares its own simplification rule and error.
- **Outer bound:** use the kernel's extent rules. The bound must cover the full recipe, every form, the blends between them, edits, and the whole input range.
- **Inner solid:** evaluate the distance over a box with the kernel's existing interval analysis. If the upper limit is below zero, the whole box is solid. Subdivide to a fixed depth and keep the largest proven box. This replaces `RecipeSolid` for every operation that has an interval rule.
- **Output values:** run the same interval analysis on each requested output. A constant gives an exact mean with zero error. A bounded value gives a range. Anything else is unavailable.
- **Means and spread:** sample the surface on a fixed lattice inside the bound, weighted by area. The published error includes the interval range of every cell, not only the samples.
- **Dropped parts:** add the dropped part's area-weighted outputs to the part that remains, and add the difference to the output error. Emission must keep its total power. If folding exceeds the limit, the part cannot be dropped.

Kernel sampling must be deterministic: fixed order, strict floating point, and identical bytes on a second run, as the shell derivation does now.

### Combining nodes

`Summarize` keeps its tree walk. Leaves read the kernel result for the **selected** form, so recipes with shells become valid. Parents add area-weighted means, and combine spread as the spread within children plus the spread between them. A parent is valid only if every child is. Its error is the largest child geometric error, plus the combined output error.

Overlapping children make summed coverage too high. Keep it marked as an estimate and include the overlap in its error.

### Choosing a form

Use one footprint function for the camera, shadow and bounce rays. Today selection uses the instance distance and focal length (`DistanceBricks.h:640`), while `summaryLevel` uses the ray cone.

A form or node is usable only when all of these hold:

1. Its projected geometric error is within the tolerance. Keep the current 1/8 pixel limit (`VulkanGraphApplication.h:115`) until captures support a larger one.
2. The error of every output this ray needs is within that output's limit.
3. Its domain contains the current inputs and frame.
4. Its revision matches the published generation.

Otherwise step to the next finer form, ending at the full recipe. A missing form is never an empty result. For blending, both neighbouring forms must pass on their own before they may mix.

### Edits

| Edit | Reuse | Recompute |
|---|---|---|
| Input value inside its declared range | All forms | Node rows above the part |
| Input value outside its range | Nothing | Full detail now, new forms in the background |
| Material or emission only | Shape, bounds and solid | Output fields and the look revision |
| Operation or structure | Unchanged recipes | That recipe's forms and the shape revision |
| Move or rotate | All forms | Instance bounds and node rows |
| Rejected or superseded edit | The last valid version | Nothing |

The cache key needs every input that can change the result: the drawn program including placed copies, glyph and path rows, requested outputs and their defaults, input ranges, and the kernel module digest. The current edit cache key (Recipes:486-490) leaves out requested outputs and ranges.

An edit should appear at full detail immediately. Its forms can arrive in a later publication.

### Publication

Add the form results to `RecipeTables`, beside bounds and bands. `PrepareTables` runs on the worker, and `PublishRecipes` swaps everything in one frame. The worker must register shells in its private registry before `CompileRecipes`, otherwise the compiled program will not contain them.

Publish in this order: full recipe, then bounds that cover the coming forms, then forms with their comparison result, then selection. The old version stays alive until its frames finish, as it does now.

For G7, build the light key from the base recipe's identity and shape revision, not the selected form. Report a move only when the base recipe, its bounds or its look changes. That file belongs to the light-cache owner, so agree on the identity word first.

## Interfaces

**From L3a (material and identity), needed first**

- One list of outputs: meaning, component count, unit, default, and how it averages. Today recipes can request only material ID and emission (`RecipeServices.h:928-929`).
- Where each value comes from: recipe, instance or material table, and which one wins.
- Stable identity for a recipe's shape and, separately, its look.
- Averaging rules. A material ID cannot be averaged, so resolve it to colour, roughness and metalness first.

**To L3a:** per output, a mean, spread, error and availability flag.

**From L2 (publication and residency)**

- One generation number covering code, bounds, forms, summaries and light revisions.
- Residency per node. A resident parent answers while children load, but only if it passes the four checks above. If it does not, it may still be shown as a placeholder and must be marked as one.
- Memory limits for forms and rows, with eviction that always keeps the full recipe and its bound.

**To L2:** bytes, build cost, dependencies and error for each form, so loading can be ranked.

**To L4 and L5:** the same record. An atlas or distance sample is another cached form of the recipe with its own error, not a new type of object.

## Missing kernel capabilities

1. Interval results for outputs other than distance, and requests for more than material ID and emission.
2. Inner-solid proof over a box. The interval analysis exists, but the service does not expose this result.
3. Output error and folding when a part is dropped.
4. Surface moments with a proven error.
5. Shells valid over an input range.
6. Extent rules for twist, bend, infinite repeat and displacement. VIXEN's `test_recipe_bounds.cpp:146, 155, 198` confirms these have no derived bound, so they get no shells. Transform, mirror and limited repeat do have bounds (`:164, 182`). The older kernel report `op-rl1.md` still lists those as missing.
7. A surface-distance proof for fields that are not true distances. `certifiedError` limits the field value there, not the distance (`op-rl1.md`, owner question 2). Use such forms only after an image comparison passes.

Kernel changes need their own lane and a pin update.

## Full-detail comparison

Every generated form is compared with its full recipe. A failure removes that form from the ladder, so selection uses the next finer one. The reason is recorded. No failure is fixed with a per-recipe exception.

**At build, CPU only, for every form**

- Surface points of each program lie within the stated error of the other.
- Output means and ranges contain dense samples of the full recipe.
- Random points in the inner solid are inside the full recipe.
- The outer bound contains sampled surfaces at both ends of every input range.
- A second run gives identical bytes.

**In captures, at the switch distance and one step either side**

| Case | What it catches | Fails when |
|---|---|---|
| Small bright part on a dark body | Lost emission | Total light differs beyond the output limit |
| Two-colour fine pattern | Wrong average colour | Mean or spread is outside its range |
| Thin wall with a doorway | Light blocked through an opening | Any ray blocked that full detail lets through |
| Thin rods and wires | Lost silhouette | Coverage differs beyond the limit, or gaps appear |
| Displaced sphere, grazing view | Shading jump | More than 8 levels of change, the existing switch limit |
| Mirrored and repeated parts | Bounds that miss a copy | Any surface outside the bound |
| Recipe input at minimum, middle and maximum | Form used outside its range | Any check above fails |
| Non-uniform scale and tiny scale | Error not scaled | Projected error exceeds the tolerance |
| Dense overlapping group | Coverage counted twice | Coverage is outside its stated error |
| Wind on plants | Bounds that miss motion | Any part outside its bound |
| Value, look and structure edits, plus a rejected edit | Stale forms | Old form or old colour visible after publication |
| Camera crossing the switch slowly | Pops and restarted light | More than 8 levels of change, or stored light resets |

Existing tests to extend:

- `LookdevCapture.LodBandSwitchIsInvisible` (`test_lookdev_capture.cpp:4183`) already holds the camera still and moves the threshold. It covers one fixture.
- `LodBandMirror.*` and `InstanceBoundDerivation.ShadowRadiusCoversEverySelectableShellWithoutChangingCameraDepth` (`:217`) cover selection and bounds.
- `SpatialTree.ShaderDecodedSolidStaysInsideWallAndOutsideDoor` (`test_distance_bins.cpp:258`) and `SpatialTree.SummaryVersionsFollowKeysAcrossReorderingAndPropagate` (`:205`) cover solids and revisions.
- The kernel's `RecipeShellDerivationTests` covers geometric error and repeatability.

## Work order

1. **Keep shells through edits (G1).** Derive and register them in the worker's registry before `CompileRecipes`. Test: after a structural edit, the recipe has shells for its new content and none from the old one. No kernel change.
2. **Agree on the output list with L3a**, and the generation and identity words with L2 and the light-cache owner.
3. **Kernel:** output ranges, inner solid, folding, moments, input ranges. Add the CPU comparisons in the same change.
4. **Replace the fixed lists (G3).** `Summarize` reads the kernel result. Delete `RecipeSolid` and the operation list. Existing solid and revision tests must still pass.
5. **Use the new fields.** Shaders read spread, normals and roughness, selection checks output errors, and all rays share one footprint.
6. **Stop form switches from resetting stored light (G7).**
7. **Plants (G4).** Express them as ordinary recipes with declared inputs, then delete the 45-pixel rule and the special summary. L7c owns this content, so do it with that lane.

Steps 1 and 2 can start now. Cache reads of new forms stay off until step 3's comparisons pass.

## Open points

- Output error limits need a visual decision. Start with the existing 8-level switch limit.
- How many recipes in the current packs would get usable forms is not known. Count them in step 3 before estimating any gain.
- Whether recipes with material operations pass the kernel's sampled proof today was not confirmed.
