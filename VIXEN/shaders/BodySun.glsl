#include "PartDirectory.glsl"
// The distant emitter's direction is shared with the projection. The
// spectrum already includes projected solid angle and distance attenuation.
Light bodySun() {
    uint h=brickHeader();
    Light l;
    l.kind=0u;
    l.range=-1.;
    for (uint c=0u;c<3u;c++) {
        l.direction_or_position[c]=occupancyGrid[h+12u+c];
        l.radiance[c]=occupancyGrid[h-23u+c];
    }
    return l;
}

// A promoted distant emitter replaces the authored direct source list.
// Otherwise keep the live lighting buffer, including point lights.
bool promotedSun() { return brickWord(brickHeader()-544u) != 0u; }
uint directEnd() { return promotedSun() ? 2u : RENDER_LIGHTS_CAPACITY; }
Light directLight(uint index) { return promotedSun() ? bodySun() : lights[index]; }
