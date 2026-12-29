using Yeroket.Util.KernelFramework;

namespace Vixen.Lighting;

// A thin interface transmits straight through. No volume or second
// intersection is implied. The dispatcher owns tracing and ray budgets.
[GpuStruct]
public struct SurfaceLobes
{
    public float mirror;
    public float sheet;
    public float reflectance;
    public float attenuation;
    public uint valid;
}

[GpuStruct]
public struct MaterialRayRequest
{
    public uint eventType;
    public float value;
    public float pdf;
    public float weight;
}

public static class MaterialRays
{
    public const uint Diffuse = 1u;
    public const uint Reflect = 2u;
    public const uint Transmit = 3u;
    public const float InvPi = 0.31830988618f;

    [KernelCallable]
    public static SurfaceLobes DeclareRays(float mirror, float sheet, float ior, float absorption)
    {
        SurfaceLobes lobes = new SurfaceLobes();
        lobes.valid = 0u;
        if (!(mirror >= 0f && sheet >= 0f && mirror + sheet <= 1f &&
              ior >= 1f && ior <= 5f && absorption >= 0f && absorption <= 1f)) return lobes;
        float r = (ior - 1f) / (ior + 1f);
        lobes.reflectance = r * r;
        lobes.attenuation = 1f - absorption;
        lobes.mirror = mirror;
        lobes.sheet = sheet;
        lobes.valid = 1u;
        return lobes;
    }

    // The current renderer palette is opaque. Reserve the smooth part
    // of the metallic response for a delta reflection.
    [KernelCallable]
    public static SurfaceLobes PaletteLobes(float metallic, float roughness)
    {
        if (!(metallic >= 0f && metallic <= 1f && roughness >= 0f && roughness <= 1f))
            return new SurfaceLobes();
        return DeclareRays(metallic * (1f - roughness), 0f, 1f, 0f);
    }

    // Delta events carry masses. Only the Lambertian branch uses a
    // solid-angle density. Tint and survival are applied by the caller.
    [KernelCallable]
    public static MaterialRayRequest RequestRay(SurfaceLobes lobes, float incidence, float draw, float outgoing)
    {
        MaterialRayRequest ray = new MaterialRayRequest();
        ray.eventType = 0u;
        ray.weight = 0f;
        if (lobes.valid == 0u || !(incidence >= 0f && incidence <= 1f &&
            draw >= 0f && draw < 1f && outgoing > 0f && outgoing <= 1f)) return ray;
        float d = 1f - incidence;
        float f = lobes.reflectance + (1f - lobes.reflectance) * d * d * d * d * d;
        float spec = lobes.mirror + lobes.sheet * f;
        float covered = lobes.mirror + lobes.sheet;
        if (draw < spec)
        {
            ray.eventType = Reflect;
            ray.pdf = spec;
            ray.value = spec;
            ray.weight = 1f;
        }
        else if (draw < covered)
        {
            ray.eventType = Transmit;
            ray.pdf = covered - spec;
            ray.value = ray.pdf * lobes.attenuation;
            ray.weight = lobes.attenuation;
        }
        else
        {
            ray.eventType = Diffuse;
            ray.value = (1f - covered) * InvPi;
            ray.pdf = ray.value * outgoing;
            ray.weight = 1f;
        }
        return ray;
    }

    [KernelCallable] public static bool IsMirrorRay(MaterialRayRequest ray) => ray.eventType == Reflect;
    [KernelCallable] public static bool IsSheetRay(MaterialRayRequest ray) => ray.eventType == Transmit;
}
