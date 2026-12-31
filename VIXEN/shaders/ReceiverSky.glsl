// Sky light along one direction is skySource() times skyGradient(up).
float skyGradient(float vertical) {
    return lightingConfig.skyMode == 1u ? 1. :
        max(0., 1. - lightingConfig.skyGradientSlope * (.5 - .5 * vertical));
}

vec3 skySource() {
    // The background may be much darker than the scene's declared fill.
    // Lift luminance to the declared ambient level. The rays that reach the
    // sky carry the entire source, including the neutral part.
    vec3 color=lightingConfig.skyColor;
    float fill=lights[0].kind==2u ? lights[0].radiance.r : 0.;
    return color+max(0.,fill-dot(color,vec3(.2126,.7152,.0722)));
}
