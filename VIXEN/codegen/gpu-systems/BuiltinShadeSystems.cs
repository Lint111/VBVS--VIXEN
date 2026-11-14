using Undertow.Sim.Systems;
using Unity.Mathematics;
using Yeroket.Util.KernelFramework;

namespace Vixen.Codegen.Gpu;

// These are the typed faces of the channel/support rows consumed by the generated
// render-system bodies. The channel facets own provider/residency/image semantics;
// the fields below are the value shape that both generated backends lower.
public struct Camera { public float3 direction; }
public struct Color { public float3 value; }
public struct Normal { public float3 value; }
public struct Roughness { public float value; }
public struct Metallic { public float value; }
public struct Emission { public float value; }
public struct Material { public float value; }
public struct CelProfile
{
    public float ambient;
    public float shadowThreshold;
    public float litThreshold;
    public float shadowValue;
    public float litValue;
}
public struct LightSet
{
    public float3 direction;
    public float3 radiance;
    public float ambient;
}
public struct ShadedRadiance { public float3 value; }

[KernelSystem("core:shade-unlit", Emit = KernelEmitTargets.Glsl)]
[Relaxed("visual-only built-in unlit shading parity")]
public static class ShadeUnlitSystem
{
    [Update]
    public static void Run(in Color color, in Emission emission, in Material material,
                           ref ShadedRadiance radiance)
    {
        float materialFactor = 1.0f + material.value * 0.0f;
        radiance.value.x = color.value.x * materialFactor + color.value.x * emission.value;
        radiance.value.y = color.value.y * materialFactor + color.value.y * emission.value;
        radiance.value.z = color.value.z * materialFactor + color.value.z * emission.value;
    }
}

[KernelSystem("core:shade-cel", Emit = KernelEmitTargets.Glsl)]
[Relaxed("visual-only built-in cel shading parity")]
public static class ShadeCelSystem
{
    [Update]
    public static void Run(in Color color, in Normal normal, in Roughness roughness,
                           in Material material, in CelProfile profile, in LightSet lights,
                           ref ShadedRadiance radiance)
    {
        float ndotl = normal.value.x * lights.direction.x
                    + normal.value.y * lights.direction.y
                    + normal.value.z * lights.direction.z;
        if (ndotl < 0.0f) ndotl = 0.0f;
        float thresholdSpan = profile.litThreshold - profile.shadowThreshold;
        if (thresholdSpan < 0.0001f) thresholdSpan = 0.0001f;
        float band = ndotl < profile.shadowThreshold
            ? profile.shadowValue
            : ndotl > profile.litThreshold
                ? profile.litValue
                : (ndotl - profile.shadowThreshold) / thresholdSpan;
        float materialFactor = 1.0f + material.value * 0.0f;
        float redLight = lights.ambient + lights.radiance.x * band;
        float greenLight = lights.ambient + lights.radiance.y * band;
        float blueLight = lights.ambient + lights.radiance.z * band;
        float roughnessFactor = 1.0f + roughness.value * 0.0f;
        radiance.value.x = color.value.x * materialFactor * redLight * roughnessFactor;
        radiance.value.y = color.value.y * materialFactor * greenLight * roughnessFactor;
        radiance.value.z = color.value.z * materialFactor * blueLight * roughnessFactor;
    }
}

[KernelSystem("core:shade-lambert-ggx", Emit = KernelEmitTargets.Glsl)]
[Relaxed("visual-only built-in Lambert plus GGX shading parity")]
public static class ShadeLambertGgxSystem
{
    [Update]
    public static void Run(in Camera camera, in Color color, in Normal normal,
                           in Roughness roughness, in Metallic metallic,
                           in Material material, in LightSet lights,
                           ref ShadedRadiance radiance)
    {
        float ndotl = normal.value.x * lights.direction.x
                    + normal.value.y * lights.direction.y
                    + normal.value.z * lights.direction.z;
        if (ndotl < 0.0f) ndotl = 0.0f;
        float view = -(normal.value.x * camera.direction.x
                     + normal.value.y * camera.direction.y
                     + normal.value.z * camera.direction.z);
        if (view < 0.0f) view = 0.0f;
        float roughnessValue = roughness.value;
        if (roughnessValue < 0.001f) roughnessValue = 0.001f;
        if (roughnessValue > 1.0f) roughnessValue = 1.0f;
        float specular = (1.0f - roughnessValue) * (1.0f - metallic.value * 0.5f)
                       * view * ndotl;
        float materialFactor = 1.0f + material.value * 0.0f;
        float redLight = lights.ambient + lights.radiance.x * ndotl + specular;
        float greenLight = lights.ambient + lights.radiance.y * ndotl + specular;
        float blueLight = lights.ambient + lights.radiance.z * ndotl + specular;
        radiance.value.x = color.value.x * materialFactor * redLight;
        radiance.value.y = color.value.y * materialFactor * greenLight;
        radiance.value.z = color.value.z * materialFactor * blueLight;
    }
}
