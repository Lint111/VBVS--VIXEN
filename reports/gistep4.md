# Sampling GI on the laptop

workaround: The comparison switch VIXEN_EXACT_SUN and visibility flag in BodyOctreeSceneNode.cpp let the owner compare the exact wave with shared visibility before removal.

workaround: The light cache has a manually allocated 4-byte visibility word per home slot (8 MiB) in LightNodeCache.h and LightNodeLayout.glsl.in. The renderer has no derived visibility channel for the existing light cache. ShadowVisibilityWave writes the address in FrameHitPayload padding.

workaround: The look-dev fixture rotates the key by 45 degrees over the requested frames with VIXEN_LOOKDEV_MOVE_SUN. The preset has no motion track.

workaround: The handoff reference helper substitutes the spot shader and disables the node walk and fallback in the disposable native clone. The capture pipeline lacks a reference variant. All three restored shader hashes matched.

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

## SPT DISPOSITION

No task IDs were assigned.

## CONSOLIDATION ISSUES

- proposed: Reuse the compiled shadow fixture for subpixel blocker checks
- proposed: Select look-dev moving bodies by material across presets
- proposed: Derive sun visibility storage and its hit address from the light cache layout
- proposed: Declare look-dev sun motion and reference selection in capture scenarios
