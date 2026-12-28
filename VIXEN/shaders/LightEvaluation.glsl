// Shared direction and range falloff for the schema-derived render Light.
#ifndef VIXEN_LIGHT_EVALUATION_GLSL
#define VIXEN_LIGHT_EVALUATION_GLSL

#include "Generated/RenderSystemTypes.glsl"
#include "Generated/LightFalloff.glsl"

vec3 lightDirectionAt(Light light, vec3 worldPos, out float distanceToLight) {
    if (light.kind == 1u) {
        vec3 toLight = light.direction_or_position - worldPos;
        distanceToLight = length(toLight);
        return distanceToLight > 1e-6 ? toLight / distanceToLight : vec3(0.0);
    }

    distanceToLight = 0.0;
    return normalize(light.direction_or_position);
}

// The light's strength where it arrives, and the fade from 0 to 1 of a light with a range. Both belong in every sum: a caller
// that takes light.radiance itself gives a star the same strength at every distance.
vec3 lightArriving(Light light, float distanceToLight, out float fade) {
    fade = LightRangeFade(light.kind, light.range, distanceToLight);
    return light.radiance * LightArrivingShare(light.kind, light.range, distanceToLight);
}

#endif
