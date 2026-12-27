#ifndef VIXEN_BODY_INSTANCE_RECORD_GLSL
#define VIXEN_BODY_INSTANCE_RECORD_GLSL
#include "Generated/BodyInstance.glsl"

vec3 bodyTint(BodyInstance instance) {
    return vec3(instance.color[0], instance.color[1], instance.color[2]);
}

// The producer has already evaluated this frame. Both traversal orders use
// the same local sphere that produced the world bound for binning.
void applyInstanceBound(BodyInstance instance, inout vec3 center, inout float radius) {
    if (instance.recipeFrame != 0u && instance.recipeBoundRadius > 0.0) {
        center = instance.recipeBoundCenter;
        radius = instance.recipeBoundRadius;
    }
}
#endif
