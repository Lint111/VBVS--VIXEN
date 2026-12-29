// An index in the published Part list is also the tile address. There
// is no second spatial lookup or visibility-specific copy of the field.
const uint OCCLUDER=1u, BOUNCE=2u, CAMERA=3u;
const uint tileLimit=40960u, pathLimit=32768u;
const uint cameraWords=22u;
uint indirectRole(vec3 flux) {
    return max(flux.r,max(flux.g,flux.b))>=1./65536. ? BOUNCE : 0u;
}
bool retainTile(uint tick,uint last,uvec2 version,uvec2 current) {
    return tick-last<=4u && version==current;
}
uint channelWords(uint role) {
    // Distance provider, albedo, emission with tint, scattering, then
    // camera position, normal, depth, owner and shadow visibility.
    return role==CAMERA ? 22u : role==BOUNCE ? 13u : role==OCCLUDER ? 1u : 0u;
}
float historyMix(float old,float value,float age) {
    return old+(value-old)/(1.+min(age,15.));
}
