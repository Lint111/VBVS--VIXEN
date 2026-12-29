#ifndef VIXEN_FORWARD_SLABS_GLSL
#define VIXEN_FORWARD_SLABS_GLSL
// The same closed, forward ray interval serves camera and world bounds.
// A parallel axis admits the whole ray or none. Never divide by either
// sign of zero, including when the origin lies exactly on a face.
vec2 forwardSlabs(vec3 lower, vec3 upper, vec3 dir) {
    bvec3 parallel = equal(dir, vec3(0.0));
    vec3 safeDir = mix(dir, vec3(1.0), parallel);
    vec3 a = lower / safeDir;
    vec3 b = upper / safeDir;
    vec3 nearT = mix(min(a, b), vec3(0.0), parallel);
    const float limit = 3.402823e38;
    vec3 parallelEnd = mix(vec3(limit), vec3(-1.0), greaterThan(max(lower, -upper), vec3(0.0)));
    vec3 farT = mix(max(a, b), parallelEnd, parallel);
    return vec2(max(max(max(0.0, nearT.x), nearT.y), nearT.z),
                min(min(min(limit, farT.x), farT.y), farT.z));
}
#endif // VIXEN_FORWARD_SLABS_GLSL
