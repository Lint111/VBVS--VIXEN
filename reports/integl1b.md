# Why the panel turned orange

The front panel and roof trim are authored orange (HullAccent, sRGB #fa9f4e). The cel profile turns them red on the shadow side. Enabling transport changed the material response in two places in SpatialReuseShade.comp.

* The cel base replaced ambient times the shadow-shifted color with node light times raw albedo. Even with zero direct sunlight the moving-sun panel lost its −18° shift.
* Direct lighting substituted a constant 0.25 footprint for the measured one and a continuous ramp for the profile's bands. The flat panel mixed in 24.52% lit hue instead of zero. Even the grey structure received 6.32 times as much warm direct red.

The [fixture](../VIXEN/application/main/include/graph/LookdevSceneDefinition.h) assigns both faces HullAccent. The [cel profile](celshade.md) specifies shadow and lit hue shifts, thresholds and softness. The [generated cel body](../VIXEN/shaders/Generated/RenderSystems.glsl) applies the shadow color to fill. The integration exposed two existing transport branches by enabling walks.

## Linear GPU measurements on 702f23332

On the laptop RTX 3060 through Dozen I recorded the actual shader terms before display mapping. A temporary shade probe used the last 48 observation pairs and a temporary readback copied them after dispatch. These rows replace walk telemetry in that experiment, so those totals are excluded. Both probes were removed before regression tests. Job 1aef131fcdf74cfe95843c16adbf7cb5 ran 640×360, midday angle 0, fixed exposure, HUD off, 16 frames. The controls used off, preserving high sampling and accumulation for the sun motion. Both control PNGs matched the corresponding L1 before files byte for byte. The transport rerenders differed in file hash from L1, so the numbers below describe those rerenders.

Panel (320,225), instance 1 part 3, linear albedo (0.955974, 0.346704, 0.076185) throughout. RGB terms are reflected contributions. Fill is ambient before and the combined node return after. The node cache mixes sky, bounced direct, history and emitters before shading.

| Frame | Fill | Direct sun | Other additive | After history |
|---|---|---|---|---|
| Static control | .133836 .011587 .010666 | .035548 .001785 .000371 | 0 | .169384 .013373 .011037 |
| Medium static | .103709 .035267 .009262 | .224674 .028932 .002344 | 0 | .327912 .063922 .011497 |
| Moving sun control | .133836 .011587 .010666 | 0 | 0 | .133792 .011582 .010666 |
| High moving sun | .107133 .035555 .009324 | 0 | 0 | .152036 .037241 .009187 |

At (320,150) the trim had the same albedo and direct terms, instance 1 part 6. At (320,168) the grey structure stayed instance 2 part 7, albedo (.162029, .168269, .181164). Its direct RGB rose from (.006025, .003754, .000882) to (.038080, .023341, .005574). The color shift is present before exposure and history.

## Repair and witness

The shade pass now keeps the incoming node light separate until the receiver applies the cel shadow color or Lambert albedo. Direct cel shading uses the same footprint, ramp and floor with either source of fill. The existing shadow visibility filter remains active. No palette, exposure, profile, cache or ray budget changed.

The laptop was less loaded at dispatch (load 5 on 16 cores versus 130 on 32). The worktree fast-forwarded from 7941bf441 to 702f23332 and already contained origin/wave/authoring-convergence (16c0b234e). Queued offline build-wsl.sh with the L1 provider roots passed render_settings_check, test_rendergraph_criticalnodes_gpurender2b and vixen_lookdev_capture builds in e0ed6c505bed460daed89d6513a5c875. The final test binary and schema check passed in a808c358bf70400d92e5b71ca0d398d0. The host compiles the shader at runtime. The WSL preset disables the GPU CTest entries, so a GPU-locked manifest invoked the test binary directly under the queue.

The first version of TransportPreservesCelShadowHue used the existing 180,000-ray fixture at 320×180 for six frames with fixed exposure. It requires completed walks and averages 11 interior pixels per face. A first 30° check admitted orange. The regression uses the midpoint between red and orange (15°). On the unchanged shader both faces failed in 22aebddf432140b290e4cc07c3b24fe8 (exit 8). Panel RGB sums 2444/1354/354 give 28.7°, trim 2415/1308/347 gives 27.9°.

In 42ec66877659493abf9d8d9bb10bdcff the corrected shader passed the panel but failed the small trim check. The 320×180 trim pixel at (160,75) has a bevel directly above it with normal (0,.827,.563), so the measured footprint legitimately blends lit hue. The final test uses the requested 640×360 view with a fixed 720,000-ray cap, preserving rays per pixel and the 15° test. The trim pixel at (320,150) has flat neighbors above and below with normal (0,0,1).

The final regression failed both assertions on the original shader in 7604a8d52d91462bb828818d016162a1 (exit 8). The panel measured 28.6° and the trim 28.5°. With the fix, ac9bd2fa885f456597ec85719f1b478a passed all five GPU cases including both captures, secondary returns, default walks and the hue regression. The latter scheduled 14,400 candidates and completed 3,369 walks. Both faces passed the red-sector check.

## Matched captures

Both corrected images show red front and trim with a dark neutral band. The moving-sun frame still has a blurred ground shadow. History and visibility filtering are unchanged.

| View | Before integration | Integrated | Fixed |
|---|---|---|---|
| Medium static | ![Before](integl1-visual/medium-static-before.png) | ![Integrated](integl1-visual/medium-static-after.png) | ![Fixed](integl1b-visual/medium-static.png) |
| High moving sun | ![Before](integl1-visual/high-sun-before.png) | ![Integrated](integl1-visual/high-sun-after.png) | ![Fixed](integl1b-visual/high-sun.png) |
