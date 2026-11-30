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
=======
// RecipeEditBindings.glsl - recipe tape, edit metadata and material id (R896)
// ============================================================================
// Declared statically (never printed by the runtime splice) so the merged SDI, the generated
// binding allocation and the C++ wire plan all see them. UberShaderSplice.h selects the variant
// by defining, at the top of the source:
//   VIXEN_UBER_RECIPE_TAPE      some recipe field reads its operands from the tape
//   VIXEN_UBER_RECIPE_MATERIAL  the recipe channel-output fields (MaterialId and Emission; implies TAPE)
//   VIXEN_UBER_RECIPE_EDIT      the active R864 edit set reads bounds/grid rows (implies TAPE)
// sdi-variants.json lists the same axes, so RecipeTapeBuffer is gated by TAPE and
// RecipeMetaBuffer by EDIT, and their providers (BodyOctreeSceneNode RECIPE_TAPE_BUFFER /
// RECIPE_META_BUFFER) wire by name through the SDI like every other scene buffer.
//
// Included before VIXEN_UBER_RECIPE_SPLICE_MARKER: the spliced recipe fields read these.
#ifndef VIXEN_RECIPE_EDIT_BINDINGS_GLSL
#define VIXEN_RECIPE_EDIT_BINDINGS_GLSL
#if (defined(VIXEN_UBER_RECIPE_MATERIAL) || defined(VIXEN_UBER_RECIPE_EDIT)) && !defined(VIXEN_UBER_RECIPE_TAPE)
#error VIXEN_UBER_RECIPE_MATERIAL and VIXEN_UBER_RECIPE_EDIT read the tape: define VIXEN_UBER_RECIPE_TAPE too
#endif
#ifdef VIXEN_UBER_RECIPE_TAPE
struct RecipeTapeInstruction { uint opCode; float data[32]; };
layout(std430, binding = VXB_RecipeTapeBuffer) readonly buffer RecipeTapeBuffer { RecipeTapeInstruction recipeTape[]; };
#endif
#ifdef VIXEN_UBER_RECIPE_EDIT
// One row per registered recipe (Ids() order), RecipeGpuTables.h RecipeMetaRowGpu, 48 bytes std430.
struct RecipeMetaRow { vec4 boundSphere; vec4 gridAabbMinCell; uvec4 words; };
layout(std430, binding = VXB_RecipeMetaBuffer) readonly buffer RecipeMetaBuffer { RecipeMetaRow recipeMeta[]; };
#endif
#ifdef VIXEN_UBER_RECIPE_MATERIAL
// Set by the last successful procedural field evaluation (SdfRecipes.glsl). TraceWorld and the
// ray-query twin read them only after a certified hit, so both channels follow the winning
// surface sample. Declared with the existing channel-capable variant, not with the splice.
uint g_lastRecipeMaterialId = 0u;
float g_lastRecipeEmission = 0.0;
#endif
#endif
