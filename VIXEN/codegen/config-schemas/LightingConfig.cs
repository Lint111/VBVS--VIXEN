using Yeroket.Util.KernelFramework;

namespace Vixen.Gpu;

// Exposure and sky upload. LightingProfile, CelProfile, and Light are emitted
// from the render-system vocabulary; do not duplicate those GPU types here.

[GpuStruct]
public struct LightingConfig
{
    // Per-scene tonemap bias in EV. LightingConfigNode clamps this to [-16, 16].
    public float exposureCompensationEV;

    // Environment (sky) declaration. skyMode: 0 = vertical gradient
    // (skyColor * (1 - uv.y * skyGradientSlope)), 1 = solid skyColor.
    // The procedural starfield is a separate additive layer fed by SkySphereNode.
    public Float3 skyColor;
    public uint skyMode;
    public float skyGradientSlope;

    // Dynamic exposure (eye adaptation), read by ExposureReduce.comp. The meter
    // averages log2 luminance between the low/high histogram percentiles,
    // clamps it to [exposureMinEV100, exposureMaxEV100] (EV100 of scene units
    // with the K = 12.5 reflected-meter constant), targets exposureKeyValue
    // (middle grey) and adapts toward that target with separate rates (1/s)
    // for brightening and darkening scenes. exposureDeltaSeconds is this
    // frame's adaptation step; a zero step or rate snaps to the target.
    public float exposureKeyValue;
    public float exposureMinEV100;
    public float exposureMaxEV100;
    public float exposureLowPercent;
    public float exposureHighPercent;
    public float exposureSpeedUp;
    public float exposureSpeedDown;
    public float exposureDeltaSeconds;
    // Look saturation, applied by the tone map in linear space before the tone curve:
    // 0 = greyscale, 1 = unchanged (the neutral value), 2 = doubled chroma.
    // LightingConfigNode clamps this to [0, 2].
    public float lookSaturation;
    // Scheduler-derived frame seed, carried in the existing per-frame lighting ring.
    public uint frameSeed;

    // The selected legacy shade mode shares the config's remaining tail padding.
    public uint defaultRenderSystem;

    // Local atmosphere. Extinction per world unit falls to zero at the radius.
    // Zero density or radius leaves radiance unchanged.
    public Float3 hazeColor;
    public float hazeDensity;
    public Float3 hazeCenter;
    public float hazeRadius;
}
