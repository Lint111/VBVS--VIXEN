// VIXEN's legacy compute passes still share one descriptor for exposure/sky
// configuration and the derived render-system rows. The row types themselves
// come from generated schema facets; this block keeps their existing packed
// upload accessible to those passes during the shader migration.
#ifndef VIXEN_LIGHTING_SUPPORT_GLSL
#define VIXEN_LIGHTING_SUPPORT_GLSL

#include "Generated/LightingConfig.glsl"
#include "Generated/RenderSystemTypes.glsl"

#define VIXEN_DECLARE_LIGHTING_SUPPORT_BLOCK(bindingValue) \
layout(std430, binding = bindingValue) readonly buffer LightingConfigSSBO { \
    LightingConfig lightingConfig; \
    CelProfile celProfile; \
    uint _celToLightsPadding[2]; \
    Light lights[RENDER_LIGHTS_CAPACITY]; \
    float lightSpillPurpose[RENDER_LIGHTS_CAPACITY]; \
    Uv lightUv; \
}

#endif
