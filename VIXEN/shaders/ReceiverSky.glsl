// Normal transport mode shares the primary tick with the sky query.
// Diagnostic mode owns the entire word. A wrapped tick resets history.
const uint tickMask = 0x00ffffffu;
const uint skySampled = 0x80000000u;
const uint skyEscaped = 0x40000000u;

// Lambert integral of the linear sky gradient. A cosine-weighted draw
// has mean direction 2N/3. Use the same sky for missing support and rays.
float skyGradient(float vertical) {
    return lightingConfig.skyMode == 1u ? 1. :
        max(0., 1. - lightingConfig.skyGradientSlope * (.5 - .5 * vertical));
}
