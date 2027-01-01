# Sampling GI on the laptop

workaround: The comparison switch VIXEN_EXACT_SUN and visibility flag in BodyOctreeSceneNode.cpp let the owner compare the exact wave with shared visibility before removal.

workaround: The light cache has a manually allocated 4-byte visibility word per home slot (8 MiB) in LightNodeCache.h and LightNodeLayout.glsl.in. The renderer has no derived visibility channel for the existing light cache. ShadowVisibilityWave writes the address in FrameHitPayload padding.

workaround: The look-dev fixture rotates the key by 45 degrees over the requested frames with VIXEN_LOOKDEV_MOVE_SUN. The preset has no motion track.

workaround: The handoff reference helper substitutes the spot shader and disables the node walk and fallback in the disposable native clone. The capture pipeline lacks a reference variant. All three restored shader hashes matched.

workaround: PartDirectory.h and PartDirectory.glsl manually agree on summary and link offsets. The shared directory has no packed side-buffer generator.

## Ray budget

07acc211a raises the authored default to 6,000,000 and regenerates the settings schema and native descriptor. Primary and direct visibility take priority. When they consume the target, the frame launches zero indirect walks and stops reading the unwritten light cache. At 4K even primary rays alone exceed the target. Mandatory rays can exceed it.

For consideration only, a target that funds all requested walks would be
`width × height × (1 + max(1, activeDirect) + reservoir) + 3 × bounceMax × 4 × ceil(width/8) × ceil(height/8)`.
Reservoir is 0 or 1. This follows the current walk accounting and makes no hardware cost guarantee. The default remains a number.

## Directional visibility

ffdce62a2 uses the first direct slot when directional. Each visible pixel checks its node cell swept along the light direction against the resident tree. Other overlapping parts force an exact ray even for subpixel occluders. With a clear sweep the biased ray still checks its own part bound. The wave reduces same-frame votes at the node home slot, so conflicting votes or collisions retain exact pixel bits. A fully blocked patch still needs exact rays to establish agreement. The shade pass uses visibility once, before the existing penumbra filter. Direct radiance stays out of indirect flux.

## Checks

The base aa7f401e4 passed both settings checks and 114 core tests. The native clone builds committed tips. The budget commit passed both settings checks, both new budget tests and 9 baseline shadow tests. The sunlight commit passed the light layout check and 10 shadow tests including the new GPU test. Its 8×8 image matched the exact control and the cache contained both edge and clear votes.

The capture base is 7b7de6069, merging origin/wave/authoring-convergence at 99b914059. Native test logs are under /mnt/c/vixen-native/gipipeline1/.tmp/test/ with names gistep4-base, gistep4-budget, gistep4-shadow-base, gistep4-thin and gistep4-sun-suite, each ending in .log.

## Picture comparisons

Each sheet shows the exact control, node visibility and path-traced reference from left to right. All nine frames and three sheets were inspected. The reference uses exact direct visibility and path traces indirect light at shared 4×4 spots. It accumulates eight paths per spot per tick after warm-up for static scenes. Moving cases use 256 paths per spot without history. This checks the indirect estimate and visible shadow placement. It shares the renderer's direct-ray implementation.

| Sheet | Reference directory | New vs reference RGB PSNR |
|---|---|---|
| [Static](gistep4-visual/static.png) | gistep4-static-ref | 38.97 dB |
| [Moving rock](gistep4-visual/rock.png) | gistep4-rock-ref | 37.05 dB |
| [Moving sun](gistep4-visual/sun.png) | gistep4-sun-ref | 37.08 dB |

The shadow footprints agree visually. The moving rock has small shading differences at the figure. The façade under the rotating sun shows mottled indirect light in both cached pictures. The comparison switch remains for owner review.

The look-dev captures use midday, angle 0, HDR exposure 1, hidden HUD and 64 frames with transport enabled. The root is `/mnt/c/vixen-native/gipipeline1/.tmp/cap/`. Each directory below contains `midday-angle-0.png`. Before uses VIXEN_EXACT_SUN=1. After uses the same executable without that variable. RGB PSNR is between those two pictures, with higher values indicating closer agreement.

| Scene | Before | After | RGB PSNR | Visual inspection |
|---|---|---|---|---|
| Static | gistep4-static-before | gistep4-static-after | 69.31 dB | Figure and tree shadows agree visually. |
| Moving body | gistep4-rock-before | gistep4-rock-after | 64.01 dB | Row 5 moves 0.05 units per frame toward +X. Rocks reach the figure, with no visible shadow left behind. |
| Moving sun | gistep4-sun-before | gistep4-sun-after | 66.74 dB | Figure shadow turns right and tree shadow widens in both. |

The pairs differ slightly. The handoff reports about 68 dB between repeated indirect renders. The initial gistep4-body-before and gistep4-body-after attempts both failed because midday has no row 13. Repeating with row 5 succeeded and both logs show motion at frame 64.

## Shared summary

The merged baseline passed 13 tree, binning and budget tests. On 6db313832 the full core executable passed 119 tests across 28 suites, and all 10 ShadowCorrectnessTest cases passed, including the thin-blocker comparison. LightNodes.cmake passed in check mode. See gistep4-tree-base.log, gistep4-core-final.log and gistep4-summary-suite.log under the native test log directory above. The new core cases cover root growth and camera rebasing, a material edit across terminal reordering, an animated shape invalidating its parent, and decoded wall solids on either side of a coordinate shift with a doorway cut out.

6db313832 keeps each Branch at 32 bytes. The same publication appends 64 bytes per node, then a 4-byte parent per node and a 4-byte terminal index per part. This lets the existing camera and light tile entries keep their part ids and coverage masks. Resident and tiled queries look up the same records. The cone chooses the coarsest valid summary whose full branch diameter fits. Camera and walk hits retain exact geometry, with distant colour from the summary. Light walks still leave emission to the lamp draw.

The key occupies words 14 (low) and 15 (high). All 64 bits are an FNV-1a fingerprint in CellAddress::key. It consumes the signed size exponent, the three absolute cell indices as doubles with canonical zero, and an owner and ordinal discriminator for terminal payloads sharing a cell. Each input word feeds least-significant byte first. A centred root joins the signed octants. Planet uploads provide their double-precision camera origin. Fixed 19-bit axes would wrap at 262,144 one-metre cells. The fingerprint retains planet-scale inputs, with a residual collision risk. The CPU checks the full address before inheriting counters and disables colliding far forms in one publication. Versions follow the last publication, with new or returning cells starting at the current generation.

Supported solids include static uniform spheres and literal sphere or rounded-box recipes with successive subtractions. Each cutter leaves at most one surviving slab. Animated, displaced, stored, split and unproved forms have no guaranteed interior. Parent boxes inherit one child's interior. Packing reserves a floating-point margin and another quantisation step. Only the solid can prove a blocker. Coverage is an area estimate and may overestimate overlapping projections. Closed forms use a zero mean normal. Unproved rows carry fallback material values and cannot substitute for full detail.

## SPT DISPOSITION

No task IDs were assigned.

## CONSOLIDATION ISSUES

- proposed: Reuse the compiled shadow fixture for subpixel blocker checks
- proposed: Select look-dev moving bodies by material across presets
- proposed: Derive sun visibility storage and its hit address from the light cache layout
- proposed: Declare look-dev sun motion and reference selection in capture scenarios
- proposed: Derive shared node record offsets and links from one layout

## Agreement corrections after 6db313832

This section supersedes the initial key, validity and inset descriptions above.

- 6178b92c9 separates validity from occlusion. Form bit 0 permits the surface summary. A wind-blown leaf or stem can contribute projected area, linear colour and emission without a guaranteed interior. The foliage test expands a real 12-branch plant and checks each leaf and the aggregate.
- a81bb31dc replaces the fingerprint with an exact 64-bit address. CellAddress::key owns the layout. Bits 0–18, 19–37 and 38–56 hold signed two’s-complement X, Y and Z centre coordinates in half-side units. This represents the centred root as zero coordinates and ordinary cell centres as odd integers without a special root bit. Bits 57–63 contain log2(side) + 64 for exponents −63 through 63. Coordinate values outside −262144 through 262143 and unsupported exponents give key zero. Those cells cannot read or deposit light. Terminals publish zero and keep the part-based light key. CPU terminal counters use owner and ordinal separately.
- 966337187 moves each clipped bound inward twice with nextafter, rounds inward, then advances one more 16-bit step. A collapsed or unsafe decode leaves an empty solid. The wall test checks separation of the whole box from the door as well as the generated distance functions at its corners.
- Summarize is the sole fill for ordinary and planet scenes. The planet capture supplies only the double-precision origin. The remote wave still pointed to 99b914059 at the overlap check and did not contain lane-hotreload1 (16c0b234e).
- The first corrected core run on 966337187 passed 121 of 122 tests. SummaryVersionsFollowKeysAcrossReorderingAndPropagate found that equal-volume child solids could select a different parent box when reordered. See gistep4-corrected-core.log. b79d476bf orders tied boxes by their corners and checks all three packed axes for equality after reordering.
- Fresh native builds on b79d476bf passed 122/122 core tests across 28 suites (gistep4-tie-core.log) and 10/10 GPU shadow tests (gistep4-tie-shadow.log). The rerun includes the tied-box regression, foliage, signed coordinate limits, root growth, rebasing, exact inset, doorway and thin-blocker comparisons.
- Both planet captures passed with readback. Under the capture root, gistep4-c2/C2.png shows the diagonal day/night boundary and gistep4-c4a/C4a.png shows the lit station and its four panels. I opened both images and verified byte identity against f-C2/C2.png, f-C2b/C2.png and f-C4a/C4a.png respectively.

### Corrected pictures

Each row links the inspected comparison sheet. Left is the earlier exact control, middle is b79d476bf, right is the earlier path-traced reference. The middle frames use the same camera, 64 frames and motion settings as the controls. Values are RGB PSNR in dB.

| Scene | Middle frame directory | vs control | vs reference |
|---|---|---:|---:|
| [Static](gistep4-visual/static-corrected.png) | gistep4-static-corrected | 68.66 | 38.97 |
| [Moving body](gistep4-visual/rock-corrected.png) | gistep4-rock-corrected | 64.22 | 37.07 |
| [Moving sun](gistep4-visual/sun-corrected.png) | gistep4-sun-corrected | 65.98 | 37.09 |

The figure and tree shadows match the control visually. The rock shadow moves with the rock and leaves the original position clear. Under the moving sun the front wall still has some mottling. These frames check the visible results. The 1080p and 4K checks exercise budget arithmetic in the core suite, without high-resolution picture captures.

### Remaining review

Keep VIXEN_EXACT_SUN until the owner reviews these pictures. The conservative patch test can still trace exact rays for uniform patches when available bounds cannot certify the result. The remote wave has the fallback-folder fix from 362fc626d. I used the handoff RestoreFallbackFolders and WSLENV exports before merging and omitted both for merged builds.

The final render_settings_check on b79d476bf passed both the schema and native descriptor checks. The final remote check still returned 99b914059, already merged into this lane. The local land7b-release ref contains hotreload at 16c0b234e, but the remote wave does not. I left that pending integration to the lander.
