// Shared direction and range falloff for the schema-derived render Light.
#ifndef VIXEN_LIGHT_EVALUATION_GLSL
#define VIXEN_LIGHT_EVALUATION_GLSL

#include "Generated/RenderSystemTypes.glsl"

vec3 lightDirectionAt(Light light, vec3 worldPos, out float distanceToLight) {
    if (light.kind == 1u) {
        vec3 toLight = vec3(float(light.local.Tx), float(light.local.Ty), float(light.local.Tz)) - worldPos;
        distanceToLight = length(toLight);
        return distanceToLight > 1e-6 ? toLight / distanceToLight : vec3(0.0);
    }

    distanceToLight = 0.0;
    return normalize(vec3(float(light.local.M02), float(light.local.M12), float(light.local.M22)));
}

float lightRangeAttenuation(Light light, float distanceToLight) {
    if (light.kind != 1u) return 1.0;
    if (light.range <= 0.0 || distanceToLight >= light.range) return 0.0;
    float fade = 1.0 - distanceToLight / light.range;
    return fade * fade;
}

vec3 lightRadiance(Light light) {
    return vec3(light.color.X, light.color.Y, light.color.Z) * light.intensity;
}

#endif
