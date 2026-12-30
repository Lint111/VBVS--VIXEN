using System;
using Yeroket.Util.KernelFramework;

namespace Vixen.Visibility;

// One local interval of a compiled field. No body identity, tile address,
// material or gradient enters the solver. A bounded field can read its
// occupancy certificate only at the sample selected by this invocation.
[GpuStruct]
public struct FieldRay
{
    public Float3 origin; public uint recipe;
    public Float3 direction; public float radius;
    public Float3 center; public float relaxation;
    public Float3 arguments0; public float stepScale;
    public uint parameterStart; public float worldScale;
    public Float3 gridMin; public float cellSize;
    public uint gridOffset;
    public uint gridDim;
    public float bias;
    public float angle;
}

// The outside endpoint must survive a secant solve. Reconstructing it from
// the world distance changes the entry-face rule at a thin cut.
[GpuStruct]
public struct VisibilityRoot
{
    public float t;
    public float outsideT;
    public uint steps;
    public uint flags;
}

public static class Visibility
{
    // Linked by the recipe compiler. The two root estimators are also
    // linked into the scalar replay via SdfCoreKernels.g.hpp.
    [KernelCallable] public static extern float FieldDistance(FieldRay ray, float t, bool shadow, bool refinement);
    [KernelCallable] public static extern float FieldClearance(FieldRay ray, float t, bool shadow);
    [KernelCallable] public static extern float SampleShell(FieldRay ray, float t);
    [KernelCallable] public static extern float ShellDistance(FieldRay ray, float t);
    [KernelCallable] public static extern float RecipeRootProbe(float beforeD, float d, float afterD, float span);
    [KernelCallable] public static extern float RecipeBracketRoot(float loT, float hiT, float loD, float hiD);

    [KernelCallable] public static extern bool RayCannotMove(float t, float nextT);

    public const uint Stalled = 8u;
    [KernelCallable] public static bool IsStalled(VisibilityRoot root) => (root.flags & Stalled) != 0u;
    public const uint Hit = 1u;
    public const uint Exhausted = 2u;
    public const uint Proxy = 4u;

    [KernelCallable] public static bool HasSurface(VisibilityRoot root) => (root.flags & Hit) != 0u;
    [KernelCallable] public static bool IsProxy(VisibilityRoot root) => (root.flags & Proxy) != 0u;
    [KernelCallable] public static bool RanOutOfSteps(VisibilityRoot root) => (root.flags & Exhausted) != 0u;

    // The built-in sphere and displaced sphere use the exterior endpoint
    // of the first crossing. A quadratic root cannot substitute for it.
    [KernelCallable] public static VisibilityRoot ShellRoot(FieldRay ray, float entry, float end)
    {
        VisibilityRoot result = new VisibilityRoot();
        float t = entry;
        float footprint = ray.bias / ray.worldScale + entry * ray.angle;
        int budget = footprint > 0.0f ? (int)math.min(-(float)Math.Floor(-(end - entry) / footprint), 2048.0f) + 1 : 128;
        float scale = math.clamp(ray.stepScale, 0.0f, 1.0f) / ray.relaxation;
        float outside = t;
        float closest = t;
        float gap = 1e30f;
        for (int i = 0; i < budget; ++i)
        {
            result.steps = (uint)(i + 1);
            float d = SampleShell(ray, t);
            if (d <= 0.0f)
            {
                float inside = t;
                for (int refine = 0; refine < 32; ++refine)
                {
                    float mid = 0.5f * (outside + inside);
                    if (mid <= outside || mid >= inside) break;
                    if (SampleShell(ray, mid) > 0.0f) outside = mid;
                    else inside = mid;
                }
                result.t = outside;
                result.flags = Hit;
                return result;
            }
            footprint = math.max(ray.bias / ray.worldScale + t * ray.angle, 0.0f);
            if (d - footprint < gap)
            {
                gap = d - footprint;
                closest = t;
            }
            outside = t;
            float advance = math.max(math.max(d * scale, ShellDistance(ray, t)), footprint);
            float next = t + advance;
            if (RayCannotMove(t, next))
            {
                result.t = t;
                result.flags = Hit;
                return result;
            }
            if (t >= end) return result;
            t = math.min(next, end);
        }
        result.flags = Exhausted;
        if (gap <= 0.0f)
        {
            result.t = closest;
            result.flags |= Hit;
        }
        return result;
    }

    [KernelCallable]
    public static float FieldAdvance(FieldRay ray, float d, float bound, bool shadow)
    {
        float advance = d * ray.relaxation;
        if (bound < 1e30f)
            advance = math.max(advance, math.min(bound, advance * 8.0f));
        float scale = math.clamp(ray.stepScale, 0.0f, 1.0f);
        if (scale < 1.0f) advance *= scale;
        return advance;
    }

    // The cone admits a probe, never a hit. Only a verified sign bracket
    // enables secant refinement. Keep the original sample order for blends,
    // displacement and primitives without an exact first-hit certificate.
    [KernelCallable]
    public static VisibilityRoot QueryVisibility(FieldRay ray, float entry, float exitT, float limit,
                                                  bool shadow, bool forceProxy)
    {
        VisibilityRoot result = new VisibilityRoot();
        if (exitT < entry) return result;
        if (ray.recipe < 2u) return ShellRoot(ray, entry, exitT);
        float worldEntry = entry * ray.worldScale;
        if (!shadow && worldEntry > limit) return result;
        if (!shadow && (forceProxy || (ray.angle > 0.0f &&
            worldEntry * ray.angle + ray.bias >= 2.0f * ray.radius * ray.worldScale)))
        {
            result.t = entry;
            result.flags = Hit | Proxy;
            result.steps = 1u;
            return result;
        }

        float end = math.min(exitT, limit / ray.worldScale);
        if (end < entry) return result;
        float t = entry;
        float epsilon = 5e-6f;
        int budget = math.clamp(32 + (int)(-(float)Math.Floor(-math.max(end - entry, 0.0f) * 160.0f)), 32, 2048);
        float lastProbe = -1e30f;
        float closestGap = 1e30f;
        float closest = t;
        bool converged = false;
        bool outside = !shadow;
        for (int i = 0; i < budget; ++i)
        {
            result.steps = (uint)(i + 1);
            float d = FieldDistance(ray, t, shadow, false);
            float cone = math.max(t, 0.0f) * math.max(ray.angle, 0.0f);
            if (!outside)
            {
                // A shadow must first leave its own contiguous surface.
                if (d > epsilon) outside = true;
                else
                {
                    t += math.max(-d, math.max(4.0f * epsilon, t));
                    if (t > end) return result;
                    continue;
                }
            }
            if (d <= epsilon || converged)
            {
                result.t = t;
                result.outsideT = t;
                result.flags = Hit;
                return result;
            }
            float gap = d - math.max(epsilon, cone * 0.25f);
            if (gap < closestGap) { closestGap = gap; closest = t; }
            float span = math.max(cone, 1e-3f);
            if (d <= math.max(epsilon, cone * 0.25f) && t - lastProbe >= span)
            {
                lastProbe = t;
                float lo = t;
                float loD = d;
                float hi = t;
                float hiD = d;
                if (t - span >= entry && t + span <= end)
                {
                    float before = FieldDistance(ray, t - span, shadow, true);
                    float after = FieldDistance(ray, t + span, shadow, true);
                    float offset = RecipeRootProbe(before, d, after, span);
                    if (offset > 0.0f && offset <= 2.0f * span)
                    {
                        hi = t + offset;
                        hiD = FieldDistance(ray, hi, shadow, true);
                    }
                }
                if (hiD > 0.0f)
                {
                    for (int scan = 1; scan <= 4; ++scan)
                    {
                        float probe = t + span * (0.5f * (float)scan);
                        if (probe > end) break;
                        hi = probe;
                        hiD = FieldDistance(ray, hi, shadow, true);
                        if (hiD <= 0.0f) break;
                        lo = hi;
                        loD = hiD;
                    }
                }
                if (hiD <= 0.0f)
                {
                    float mid = 0.5f * (lo + hi);
                    float midD = FieldDistance(ray, mid, shadow, true);
                    if (midD > 0.0f) { lo = mid; loD = midD; }
                    else { hi = mid; hiD = midD; }
                    result.t = RecipeBracketRoot(lo, hi, loD, hiD);
                    result.outsideT = lo;
                    result.flags = Hit;
                    return result;
                }
            }

            float bound = FieldClearance(ray, t, shadow);
            float next = t + FieldAdvance(ray, d, bound, shadow);
            if (RayCannotMove(t, next))
            {
                if (!shadow)
                {
                    result.flags = Exhausted | Stalled;
                    return result;
                }
                converged = true;
                continue;
            }
            t = next;
            if (t > end) return result;
        }
        result.flags = Exhausted;
        if (!shadow && ray.angle > 0.0f && closestGap <= 0.0f)
        {
            result.t = closest;
            result.outsideT = closest;
            result.flags |= Hit;
        }
        return result;
    }
}
