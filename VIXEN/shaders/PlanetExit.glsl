#ifndef VIXEN_PLANET_EXIT
#define VIXEN_PLANET_EXIT
// A convex radial distance has a non-decreasing directional derivative.
// The displaced sphere's sine product can decrease at most slope*speed.
// Reject only after the near sample clears both the hit tolerance and
// a float rounding guard. Use the original march for all uncertain rays.
bool escapesPlanet(float value,float threshold,float radius,float slope,float speed,float radialDot) {
    return value>threshold+0.000008f*max(1.0f,radius) &&
           radialDot>radius*speed*(slope+0.000008f);
}
#endif
