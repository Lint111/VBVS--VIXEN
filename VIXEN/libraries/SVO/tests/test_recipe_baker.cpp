/**
 * @file test_recipe_baker.cpp
 * @brief I3.3 — BakeRegistryToPool: memory-budgeted fail-loud bake.
 */
#include <gtest/gtest.h>
#include "Recipe/RecipeRegistry.h"
#include "Recipe/RecipeBaker.h"
#include "Recipe/SdfInstruction.h"
#include <glm/glm.hpp>

using namespace Vixen::SVO;
using Recipe::SdfInstruction;
using Recipe::SdfOpCode;

// ---------------------------------------------------------------------------
// Helpers
// ---------------------------------------------------------------------------
static SdfInstruction sphereInstr(glm::vec3 c, float r) {
    SdfInstruction in{};
    in.opCode  = (uint8_t)SdfOpCode::Sphere;
    in.data[0] = c.x; in.data[1] = c.y; in.data[2] = c.z; in.data[3] = r;
    return in;
}

static SdfInstruction materialRefInstr(uint32_t materialId) {
    SdfInstruction in{};
    in.opCode = static_cast<uint8_t>(SdfOpCode::MaterialRef);
    in.data[0] = static_cast<float>(materialId);
    return in;
}

static SdfInstruction attachInstr() {
    SdfInstruction in{};
    in.opCode = static_cast<uint8_t>(SdfOpCode::Attach);
    return in;
}

static SdfInstruction outputInstr(std::uint32_t channel = 0u) {
    SdfInstruction in{};
    in.opCode = static_cast<std::uint8_t>(SdfOpCode::Output);
    in.data[0] = static_cast<float>(channel);
    in.data[1] = 1.0f;
    return in;
}

static SdfInstruction pushParamInstr(float value) {
    SdfInstruction in{};
    in.opCode = static_cast<std::uint8_t>(SdfOpCode::PushParam);
    in.data[0] = value;
    return in;
}

static std::optional<float> SampleDensity(const SdfBodyOctree& body, const glm::vec3& gridPos) {
    const auto entity = body.world->getEntityByWorldSpace(gridPos);
    if (!body.world->exists(entity)) return std::nullopt;
    return body.world->getComponentValue<Vixen::GaiaVoxel::Density>(entity);
}

// ===========================================================================
// Tests
// ===========================================================================

TEST(RecipeBaker, BakesTwoRecipesToDistinctSlotsAndSamples) {
    RecipeRegistry reg;

    RecipeRegistry::RecipeEntry a{};
    a.bytecode = { sphereInstr(glm::vec3(0, 0, 0), 20.0f) };  // object-centered
    RecipeRegistry::RecipeEntry b{};
    b.bytecode = { sphereInstr(glm::vec3(0, 0, 0), 26.0f) };  // object-centered

    ASSERT_EQ(reg.Register(10u, a), RecipeRegistry::RegisterResult::Ok);
    ASSERT_EQ(reg.Register(11u, b), RecipeRegistry::RegisterResult::Ok);

    RecipeBakeConfig cfg{};  // defaults: center=(32,32,32), n=64, band=2.5, depth=3, unbounded
    RecipeBakeResult r = BakeRegistryToPool(reg, cfg);

    ASSERT_TRUE(r.ok) << r.err;
    EXPECT_EQ(r.pool.count, 2u);
    EXPECT_EQ(r.pool.configs.size(), 2u);

    // Slots are stamped in ascending id order: id 10 → slot 0, id 11 → slot 1.
    EXPECT_EQ(reg.Get(10u)->octreeSlot, 0u);
    EXPECT_EQ(reg.Get(11u)->octreeSlot, 1u);

    // Owned storage keeps the octrees alive.
    EXPECT_EQ(r.owned.size(), 2u);
}

// The evaluators take one program without calls. A call that is still in the recipe is an error of the caller.
TEST(RecipeBaker, ARecipeWhoseCallsAreNotWrittenOutIsRefused) {
    RecipeRegistry reg;
    RecipeRegistry::RecipeEntry callee{}, caller{};
    callee.bytecode = {sphereInstr(glm::vec3(0.0f), 2.0f)};
    SdfInstruction invoke{};
    invoke.opCode = static_cast<uint8_t>(SdfOpCode::InvokeRecipe);
    invoke.data[0] = 10.0f;
    caller.bytecode = {invoke};
    ASSERT_EQ(reg.Register(10u, callee), RecipeRegistry::RegisterResult::Ok);
    ASSERT_EQ(reg.Register(11u, caller), RecipeRegistry::RegisterResult::Ok);

    RecipeBakeConfig cfg{};
    cfg.defaultResolution = 16u;
    const RecipeBakeResult result = BakeRegistryToPool(reg, cfg);

    EXPECT_FALSE(result.ok);
    EXPECT_NE(result.err.find("recipe 11 still calls another recipe"), std::string::npos) << result.err;
}

TEST(RecipeBaker, FailsLoudOverBudget) {
    RecipeRegistry reg;

    RecipeRegistry::RecipeEntry a{};
    a.bytecode = { sphereInstr(glm::vec3(0, 0, 0), 26.0f) };  // object-centered
    ASSERT_EQ(reg.Register(1u, a), RecipeRegistry::RegisterResult::Ok);

    RecipeBakeConfig cfg{};
    cfg.byteBudget = 1024;  // absurdly small — any real octree exceeds this

    RecipeBakeResult r = BakeRegistryToPool(reg, cfg);
    EXPECT_FALSE(r.ok);
    EXPECT_NE(r.err.find("over budget"), std::string::npos) << "err was: " << r.err;
}

TEST(RecipeBaker, UnboundedBudgetAlwaysPasses) {
    RecipeRegistry reg;

    RecipeRegistry::RecipeEntry a{};
    a.bytecode = { sphereInstr(glm::vec3(0, 0, 0), 26.0f) };  // object-centered
    ASSERT_EQ(reg.Register(5u, a), RecipeRegistry::RegisterResult::Ok);

    RecipeBakeConfig cfg{};
    cfg.byteBudget = 0;  // 0 = unbounded

    RecipeBakeResult r = BakeRegistryToPool(reg, cfg);
    EXPECT_TRUE(r.ok) << r.err;
}

TEST(RecipeBaker, GenericRegistryBakeUsesEntryParameterSnapshot) {
    auto parameterizedSphere = [] {
        SdfInstruction sphere = sphereInstr(glm::vec3(0.0f), 0.0f);
        SdfInstruction read{};
        read.opCode = static_cast<uint8_t>(SdfOpCode::ReadParam);
        read.paramMask = 1u;
        read.data[0] = 0.0f;
        SdfInstruction subtract{};
        subtract.opCode = static_cast<uint8_t>(SdfOpCode::MathSub);
        return std::vector<SdfInstruction>{sphere, read, subtract};
    };

    RecipeRegistry smallRegistry;
    RecipeRegistry::RecipeEntry smallEntry{};
    smallEntry.bytecode = parameterizedSphere();
    smallEntry.parameterValues = {0.5f};
    ASSERT_EQ(smallRegistry.Register(1u, smallEntry), RecipeRegistry::RegisterResult::Ok);

    RecipeRegistry largeRegistry;
    RecipeRegistry::RecipeEntry large{};
    large.bytecode = parameterizedSphere();
    large.parameterValues = {1.5f};
    ASSERT_EQ(largeRegistry.Register(1u, large), RecipeRegistry::RegisterResult::Ok);

    RecipeBakeConfig cfg{};
    cfg.center = glm::vec3(8.0f);
    cfg.defaultResolution = 16u;
    RecipeBakeResult smallBake = BakeRegistryToPool(smallRegistry, cfg);
    RecipeBakeResult largeBake = BakeRegistryToPool(largeRegistry, cfg);
    ASSERT_TRUE(smallBake.ok) << smallBake.err;
    ASSERT_TRUE(largeBake.ok) << largeBake.err;
    ASSERT_EQ(smallBake.owned.size(), 1u);
    ASSERT_EQ(largeBake.owned.size(), 1u);

    const auto outside = SampleDensity(smallBake.owned[0], glm::vec3(9.0f, 8.0f, 8.0f));
    const auto inside = SampleDensity(largeBake.owned[0], glm::vec3(9.0f, 8.0f, 8.0f));
    ASSERT_TRUE(outside.has_value());
    ASSERT_TRUE(inside.has_value());
    EXPECT_GT(*outside, 0.0f);
    EXPECT_LT(*inside, 0.0f);
}

TEST(RecipeBaker, MaterialRefAttachStoresCategoricalSurfaceSamples) {
    RecipeRegistry reg;
    RecipeRegistry::RecipeEntry entry{};
    entry.bytecode = {
        sphereInstr(glm::vec3(0.0f), 4.0f),
        materialRefInstr(5u),
        attachInstr(),
    };
    ASSERT_EQ(reg.Register(1u, entry), RecipeRegistry::RegisterResult::Ok);

    RecipeBakeConfig cfg{};
    cfg.center = glm::vec3(8.0f);
    cfg.defaultResolution = 16u;
    cfg.defaultMaterialId = kMaterialRefNone;
    const RecipeBakeResult result = BakeRegistryToPool(reg, cfg);
    ASSERT_TRUE(result.ok) << result.err;
    ASSERT_EQ(result.owned.size(), 1u);

    const auto& output = result.owned.front().recipeOutputSet;
    ASSERT_GT(output.resolution, 0);
    const Recipe::RecipeOutputDescriptor* distance = nullptr;
    const Recipe::RecipeOutputDescriptor* material = nullptr;
    for (const auto& descriptor : output.outputs) {
        if (descriptor.channel == static_cast<uint32_t>(SEM_SDF)) distance = &descriptor;
        if (descriptor.channel == static_cast<uint32_t>(SEM_MATERIAL_ID)) material = &descriptor;
    }
    ASSERT_NE(distance, nullptr) << "material-bearing bake must retain its distance output";
    ASSERT_NE(material, nullptr) << "MaterialId sidecar must be requested for MaterialRef/Attach";
    EXPECT_TRUE(material->materialSidecar);
    EXPECT_TRUE(ChannelIsCategorical(SEM_MATERIAL_ID));

    uint64_t surfaceSamples = 0u;
    uint64_t materialFive = 0u;
    for (int z = 0; z < output.resolution; ++z) {
        for (int y = 0; y < output.resolution; ++y) {
            for (int x = 0; x < output.resolution; ++x) {
                const float* values = output.sample({x, y, z});
                if (values == nullptr || std::abs(values[distance->valueOffset]) > 0.5f) continue;
                ++surfaceSamples;
                if (values[material->valueOffset] == 5.0f) ++materialFive;
            }
        }
    }
    EXPECT_GT(surfaceSamples, 0u);
    EXPECT_EQ(materialFive, surfaceSamples)
        << "every stored surface sample must carry the authored material reference";

    const SerializedOctree serialized = SerializeSdf(result.owned.front());
    EXPECT_GT(serialized.channelCount, static_cast<uint32_t>(kStoredChannelSpecs.size()));
    bool sawMaterialFive = false;
    for (uint32_t brick = 0; brick < serialized.brickCount && !sawMaterialFive; ++brick) {
        for (uint32_t voxel = 0; voxel < SerializedOctree::kVoxelsPerBrick; ++voxel) {
            if (serialized.bricks[static_cast<size_t>(brick) * SerializedOctree::kVoxelsPerBrick + voxel] == 0u)
                continue;
            if (serialized.readPoolVoxel(SEM_MATERIAL_ID, brick, voxel, 0u) == 5.0f) {
                sawMaterialFive = true;
                break;
            }
        }
    }
    EXPECT_TRUE(sawMaterialFive) << "serialized stored material channel must contain the layer id";
}

TEST(RecipeBaker, DefaultMaterialStoresCategoricalSurfaceSamplesWithoutLayerSuffix) {
    RecipeRegistry reg;
    RecipeRegistry::RecipeEntry entry{};
    entry.bytecode = {sphereInstr(glm::vec3(0.0f), 4.0f)};
    entry.defaultMaterialId = 8u;
    ASSERT_EQ(reg.Register(1u, entry), RecipeRegistry::RegisterResult::Ok);

    RecipeBakeConfig cfg{};
    cfg.center = glm::vec3(8.0f);
    cfg.defaultResolution = 16u;
    const RecipeBakeResult result = BakeRegistryToPool(reg, cfg);
    ASSERT_TRUE(result.ok) << result.err;
    ASSERT_EQ(result.owned.size(), 1u);

    const auto& output = result.owned.front().recipeOutputSet;
    const Recipe::RecipeOutputDescriptor* distance = nullptr;
    const Recipe::RecipeOutputDescriptor* material = nullptr;
    for (const auto& descriptor : output.outputs) {
        if (descriptor.channel == static_cast<uint32_t>(SEM_SDF)) distance = &descriptor;
        if (descriptor.channel == static_cast<uint32_t>(SEM_MATERIAL_ID)) material = &descriptor;
    }
    ASSERT_NE(distance, nullptr);
    ASSERT_NE(material, nullptr) << "default-only material output must retain the categorical sidecar";
    uint64_t surfaceSamples = 0u;
    uint64_t materialEight = 0u;
    for (int z = 0; z < output.resolution; ++z) {
        for (int y = 0; y < output.resolution; ++y) {
            for (int x = 0; x < output.resolution; ++x) {
                const float* values = output.sample({x, y, z});
                if (values == nullptr || std::abs(values[distance->valueOffset]) > 0.5f) continue;
                ++surfaceSamples;
                if (values[material->valueOffset] == 8.0f) ++materialEight;
            }
        }
    }
    EXPECT_GT(surfaceSamples, 0u);
    EXPECT_EQ(materialEight, surfaceSamples);
}

TEST(RecipeBaker, ExplicitMaterialOutputSlotStaysInOrdinaryOutputStack) {
    RecipeRegistry reg;
    RecipeRegistry::RecipeEntry entry{};
    entry.bytecode = {
        sphereInstr(glm::vec3(0.0f), 4.0f),
        outputInstr(),
        pushParamInstr(5.0f),
        outputInstr(RecipeOutputInstructionChannelFor(SEM_MATERIAL_ID)),
    };
    ASSERT_EQ(reg.Register(1u, entry), RecipeRegistry::RegisterResult::Ok);

    RecipeBakeConfig cfg{};
    cfg.center = glm::vec3(8.0f);
    cfg.defaultResolution = 16u;
    const RecipeBakeResult result = BakeRegistryToPool(reg, cfg);
    ASSERT_TRUE(result.ok) << result.err;
    ASSERT_EQ(result.owned.size(), 1u);

    const auto& output = result.owned.front().recipeOutputSet;
    const Recipe::RecipeOutputDescriptor* material = nullptr;
    for (const auto& descriptor : output.outputs)
        if (descriptor.channel == RecipeOutputInstructionChannelFor(SEM_MATERIAL_ID)) material = &descriptor;
    ASSERT_NE(material, nullptr) << "explicit MaterialId output slot must survive stored baking";
    EXPECT_FALSE(material->materialSidecar);
    EXPECT_EQ(FindRecipeOutputChannelForDescriptor(material->channel, material->materialSidecar)->semantic, SEM_MATERIAL_ID);
    for (const auto& descriptor : output.outputs)
        EXPECT_NE(descriptor.channel, RecipeMaterialSidecarChannelFor(SEM_MATERIAL_ID))
            << "ordinary output slot must not synthesize a material sidecar";
}

TEST(RecipeRegistry, ReplaceValidatesAndPublishesProgramAtomically) {
    RecipeRegistry registry;
    RecipeRegistry::RecipeEntry original{};
    original.bytecode = {sphereInstr(glm::vec3(0.0f), 1.0f)};
    ASSERT_EQ(registry.Register(7u, original), RecipeRegistry::RegisterResult::Ok);
    const auto generation = registry.GetGeneration();

    RecipeRegistry::RecipeEntry replacement{};
    replacement.bytecode = {sphereInstr(glm::vec3(1.0f, 0.0f, 0.0f), 2.0f)};
    ASSERT_EQ(registry.Replace(7u, replacement), RecipeRegistry::RegisterResult::Ok);
    ASSERT_EQ(registry.GetGeneration(), generation + 1u);
    ASSERT_NE(registry.Get(7u), nullptr);
    ASSERT_EQ(registry.Get(7u)->bytecode.size(), 1u);
    EXPECT_FLOAT_EQ(registry.Get(7u)->bytecode[0].data[0], 1.0f);
    EXPECT_FLOAT_EQ(registry.Get(7u)->bytecode[0].data[3], 2.0f);

    RecipeRegistry::RecipeEntry invalid{};
    EXPECT_EQ(registry.Replace(7u, invalid), RecipeRegistry::RegisterResult::EmptyProgram);
    EXPECT_FLOAT_EQ(registry.Get(7u)->bytecode[0].data[3], 2.0f)
        << "failed replacement must leave the accepted recipe unchanged";
    EXPECT_EQ(registry.Replace(8u, replacement), RecipeRegistry::RegisterResult::MissingId);
}

// ---------------------------------------------------------------------------
// Lazy-Procedural-Delta-Baseline Inc0 M1 Task 1/3a — BakeRegistryToPool must
// bake mips (ConcatenateSdfWithMips, not the plain ConcatenateSdf sibling).
// ---------------------------------------------------------------------------
TEST(RecipeBaker, BakesMipPoolWithMonotonicBases) {
    RecipeRegistry reg;

    RecipeRegistry::RecipeEntry a{};
    a.bytecode = { sphereInstr(glm::vec3(0, 0, 0), 20.0f) };  // object-centered
    RecipeRegistry::RecipeEntry b{};
    b.bytecode = { sphereInstr(glm::vec3(0, 0, 0), 26.0f) };  // object-centered

    ASSERT_EQ(reg.Register(10u, a), RecipeRegistry::RegisterResult::Ok);
    ASSERT_EQ(reg.Register(11u, b), RecipeRegistry::RegisterResult::Ok);

    RecipeBakeConfig cfg{};  // defaults: center=(32,32,32), n=64, band=2.5, depth=3, unbounded
    RecipeBakeResult r = BakeRegistryToPool(reg, cfg);

    ASSERT_TRUE(r.ok) << r.err;
    ASSERT_EQ(r.pool.count, 2u);
    ASSERT_EQ(r.pool.configs.size(), 2u);
    ASSERT_EQ(r.pool.nodeCounts.size(), 2u);

    EXPECT_GT(r.pool.mipPool.size(), 0u)
        << "BakeRegistryToPool must bake+attach mips (ConcatenateSdfWithMips), not ConcatenateSdf";

    // Per-octree mipPoolBase stride is nodeCount*channelCount, matching
    // ConcatenateSdfWithMips's own bookkeeping (MipBake.h:373).
    EXPECT_EQ(mipPoolBaseOf(r.pool.configs[0]), 0u);
    const uint32_t expectedBase1 =
        r.pool.nodeCounts[0] * r.pool.configs[0].channelCount;
    EXPECT_EQ(mipPoolBaseOf(r.pool.configs[1]), expectedBase1);
    EXPECT_GT(r.pool.configs[1].channelCount, 0u)
        << "Stored-SDF octrees must carry live channels for mip filtering to apply";
    EXPECT_GT(expectedBase1, 0u) << "octree 0's mip stride should be non-zero (non-trivial node count)";
}

// ---------------------------------------------------------------------------
// Lazy-Procedural-Delta-Baseline Inc0 M1 Task 1/3a — the byte-budget check
// must count mipPool bytes: a budget sized to pass without mips must now fail
// once mips are baked in.
// ---------------------------------------------------------------------------
TEST(RecipeBaker, BudgetCheckCountsMipPoolBytes) {
    RecipeRegistry reg;

    RecipeRegistry::RecipeEntry a{};
    a.bytecode = { sphereInstr(glm::vec3(0, 0, 0), 26.0f) };  // object-centered
    ASSERT_EQ(reg.Register(1u, a), RecipeRegistry::RegisterResult::Ok);

    // First, bake unbounded to learn the actual non-mip byte total so we can
    // size a budget that would have passed under the old (pre-mip) accounting.
    RecipeBakeConfig probeCfg{};
    RecipeBakeResult probe = BakeRegistryToPool(reg, probeCfg);
    ASSERT_TRUE(probe.ok) << probe.err;
    ASSERT_GT(probe.pool.mipPool.size(), 0u);

    const uint64_t nonMipBytes =
        static_cast<uint64_t>(probe.pool.nodes.size()) +
        static_cast<uint64_t>(probe.pool.bricks.size()) +
        static_cast<uint64_t>(probe.pool.channelPool.size());
    const uint64_t mipBytes = static_cast<uint64_t>(probe.pool.mipPool.size());

    // Budget sits strictly between "nodes+bricks+channelPool" and the true
    // total (which also includes mipPool) — passes under the old accounting,
    // must fail under the new one.
    RecipeBakeConfig cfg{};
    cfg.byteBudget = nonMipBytes + (mipBytes / 2);

    RecipeBakeResult r = BakeRegistryToPool(reg, cfg);
    EXPECT_FALSE(r.ok) << "Budget check must count mipPool bytes, not just nodes+bricks+channelPool";
    EXPECT_NE(r.err.find("over budget"), std::string::npos) << "err was: " << r.err;
}
