#ifndef VIXEN_RECIPE_CHANNELS_GLSL
#define VIXEN_RECIPE_CHANNELS_GLSL
#ifdef VIXEN_UBER_RECIPE_MATERIAL
// Set by the last successful procedural field evaluation (SdfRecipes.glsl). TraceWorld and the
// ray-query twin read them only after a certified hit, so both channels follow the winning
// surface sample. Declared with the existing channel-capable variant, not with the splice.
uint g_lastRecipeMaterialId = 0u;
float g_lastRecipeEmission = 0.0;
#endif
#endif
