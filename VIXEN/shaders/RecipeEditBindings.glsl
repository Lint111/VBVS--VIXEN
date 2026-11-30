// ============================================================================
// RecipeEditBindings.glsl - material side-channel (R896)
// ============================================================================
// The material variant carries the generated material id only. R894 removed the GPU tape
// interpreter: the CPU/editor path may still lower a recipe tape, but production GPU recipes
// use literal operands emitted by UberShaderSplice.h.
//
// Included before VIXEN_UBER_RECIPE_SPLICE_MARKER: the spliced recipe fields carry material ids.
#ifndef VIXEN_RECIPE_EDIT_BINDINGS_GLSL
#define VIXEN_RECIPE_EDIT_BINDINGS_GLSL
#ifdef VIXEN_UBER_RECIPE_MATERIAL
// Set by the last successful procedural field evaluation (SdfRecipes.glsl). TraceWorld and the
// ray-query twin read it only after a certified hit, so the material id follows the winning
// surface sample.
uint g_lastRecipeMaterialId = 0u;
#endif
#endif
