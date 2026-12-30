#include <gtest/gtest.h>

#include "Nodes/InstanceBoundDerivation.h"
#include "Recipe/UberShaderSplice.h"

#include <glm/gtc/matrix_transform.hpp>

#include <bit>
#include <cmath>
#include <regex>
#include <string>

namespace {

using Vixen::RenderGraph::CollectRecipeBoundSpheres;
using Vixen::RenderGraph::DeriveInstanceBound;
using Vixen::RenderGraph::RecipeBoundSphere;
using Vixen::SVO::BodyInstanceGpu;
using Vixen::SVO::RecipeRegistry;
using Vixen::SVO::Recipe::SdfInstruction;
using Vixen::SVO::Recipe::SdfOpCode;

SdfInstruction Sphere(glm::vec3 c, float r) {
    SdfInstruction in{};
    in.opCode = static_cast<uint8_t>(SdfOpCode::Sphere);
    in.data[0] = c.x; in.data[1] = c.y; in.data[2] = c.z;
    in.data[3] = r;
    return in;
}

// Read the exact binary rows the march addresses, including derived shell entries.
std::unordered_map<uint32_t, RecipeBoundSphere> ShaderBoundSpheres(const RecipeRegistry& registry) {
    const auto compiled = Vixen::SVO::Recipe::CompileRecipes(registry);
    std::unordered_map<uint32_t, RecipeBoundSphere> spheres;
    size_t slot = 0;
    for (auto id : registry.Ids()) {
        const auto row = compiled.Metadata(slot++);
        spheres[id] = {glm::vec3(row.boundCenter[0], row.boundCenter[1], row.boundCenter[2]), row.boundRadius};
    }
    return spheres;
}

BodyInstanceGpu Procedural(uint32_t recipeId, const glm::mat4& localToWorld) {
    BodyInstanceGpu instance{};
    instance.material.providerKind = 1u;
    instance.material.recipeId = recipeId;
    Vixen::SVO::SetInstanceTransform(instance, localToWorld);
    return instance;
}

// The uploaded world sphere must contain the transformed shader sphere.
void ExpectEncloses(const Vixen::Codegen::Gpu::InstanceBound& bound, const RecipeBoundSphere& local,
                    const BodyInstanceGpu& instance, const char* what) {
    const auto& l2w = instance.transform.localToWorld;
    const glm::vec3 shaderCenter = Vixen::SVO::TransformPoint(l2w, local.center);
    const float shaderRadius = local.radius * Vixen::SVO::MaximumAxisScale(l2w);
    const float reach = glm::length(shaderCenter - glm::vec3(bound.centerX, bound.centerY, bound.centerZ)) +
                        shaderRadius;
    EXPECT_LE(reach, bound.radius * (1.0f + 1e-5f) + 1e-5f) << what;
}

}  // namespace

TEST(InstanceBoundDerivation, EnclosesTheMarchBoundSphereOfEveryRegisteredRecipe) {
    RecipeRegistry registry;
    RecipeRegistry::RecipeEntry entry{};
    entry.bytecode = {Sphere({5.0f, 5.0f, 5.0f}, 4.0f)};
    entry.boundCenter = glm::vec3(5.0f, 5.0f, 5.0f);
    entry.boundRadius = 9.0f;  // the look-dev recipes' authored bound
    ASSERT_EQ(registry.Register(100u, entry), RecipeRegistry::RegisterResult::Ok);
    entry.boundCenter = glm::vec3(-3.0f, 12.5f, 0.25f);
    entry.boundRadius = 2.5f;
    ASSERT_EQ(registry.Register(101u, entry), RecipeRegistry::RegisterResult::Ok);
    entry.boundCenter = glm::vec3(0.0f);
    entry.boundRadius = 0.0f;  // "engine default" left unresolved: the shader bakes radius 0
    ASSERT_EQ(registry.Register(7u, entry), RecipeRegistry::RegisterResult::Ok);

    const auto shader = ShaderBoundSpheres(registry);
    ASSERT_EQ(shader.size(), registry.Ids().size()) << "every registered recipe has a baked bound";
    const auto uploaded = CollectRecipeBoundSpheres(registry);

    const glm::mat4 transforms[] = {
        glm::mat4(1.0f),
        glm::translate(glm::mat4(1.0f), glm::vec3(12.0f, 0.0f, -36.0f)),
        glm::scale(glm::rotate(glm::translate(glm::mat4(1.0f), glm::vec3(-4.0f, 2.0f, 7.0f)),
                               0.7f, glm::normalize(glm::vec3(1.0f, 2.0f, -0.5f))),
                   glm::vec3(0.5f, 2.0f, 1.25f)),
    };
    for (const auto& [id, sphere] : shader) {
        for (const glm::mat4& transform : transforms) {
            const BodyInstanceGpu instance = Procedural(id, transform);
            const auto bound = DeriveInstanceBound(instance, uploaded);
            ExpectEncloses(bound, sphere, instance, ("recipe " + std::to_string(id)).c_str());
        }
    }
    // The unit-cube bound this replaces (centre 0.5, radius 0.866) missed the 9-unit sphere.
    const auto lookdev = DeriveInstanceBound(Procedural(100u, glm::mat4(1.0f)), uploaded);
    EXPECT_FLOAT_EQ(lookdev.radius, 9.0f);
    EXPECT_FLOAT_EQ(lookdev.centerX, 5.0f);
}

TEST(InstanceBoundDerivation, LegacyAndStoredBodiesCoverTheirTracedVolume) {
    const Vixen::RenderGraph::RecipeBoundSpheres none;
    const glm::mat4 transform = glm::scale(glm::translate(glm::mat4(1.0f), glm::vec3(3.0f, -1.0f, 8.0f)),
                                           glm::vec3(2.0f));
    // ShellRoot: radius params.x (+|params.y| when displaced) + 0.01 at the local origin.
    BodyInstanceGpu displaced = Procedural(1u, transform);
    std::vector<float> inputs;
    displaced.values = Vixen::SVO::AddRecipeValues(inputs, {1.5f, -0.4f, 0.0f});
    ExpectEncloses(DeriveInstanceBound(displaced, none, inputs), RecipeBoundSphere{glm::vec3(0.0f), 1.91f},
                   displaced, "legacy displaced sphere");

    // Stored ESVO: the octree [0,1]^3 grid spans [0,10]^3 instance-local units.
    BodyInstanceGpu stored{};
    Vixen::SVO::SetInstanceTransform(stored, transform);
    const auto bound = DeriveInstanceBound(stored, none);
    for (int corner = 0; corner < 8; ++corner) {
        const glm::vec3 local((corner & 1) ? 10.0f : 0.0f, (corner & 2) ? 10.0f : 0.0f,
                              (corner & 4) ? 10.0f : 0.0f);
        ExpectEncloses(bound, RecipeBoundSphere{local, 0.0f}, stored, "stored octree corner");
    }
}

TEST(InstanceBoundDerivation, OneFrameOfArgumentsMovesTheBoundAndRetainsPreviousBits) {
    auto inst = Procedural(8, glm::scale(glm::mat4(1.0f), glm::vec3(2, 3, 4)));
    std::vector<float> inputs;
    inst.values = Vixen::SVO::AddRecipeValues(inputs, {-0.f});
    using namespace Vixen::SVO;
    RecipeFrameState start{{2, 0, 0, 4, 1, std::bit_cast<float>(0xff801234u)}, {2, 0, 0}, 4};
    auto end = start;
    end.arguments[0] = end.center.x = 10;
    end.arguments[3] = end.radius = 8;
    end.arguments[5] = std::bit_cast<float>(0x80000000u);
    ASSERT_TRUE(AdvanceRecipeFrame(inst, inputs, 17, start, end, 0.5f, 0x1fu));
    EXPECT_FALSE(AdvanceRecipeFrame(inst, inputs, 17, start, end, 1.0f, 0x1fu));
    EXPECT_FALSE(AdvanceRecipeFrame(inst, inputs, 16, start, end, 1.0f, 0x1fu));
    EXPECT_EQ(inst.material.recipeFrame, 17u);
    EXPECT_EQ(std::bit_cast<uint32_t>(inputs[inst.previousValues.first]), 0x80000000u);
    EXPECT_EQ(std::bit_cast<uint32_t>(inputs[inst.values.first + 5]), 0xff801234u);
    const Vixen::RenderGraph::RecipeBoundSpheres recipes{{8u, {{0,0,0}, 35}}};
    auto bound = DeriveInstanceBound(inst, recipes);
    EXPECT_FLOAT_EQ(bound.centerX, 12);
    EXPECT_FLOAT_EQ(bound.radius, 24);
    ASSERT_TRUE(AdvanceRecipeFrame(inst, inputs, 18, start, end, 1.0f, 0x1fu));
    EXPECT_FLOAT_EQ(inputs[inst.previousValues.first], 6);
    EXPECT_EQ(std::bit_cast<uint32_t>(inputs[inst.values.first + 5]), 0x80000000u);
    EXPECT_FLOAT_EQ(DeriveInstanceBound(inst, recipes).centerX, 20);
    // No certificate for the interpolation between these shapes. Retain the range hull.
    end.radius = 0;
    ASSERT_TRUE(AdvanceRecipeFrame(inst, inputs, 19, start, end, 0.5f, 0x1fu));
    EXPECT_FLOAT_EQ(DeriveInstanceBound(inst, recipes).radius, 140);
}

TEST(InstanceBoundDerivation, CameraSplitsOnlyCertifiedFramesAndKeepsWorldParents) {
    using namespace Vixen::RenderGraph;
    RecipeRegistry registry;
    RecipeRegistry::RecipeEntry entry{};
    SdfInstruction join{};
    join.opCode = static_cast<uint8_t>(SdfOpCode::Union);
    entry.bytecode = {Sphere({-2,0,0}, 1), Sphere({2,0,0}, 1), join};
    entry.boundRadius = 4.f;
    for (uint32_t id : {2, 3})
        ASSERT_EQ(registry.Register(id, entry), RecipeRegistry::RegisterResult::Ok);
    auto compiled = Vixen::SVO::Recipe::CompileRecipes(registry);
    const auto spheres = CollectRecipeBoundSpheres(registry, compiled.fields);
    const auto frame = glm::scale(glm::translate(glm::mat4(1.f), {5,0,0}), glm::vec3(2.f));
    BodyInstanceGpu bodies[] = {Procedural(2, frame), Procedural(3, frame), Procedural(2, frame),
        Procedural(2, glm::scale(frame, {-1,1,1})), Procedural(2, glm::scale(frame, {1,2,1}))};
    bodies[2].material.recipeFrame = 1;
    RecipeLodBandTable shells;
    shells.slotByRecipe[3] = 1;
    std::vector<Vixen::Codegen::Gpu::InstanceBound> rows;
    ASSERT_EQ(BuildCameraBounds(bodies, spheres, shells, rows), 6);
    ASSERT_EQ(rows.size(), 11u);
    for (size_t i = 0; i < 5; ++i)
        ExpectEncloses(rows[i], spheres.at(bodies[i].material.recipeId), bodies[i], "world parent");
    EXPECT_NEAR(rows[5].centerX, 1.f, 1.e-5f);
    EXPECT_NEAR(rows[6].centerX, 9.f, 1.e-5f);
    for (int i = 5; i < 7; ++i) {
        EXPECT_GT(rows[i].halfX, 2.f);
        EXPECT_EQ(rows[i].parent, 0);
    }
    for (int i = 7; i < 11; ++i) {
        EXPECT_EQ(rows[i].parent, i-6);
        EXPECT_EQ(rows[i].halfX, 0.f);
        EXPECT_EQ(rows[i].radius, rows[i-6].radius);
    }
}

TEST(InstanceBoundDerivation, UnprovedUnionUsesParentUntilTheNextCertifiedEdit) {
    using namespace Vixen::RenderGraph;
    Vixen::SVO::Recipe::RecipeFieldCache cache;
    const BodyInstanceGpu bodies[]{Procedural(7, glm::mat4(1.f))};
    std::vector<Vixen::Codegen::Gpu::InstanceBound> rows;
    for (float x : {1024.f, 1025.f, 1024.f}) {
        RecipeRegistry registry;
        RecipeRegistry::RecipeEntry entry{};
        SdfInstruction join{};
        join.opCode = static_cast<uint8_t>(SdfOpCode::Union);
        entry.bytecode = {Sphere({}, 1), Sphere({x,0,0}, 1), join};
        entry.boundRadius = 1100;
        ASSERT_EQ(registry.Register(7, entry), RecipeRegistry::RegisterResult::Ok);
        cache = Vixen::SVO::Recipe::CompileRecipes(registry, false, cache).fields;
        const auto spheres = CollectRecipeBoundSpheres(registry, cache);
        const auto count = BuildCameraBounds(bodies, spheres, {}, rows);
        if (x == 1025) {
            ASSERT_EQ(count, 1);
            EXPECT_EQ(rows[1].halfX, 0.f);
            EXPECT_EQ(rows[1].radius, entry.boundRadius);
        } else {
            ASSERT_EQ(count, 2);
            EXPECT_GT(rows[2].halfX, 1.f);
        }
    }
}

TEST(InstanceBoundDerivation, ShadowRadiusCoversEverySelectableShellWithoutChangingCameraDepth) {
    using namespace Vixen::RenderGraph;
    RecipeBoundSpheres recipes{{7u, {{1, 0, 0}, 2}}, {8u, {{-5, 0, 0}, 1}},
                               {9u, {{1, 0, 0}, 3}}};
    RecipeLodBandTable bands;
    AppendRecipeLodBandRows(bands.rows, {});
    bands.slotByRecipe[7] = 1;
    bands.rows.insert(bands.rows.end(), {{1, kLodSelfRecipe}, {2, 8}, {3, 9}, {4, 9}});
    auto body = Procedural(7, glm::scale(glm::translate(glm::mat4(1.f), {3,4,5}), glm::vec3(2.f)));
    const auto radius = [&] {
        return ShadowRangeRadius(body, DeriveInstanceBound(body, recipes), recipes, bands);
    };
    EXPECT_FLOAT_EQ(DeriveInstanceBound(body, recipes).radius, 4.f);
    EXPECT_NEAR(radius(), 14.f, 1e-4f);
    recipes.erase(8);
    EXPECT_EQ(radius(), 0.f);  // a missing shell must force a visit
    body.material.recipeFrame = 4;
    body.material.recipeBoundRadius = 5.f;
    EXPECT_EQ(radius(), 10.f); // the same animation bound overrides each variant
    body.material.providerKind = 0;
    EXPECT_EQ(radius(), 0.f);
    body = Procedural(7, glm::scale(glm::mat4(1.f), {1, 2, 1}));
    EXPECT_EQ(radius(), 0.f);
}
