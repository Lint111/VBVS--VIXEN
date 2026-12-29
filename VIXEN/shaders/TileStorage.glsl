#include "Generated/TilePolicy.glsl"
// One directory for all roles. The first 32 counters are read only in
// diagnostic boots. World bins refer to the same field as camera bins.
struct ActiveTile {
    uint request,role,last,leader;
    uvec2 version;
    uint hits,age;
    uint cameraSlot,compiled; // representative and role of the loaded program
    uint fields[cameraWords];
};
struct Path {
    vec3 p; uint tile;
    vec3 dir; uint seed;
    vec3 flux; float score;
    float pilot; float survival; uint prior; uint reached;
};
struct Irradiance {
    uvec4 flux;
    vec4 history;
};
// The finest hit target is a 4^3 lattice in a world Part. Boundaries
// and gradients are from the exact same published provider as tracePart.
#include "PartDirectory.glsl"
vec3 tileCoord(uint tile,vec3 p,out vec3 stepSize) {
    uint a=partAddress(tile);
    vec3 low=brickVector(a);
    stepSize=max((brickVector(a+4u)-low)*.25,vec3(1e-6));
    return (p-low)/stepSize-.5;
}
uint tileCell(uint tile,uvec3 cell) {
    return tile*64u+cell.x+4u*cell.y+16u*cell.z;
}
