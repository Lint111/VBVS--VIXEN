using Undertow.Content.Core;
using Undertow.Content.Gaia;
using Undertow.Modding.Schema;
using Undertow.Sim.Systems;
using Unity.Mathematics;
using Vixen.Lighting;
using Yeroket.Util.KernelFramework;

namespace Vixen.Codegen.Gpu;

// These are the only value carriers the generated systems are allowed to read.
// The kernel supplies the hit-payload union, frame camera, lighting profile and
// relationship rows at their declared bindings.
public struct Color { public float3 value; }
public struct Normal { public float3 value; public Normal Sample(float2 uv) { return this; } }
public struct Position { public float3 value; public Position Sample(float2 uv) { return this; } }
public struct Roughness { public float value; }
public struct Emission { public float value; }
public struct ShadowVisibility { public uint bits; }
public struct Uv { public float2 value; }
public struct Camera { public float3 position; public float3 direction; }
public struct ShadedRadiance { public float3 value; }

// Render-only GPU facet. The source Light kind remains the CPU record; these
// declarations derive the compact std430 row and upload projection from it.
[GpuFacet(typeof(Light), AdditionalRows = 1, SourceOnlyFields = new[] { "spill_purpose" })]
public struct LightGpuFacet
{
    [GpuProjection("local", "M02", "M12", "M22", SelectorField = "kind", SelectorValue = 1u,
        AlternateX = "Tx", AlternateY = "Ty", AlternateZ = "Tz")]
    public float3 direction_or_position;
    [GpuFacetField("kind")] public uint kind;
    [GpuProjection("color", "X", "Y", "Z", ScalarField = "intensity")]
    public float3 radiance;
    [GpuFacetField("range")] public float range;
}

[KernelSystem("core:shade-unlit", Emit = KernelEmitTargets.Glsl)]
[Relaxed("visual-only built-in unlit shading parity")]
public static class ShadeUnlitSystem
{
    [Update]
    public static void Run(in Color color, in Emission emission,
                           ref ShadedRadiance radiance)
    {
        radiance.value[0] = color.value[0] * (1.0f + emission.value);
        radiance.value[1] = color.value[1] * (1.0f + emission.value);
        radiance.value[2] = color.value[2] * (1.0f + emission.value);
    }
}

[KernelSystem("core:shade-cel", Emit = KernelEmitTargets.Glsl)]
[Relaxed("visual-only built-in cel shading parity")]
public static class ShadeCelSystem
{
    [Update]
    public static void Run(in Color color, in Normal normal, in Position position,
                           in Camera camera, in CelProfile profile, in LightGpuFacet[] lights,
                           in ShadowVisibility shadow, in Uv uv,
                           ref ShadedRadiance radiance)
    {
        float red = math.max(color.value[0], 0.0f);
        float green = math.max(color.value[1], 0.0f);
        float blue = math.max(color.value[2], 0.0f);
        float maximum = math.max(red, math.max(green, blue));
        float minimum = math.min(red, math.min(green, blue));
        float delta = maximum - minimum;
        float hue = 0.0f;
        if (delta > 1e-6f)
        {
            if (maximum == red)
                hue = math.fmod((green - blue) / delta, 6.0f);
            else if (maximum == green)
                hue = (blue - red) / delta + 2.0f;
            else
                hue = (red - green) / delta + 4.0f;
            hue = hue / 6.0f;
        }
        float saturation = maximum <= 1e-6f ? 0.0f : delta / maximum;
        float shadowHue = hue + profile.shadow_hue_shift / 360.0f;
        shadowHue = shadowHue - (float)System.Math.Floor(shadowHue);
        float shadowR = math.clamp(math.abs(math.fmod(shadowHue * 6.0f, 6.0f) - 3.0f) - 1.0f, 0.0f, 1.0f);
        float shadowG = math.clamp(math.abs(math.fmod(shadowHue * 6.0f + 4.0f, 6.0f) - 3.0f) - 1.0f, 0.0f, 1.0f);
        float shadowB = math.clamp(math.abs(math.fmod(shadowHue * 6.0f + 2.0f, 6.0f) - 3.0f) - 1.0f, 0.0f, 1.0f);
        shadowR = maximum * math.lerp(1.0f, shadowR, saturation);
        shadowG = maximum * math.lerp(1.0f, shadowG, saturation);
        shadowB = maximum * math.lerp(1.0f, shadowB, saturation);

        float litHue = hue + (profile.lit_hue_shift - profile.shadow_hue_shift) / 360.0f;
        litHue = litHue - (float)System.Math.Floor(litHue);
        float litR = math.clamp(math.abs(math.fmod(litHue * 6.0f, 6.0f) - 3.0f) - 1.0f, 0.0f, 1.0f);
        float litG = math.clamp(math.abs(math.fmod(litHue * 6.0f + 4.0f, 6.0f) - 3.0f) - 1.0f, 0.0f, 1.0f);
        float litB = math.clamp(math.abs(math.fmod(litHue * 6.0f + 2.0f, 6.0f) - 3.0f) - 1.0f, 0.0f, 1.0f);
        litR = maximum * math.lerp(1.0f, litR, saturation);
        litG = maximum * math.lerp(1.0f, litG, saturation);
        litB = maximum * math.lerp(1.0f, litB, saturation);

        float dx = position.value[0] - camera.position[0];
        float dy = position.value[1] - camera.position[1];
        float dz = position.value[2] - camera.position[2];
        float cameraDistance = math.sqrt(dx * dx + dy * dy + dz * dz);
        uint bandCount = math.clamp((uint)profile.band_count, 2u, 5u);
        if (profile.band_falloff_end > profile.band_falloff_start && cameraDistance > profile.band_falloff_start)
        {
            float falloff = math.clamp((cameraDistance - profile.band_falloff_start) /
                math.max(profile.band_falloff_end - profile.band_falloff_start, 1e-4f), 0.0f, 1.0f);
            bandCount = math.clamp((uint)(float)System.Math.Floor(math.lerp((float)bandCount, 2.0f, falloff) + 0.5f), 2u, bandCount);
        }

        float resultR = 0.0f;
        float resultG = 0.0f;
        float resultB = 0.0f;
        for (int i = 0; i < lights.Length; ++i)
        {
            LightGpuFacet light = lights[i];
            float lightR = light.radiance[0];
            float lightG = light.radiance[1];
            float lightB = light.radiance[2];
            if (light.kind == 2)
            {
                resultR += shadowR * math.max(lightR, 0.0f);
                resultG += shadowG * math.max(lightG, 0.0f);
                resultB += shadowB * math.max(lightB, 0.0f);
                continue;
            }
            float lightX;
            float lightY;
            float lightZ;
            float distanceToLight = 0.0f;
            if (light.kind == 1)
            {
                lightX = light.direction_or_position[0] - position.value[0];
                lightY = light.direction_or_position[1] - position.value[1];
                lightZ = light.direction_or_position[2] - position.value[2];
                distanceToLight = math.sqrt(lightX * lightX + lightY * lightY + lightZ * lightZ);
                if (distanceToLight > 1e-6f)
                {
                    lightX /= distanceToLight;
                    lightY /= distanceToLight;
                    lightZ /= distanceToLight;
                }
                else { lightX = 0.0f; lightY = 0.0f; lightZ = 0.0f; }
            }
            else
            {
                lightX = light.direction_or_position[0];
                lightY = light.direction_or_position[1];
                lightZ = light.direction_or_position[2];
                float lightLength = math.sqrt(lightX * lightX + lightY * lightY + lightZ * lightZ);
                if (lightLength > 1e-6f)
                {
                    lightX /= lightLength;
                    lightY /= lightLength;
                    lightZ /= lightLength;
                }
            }
            float attenuation = LightFalloffCallables.LightRangeFade(light.kind, light.range, distanceToLight);
            float arriving = LightFalloffCallables.LightArrivingShare(light.kind, light.range, distanceToLight);
            lightR *= arriving;
            lightG *= arriving;
            lightB *= arriving;
            float ndotl = math.max(normal.value[0] * lightX + normal.value[1] * lightY + normal.value[2] * lightZ, 0.0f);
            if (ndotl <= 0.0f || attenuation <= 0.0f) continue;
            // Row zero is ambient; authored rows map to compact analytic bits.
            float shadowFactor = ((shadow.bits >> (uint)(i - 1)) & 1u) != 0u ? 1.0f : 0.0f;
            if (shadowFactor <= 0.0f) continue;

            Uv leftUv = uv;
            Uv rightUv = uv;
            Uv upUv = uv;
            Uv downUv = uv;
            leftUv.value[0] = math.max(leftUv.value[0] - 0.001f, 0.0f);
            rightUv.value[0] = math.min(rightUv.value[0] + 0.001f, 1.0f);
            upUv.value[1] = math.max(upUv.value[1] - 0.001f, 0.0f);
            downUv.value[1] = math.min(downUv.value[1] + 0.001f, 1.0f);
            Normal leftNormal = normal.Sample(leftUv.value);
            Normal rightNormal = normal.Sample(rightUv.value);
            Normal upNormal = normal.Sample(upUv.value);
            Normal downNormal = normal.Sample(downUv.value);
            Position leftPosition = position.Sample(leftUv.value);
            Position rightPosition = position.Sample(rightUv.value);
            Position upPosition = position.Sample(upUv.value);
            Position downPosition = position.Sample(downUv.value);
            float footprint = 0.0f;
            float leftDx = leftPosition.value[0] - position.value[0];
            float leftDy = leftPosition.value[1] - position.value[1];
            float leftDz = leftPosition.value[2] - position.value[2];
            float rightDx = rightPosition.value[0] - position.value[0];
            float rightDy = rightPosition.value[1] - position.value[1];
            float rightDz = rightPosition.value[2] - position.value[2];
            float upDx = upPosition.value[0] - position.value[0];
            float upDy = upPosition.value[1] - position.value[1];
            float upDz = upPosition.value[2] - position.value[2];
            float downDx = downPosition.value[0] - position.value[0];
            float downDy = downPosition.value[1] - position.value[1];
            float downDz = downPosition.value[2] - position.value[2];
            float leftLightX = lightX;
            float leftLightY = lightY;
            float leftLightZ = lightZ;
            float rightLightX = lightX;
            float rightLightY = lightY;
            float rightLightZ = lightZ;
            float upLightX = lightX;
            float upLightY = lightY;
            float upLightZ = lightZ;
            float downLightX = lightX;
            float downLightY = lightY;
            float downLightZ = lightZ;
            if (light.kind == 1)
            {
                leftLightX = light.direction_or_position[0] - leftPosition.value[0];
                leftLightY = light.direction_or_position[1] - leftPosition.value[1];
                leftLightZ = light.direction_or_position[2] - leftPosition.value[2];
                float leftDistance = math.sqrt(leftLightX * leftLightX + leftLightY * leftLightY + leftLightZ * leftLightZ);
                if (leftDistance > 1e-6f) { leftLightX /= leftDistance; leftLightY /= leftDistance; leftLightZ /= leftDistance; }
                rightLightX = light.direction_or_position[0] - rightPosition.value[0];
                rightLightY = light.direction_or_position[1] - rightPosition.value[1];
                rightLightZ = light.direction_or_position[2] - rightPosition.value[2];
                float rightDistance = math.sqrt(rightLightX * rightLightX + rightLightY * rightLightY + rightLightZ * rightLightZ);
                if (rightDistance > 1e-6f) { rightLightX /= rightDistance; rightLightY /= rightDistance; rightLightZ /= rightDistance; }
                upLightX = light.direction_or_position[0] - upPosition.value[0];
                upLightY = light.direction_or_position[1] - upPosition.value[1];
                upLightZ = light.direction_or_position[2] - upPosition.value[2];
                float upDistance = math.sqrt(upLightX * upLightX + upLightY * upLightY + upLightZ * upLightZ);
                if (upDistance > 1e-6f) { upLightX /= upDistance; upLightY /= upDistance; upLightZ /= upDistance; }
                downLightX = light.direction_or_position[0] - downPosition.value[0];
                downLightY = light.direction_or_position[1] - downPosition.value[1];
                downLightZ = light.direction_or_position[2] - downPosition.value[2];
                float downDistance = math.sqrt(downLightX * downLightX + downLightY * downLightY + downLightZ * downLightZ);
                if (downDistance > 1e-6f) { downLightX /= downDistance; downLightY /= downDistance; downLightZ /= downDistance; }
            }
            float leftNeighborNdotL = math.max(leftNormal.value[0] * leftLightX + leftNormal.value[1] * leftLightY + leftNormal.value[2] * leftLightZ, 0.0f);
            float rightNeighborNdotL = math.max(rightNormal.value[0] * rightLightX + rightNormal.value[1] * rightLightY + rightNormal.value[2] * rightLightZ, 0.0f);
            float upNeighborNdotL = math.max(upNormal.value[0] * upLightX + upNormal.value[1] * upLightY + upNormal.value[2] * upLightZ, 0.0f);
            float downNeighborNdotL = math.max(downNormal.value[0] * downLightX + downNormal.value[1] * downLightY + downNormal.value[2] * downLightZ, 0.0f);
            footprint = math.max(footprint, math.abs(leftNeighborNdotL - ndotl));
            footprint = math.max(footprint, math.abs(rightNeighborNdotL - ndotl));
            footprint = math.max(footprint, math.abs(upNeighborNdotL - ndotl));
            footprint = math.max(footprint, math.abs(downNeighborNdotL - ndotl));
            footprint = math.max(footprint, math.sqrt(leftDx * leftDx + leftDy * leftDy + leftDz * leftDz) * 0.01f);
            footprint = math.max(footprint, math.sqrt(rightDx * rightDx + rightDy * rightDy + rightDz * rightDz) * 0.01f);
            footprint = math.max(footprint, math.sqrt(upDx * upDx + upDy * upDy + upDz * upDz) * 0.01f);
            footprint = math.max(footprint, math.sqrt(downDx * downDx + downDy * downDy + downDz * downDz) * 0.01f);

            float luminosity = math.max(math.max(lightR, 0.0f) * 0.2126f + math.max(lightG, 0.0f) * 0.7152f + math.max(lightB, 0.0f) * 0.0722f, 0.0f);
            float peakRadiance = math.max(lightR, math.max(lightG, lightB));
            float celLightR = math.max(lightR, 0.0f) / math.max(peakRadiance, 1.0f);
            float celLightG = math.max(lightG, 0.0f) / math.max(peakRadiance, 1.0f);
            float celLightB = math.max(lightB, 0.0f) / math.max(peakRadiance, 1.0f);
            const float purposeScale = 1.0f;
            float spill = math.clamp(luminosity * purposeScale * profile.light_spill_scale * attenuation, 0.0f, 1.0f);
            float spilledNdotL = math.clamp(ndotl + spill * (1.0f - ndotl), 0.0f, 1.0f);
            float thresholdSpan = math.max(profile.lit_threshold - profile.shadow_threshold, 1e-4f);
            float ramp = math.clamp((spilledNdotL - profile.shadow_threshold) / thresholdSpan, 0.0f, 1.0f);
            float bandPosition = ramp * (float)(bandCount - 1u);
            float lowerBand = (float)System.Math.Floor(bandPosition);
            float withinBand = bandPosition - lowerBand;
            float softness = math.clamp(profile.ramp_softness, 0.0f, 0.5f);
            float footprintWidth = footprint * (float)(bandCount - 1u) / thresholdSpan;
            float transitionWidth = math.clamp(math.max(softness, footprintWidth), 0.0f, 0.5f);
            float transition = transitionWidth <= 0.0f ? (withinBand >= 0.5f ? 1.0f : 0.0f) : math.clamp((withinBand - (0.5f - transitionWidth * 0.5f)) / math.max(transitionWidth, 1e-4f), 0.0f, 1.0f);
            transition = transition * transition * (3.0f - 2.0f * transition);
            float band = math.clamp((lowerBand + transition) / (float)(bandCount - 1u), 0.0f, 1.0f);
            float litSideThreshold = math.lerp(profile.shadow_threshold, profile.lit_threshold, 0.3f);
            float hueTransition = footprint <= 0.0f ? (spilledNdotL >= litSideThreshold ? 1.0f : 0.0f) : math.clamp((spilledNdotL - (litSideThreshold - 0.5f * footprint)) / math.max(footprint, 1e-4f), 0.0f, 1.0f);
            hueTransition = hueTransition * hueTransition * (3.0f - 2.0f * hueTransition);
            float celValue = profile.dim_band_floor > 0.0f ? math.pow(profile.dim_band_floor, 1.0f - band) : band;
            resultR += math.lerp(shadowR, litR, hueTransition) * celLightR * celValue * shadowFactor * attenuation;
            resultG += math.lerp(shadowG, litG, hueTransition) * celLightG * celValue * shadowFactor * attenuation;
            resultB += math.lerp(shadowB, litB, hueTransition) * celLightB * celValue * shadowFactor * attenuation;
        }
        radiance.value[0] = resultR;
        radiance.value[1] = resultG;
        radiance.value[2] = resultB;
    }
}

[KernelSystem("core:shade-lambert-ggx", Emit = KernelEmitTargets.Glsl)]
[Relaxed("visual-only built-in Lambert plus GGX shading parity")]
public static class ShadeLambertGgxSystem
{
    [Update]
    public static void Run(in Camera camera, in Color color, in Normal normal,
                           in Roughness roughness, in Position position,
                           in LightGpuFacet[] lights, in ShadowVisibility shadow,
                           ref ShadedRadiance radiance)
    {
        float viewX = camera.position[0] - position.value[0];
        float viewY = camera.position[1] - position.value[1];
        float viewZ = camera.position[2] - position.value[2];
        float viewLength = math.sqrt(viewX * viewX + viewY * viewY + viewZ * viewZ);
        if (viewLength > 1e-6f) { viewX /= viewLength; viewY /= viewLength; viewZ /= viewLength; }
        float resultR = 0.0f;
        float resultG = 0.0f;
        float resultB = 0.0f;
        for (int i = 0; i < lights.Length; ++i)
        {
            LightGpuFacet light = lights[i];
            float lightR = light.radiance[0];
            float lightG = light.radiance[1];
            float lightB = light.radiance[2];
            if (light.kind == 2)
            {
                resultR += color.value[0] * math.max(lightR, 0.0f);
                resultG += color.value[1] * math.max(lightG, 0.0f);
                resultB += color.value[2] * math.max(lightB, 0.0f);
                continue;
            }
            float lightX;
            float lightY;
            float lightZ;
            float distanceToLight = 0.0f;
            if (light.kind == 1)
            {
                lightX = light.direction_or_position[0] - position.value[0];
                lightY = light.direction_or_position[1] - position.value[1];
                lightZ = light.direction_or_position[2] - position.value[2];
                distanceToLight = math.sqrt(lightX * lightX + lightY * lightY + lightZ * lightZ);
                if (distanceToLight > 1e-6f) { lightX /= distanceToLight; lightY /= distanceToLight; lightZ /= distanceToLight; }
                else { lightX = 0.0f; lightY = 0.0f; lightZ = 0.0f; }
            }
            else
            {
                lightX = light.direction_or_position[0];
                lightY = light.direction_or_position[1];
                lightZ = light.direction_or_position[2];
                float lightLength = math.sqrt(lightX * lightX + lightY * lightY + lightZ * lightZ);
                if (lightLength > 1e-6f) { lightX /= lightLength; lightY /= lightLength; lightZ /= lightLength; }
            }
            float attenuation = LightFalloffCallables.LightRangeFade(light.kind, light.range, distanceToLight);
            float arriving = LightFalloffCallables.LightArrivingShare(light.kind, light.range, distanceToLight);
            lightR *= arriving;
            lightG *= arriving;
            lightB *= arriving;
            float ndotl = math.max(normal.value[0] * lightX + normal.value[1] * lightY + normal.value[2] * lightZ, 0.0f);
            if (ndotl <= 0.0f || attenuation <= 0.0f) continue;
            // Row zero is ambient; authored rows map to compact analytic bits.
            float shadowFactor = ((shadow.bits >> (uint)(i - 1)) & 1u) != 0u ? 1.0f : 0.0f;
            if (shadowFactor <= 0.0f) continue;
            float halfwayX = viewX + lightX;
            float halfwayY = viewY + lightY;
            float halfwayZ = viewZ + lightZ;
            float halfwayLength = math.sqrt(halfwayX * halfwayX + halfwayY * halfwayY + halfwayZ * halfwayZ);
            if (halfwayLength > 1e-6f) { halfwayX /= halfwayLength; halfwayY /= halfwayLength; halfwayZ /= halfwayLength; }
            float ndotv = math.max(normal.value[0] * viewX + normal.value[1] * viewY + normal.value[2] * viewZ, 1e-4f);
            float ndoth = math.max(normal.value[0] * halfwayX + normal.value[1] * halfwayY + normal.value[2] * halfwayZ, 0.0f);
            float vdoth = math.max(viewX * halfwayX + viewY * halfwayY + viewZ * halfwayZ, 0.0f);
            float alpha = math.max(roughness.value * roughness.value, 1e-3f);
            float alpha2 = alpha * alpha;
            float denominator = ndoth * ndoth * (alpha2 - 1.0f) + 1.0f;
            float distribution = alpha2 / math.max(3.14159265358979323846f * denominator * denominator, 1e-8f);
            float lambdaV = ndotl * math.sqrt(ndotv * ndotv * (1.0f - alpha2) + alpha2);
            float lambdaL = ndotv * math.sqrt(ndotl * ndotl * (1.0f - alpha2) + alpha2);
            float geometry = 0.5f / math.max(lambdaV + lambdaL, 1e-8f);
            float fresnelM = math.clamp(1.0f - vdoth, 0.0f, 1.0f);
            float fresnelM2 = fresnelM * fresnelM;
            float fresnelM5 = fresnelM2 * fresnelM2 * fresnelM;
            float fresnel = 0.04f + (1.0f - 0.04f) * fresnelM5;
            float specularScale = distribution * geometry;
            float diffuseScale = (1.0f - fresnel) / 3.14159265358979323846f;
            float scale = ndotl * shadowFactor * attenuation;
            resultR += (diffuseScale * color.value[0] + fresnel * specularScale) * scale * lightR;
            resultG += (diffuseScale * color.value[1] + fresnel * specularScale) * scale * lightG;
            resultB += (diffuseScale * color.value[2] + fresnel * specularScale) * scale * lightB;
        }
        radiance.value[0] = resultR;
        radiance.value[1] = resultG;
        radiance.value[2] = resultB;
    }
}
