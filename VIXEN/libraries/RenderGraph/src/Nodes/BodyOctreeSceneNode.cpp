#include "error/VulkanError.h"

#include "Nodes/BodyOctreeSceneNode.h"
#include "Nodes/RecipePipelines.h"
#include "Nodes/LightNodeCache.h"
#include "Nodes/Common/ResolveDeviceBudgets.h"
#include "Generated/RenderSystems.g.h"
#include "Nodes/PartDirectory.h"
#include "Memory/DeviceBudgetManager.h"
#include "Nodes/NodeSummary.h"
#include "Nodes/Delta.h"
#include "Nodes/SignedPalette.h"
#include "Nodes/PredictObserver.h"
#include "Settings/RenderSettings.h"
#include "Core/NodeRegistration.h"  // M3: VIXEN_REGISTER_NODE self-registration
#include "Core/RenderGraph.h"
#include "Core/NodeLogging.h"
#include "Data/Nodes/FrameSyncNodeConfig.h"
#include "VulkanDevice.h"
#include "NodeHelpers/MappedStorage.h"
#include "ConfiguredOptionalPath.h"
#include "Memory/BatchedUploader.h"  // Inc1 M2: ResourceManagement::InvalidUploadHandle
#include "MipBake.h"  // Lazy-Procedural-Delta-Baseline Inc0 M1: ConcatenateSdfWithMips
#include "EmitterPower.h"  // R502.2: EmitterRootPowers
#include "RecipeEmitterTable.h"
#include "Recipe/UberShaderSplice.h"
#include "Nodes/InstanceBoundDerivation.h"
#include "Nodes/RecipeLodBandTable.h"
#include "Recipe/RecipeBaker.h" // runtime recipe edits bake on the shared RunAsync producer
#include "ResidencyDefault.h"  // Lazy-Procedural-Delta-Baseline Inc0 M2: DeriveResidencyDefault
#include "EnvironmentFlags.h"

#include <algorithm>
#include <bit>
#include <chrono>
#include <cctype>    // std::isspace for VIXEN_RT_LIGHTING parsing
#include <cstdio>    // std::snprintf (BrickDataHash log line)
#include <cstdlib>   // std::getenv
#include <cstring>
#include <cmath>
#include <iostream>  // FIX 5: std::cout -- BrickDataHash bypasses the disabled per-node logger
#include <stdexcept>
#include <string>
#include <utility>   // std::pair / std::move (OOC R1 retire ledger)
#include <vector>

#include <glm/gtc/matrix_transform.hpp>  // W-RTQUERY Slice A: glm::translate/glm::scale for TLAS instance transforms

#include "Generated/EmitterTotals.g.h"
#include "Generated/RecipeEmitterEntry.g.h"
#include "Generated/SparseEmitterEntry.g.h"
#include "Generated/InstanceBound.g.h"
#include "SdfRecipes.h"

// R502.2: the CPU emitter records in RecipeEmitterTable.h (SVO has no RenderGraph dependency)
// must stay byte-identical to the generated GPU records.
static_assert(sizeof(Vixen::SVO::RecipeEmitterEntry) == sizeof(Vixen::Gpu::RecipeEmitterEntry));
static_assert(offsetof(Vixen::SVO::RecipeEmitterEntry, instIdx) == offsetof(Vixen::Gpu::RecipeEmitterEntry, instIdx));
static_assert(offsetof(Vixen::SVO::RecipeEmitterEntry, phi) == offsetof(Vixen::Gpu::RecipeEmitterEntry, phi));
static_assert(offsetof(Vixen::SVO::RecipeEmitterEntry, cdf) == offsetof(Vixen::Gpu::RecipeEmitterEntry, cdf));
static_assert(offsetof(Vixen::SVO::RecipeEmitterEntry, flags) == offsetof(Vixen::Gpu::RecipeEmitterEntry, flags));
static_assert(offsetof(Vixen::SVO::RecipeEmitterEntry, cellOffset) == offsetof(Vixen::Gpu::RecipeEmitterEntry, cellOffset));
static_assert(offsetof(Vixen::SVO::RecipeEmitterEntry, cellCount) == offsetof(Vixen::Gpu::RecipeEmitterEntry, cellCount));
static_assert(offsetof(Vixen::SVO::RecipeEmitterEntry, gridDim) == offsetof(Vixen::Gpu::RecipeEmitterEntry, gridDim));
static_assert(offsetof(Vixen::SVO::RecipeEmitterEntry, cellSize) == offsetof(Vixen::Gpu::RecipeEmitterEntry, cellSize));
static_assert(offsetof(Vixen::SVO::RecipeEmitterEntry, gridAabbMin) == offsetof(Vixen::Gpu::RecipeEmitterEntry, gridAabbMinX));
static_assert(offsetof(Vixen::SVO::RecipeEmitterEntry, areaInst) == offsetof(Vixen::Gpu::RecipeEmitterEntry, areaInst));
static_assert(sizeof(Vixen::SVO::SparseEmitterEntry) == sizeof(Vixen::Gpu::SparseEmitterEntry));
static_assert(offsetof(Vixen::SVO::SparseEmitterEntry, octreeIdx) == offsetof(Vixen::Gpu::SparseEmitterEntry, octreeIdx));
static_assert(offsetof(Vixen::SVO::SparseEmitterEntry, phi) == offsetof(Vixen::Gpu::SparseEmitterEntry, phi));
static_assert(offsetof(Vixen::SVO::SparseEmitterEntry, cdf) == offsetof(Vixen::Gpu::SparseEmitterEntry, cdf));
static_assert(offsetof(Vixen::SVO::SparseEmitterEntry, areaScale) == offsetof(Vixen::Gpu::SparseEmitterEntry, areaScale));
static_assert(sizeof(Vixen::SVO::EmitterTotals) == sizeof(Vixen::Gpu::EmitterTotals));
static_assert(offsetof(Vixen::SVO::EmitterTotals, phiSparse) == offsetof(Vixen::Gpu::EmitterTotals, phiSparse));
static_assert(offsetof(Vixen::SVO::EmitterTotals, recipeEntryCount) == offsetof(Vixen::Gpu::EmitterTotals, recipeEntryCount));
static_assert(offsetof(Vixen::SVO::EmitterTotals, sparseEntryCount) == offsetof(Vixen::Gpu::EmitterTotals, sparseEntryCount));

// W-RTQUERY Slice A: per-brick-AABB TLAS build (EnsureRtQueryTlasBuilt/DestroyRtQueryTlas below).

// Local helper — mirrors InstanceBufferNode.cpp's FindSuitableMemoryType. Defined
// here (static, TU-local) to avoid inline-COMDAT selection clashes across TUs.
static uint32_t FindSuitableMemoryType(
    const VkPhysicalDeviceMemoryProperties& memProps,
    uint32_t typeFilter,
    VkMemoryPropertyFlags required,
    const char* context)
{
    for (uint32_t i = 0; i < memProps.memoryTypeCount; ++i) {
        if ((typeFilter & (1u << i)) &&
            (memProps.memoryTypes[i].propertyFlags & required) == required) {
            return i;
        }
    }
    throw std::runtime_error(
        std::string("[BodyOctreeSceneNode] No suitable memory type found for ") + context);
}

namespace Vixen::RenderGraph {

using namespace Vixen::Vulkan::Resources;

// Ring size = frames-in-flight (the value CURRENT_FRAME_INDEX cycles through).
const uint32_t BodyOctreeSceneNode::kRingSize = FrameSyncNodeConfig::MAX_FRAMES_IN_FLIGHT;

namespace {

enum class RtLightingMode { Auto, Off, Force };

RtLightingMode ParseRtLightingMode() {
    switch (ActiveRenderSettings().render_path_settings.rt_lighting) {
        case 1u: return RtLightingMode::Off;
        case 2u: return RtLightingMode::Force;
        default: return RtLightingMode::Auto;
    }
}

// Map a body kind index [0,kKindCount) to a material id in the default palette
// (BuildDefaultMaterialPalette in ShellOctreeGpu.h fills 1=red, 2=green, 3=white...).
inline uint32_t MaterialIdForKind(uint32_t kind) {
    return kind + 1u;  // 1, 2, 3
}

// Create one host-visible/host-coherent buffer and upload `bytes` into it.
// Mirrors InstanceBufferNode::CreateBuffer. `usage` is the buffer usage flags.
void CreateHostBuffer(VulkanDevice* device,
                      VkDeviceSize size,
                      VkBufferUsageFlags usage,
                      const void* data,
                      VkBuffer& outBuffer,
                      VkDeviceMemory& outMemory,
                      const char* context)
{
    VkDevice         vkDevice = device->device;
    VkPhysicalDevice physDev  = *device->gpu;

    VkBufferCreateInfo bufferInfo{};
    bufferInfo.sType       = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    bufferInfo.size        = size;
    bufferInfo.usage       = usage;
    bufferInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;

    VK_CHECK_THROW(vkCreateBuffer(vkDevice, &bufferInfo, nullptr, &outBuffer), std::string("[BodyOctreeSceneNode] vkCreateBuffer failed for ") + context);

    VkMemoryRequirements req{};
    vkGetBufferMemoryRequirements(vkDevice, outBuffer, &req);

    VkPhysicalDeviceMemoryProperties memProps{};
    vkGetPhysicalDeviceMemoryProperties(physDev, &memProps);

    VkMemoryAllocateInfo allocInfo{};
    allocInfo.sType           = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    allocInfo.allocationSize  = req.size;
    allocInfo.memoryTypeIndex = FindSuitableMemoryType(
        memProps, req.memoryTypeBits,
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
        context);

    const auto allocation = (usage & VK_BUFFER_USAGE_STORAGE_BUFFER_BIT)
        ? AllocateMappedStorage(vkDevice, device->gpuProperties.deviceType, memProps,
                                req.memoryTypeBits, allocInfo, &outMemory)
        : vkAllocateMemory(vkDevice, &allocInfo, nullptr, &outMemory);
    if (allocation != VK_SUCCESS) {
        vkDestroyBuffer(vkDevice, outBuffer, nullptr);
        outBuffer = VK_NULL_HANDLE;
        throw std::runtime_error(std::string("[BodyOctreeSceneNode] vkAllocateMemory failed for ") + context);
    }

    if (vkBindBufferMemory(vkDevice, outBuffer, outMemory, 0) != VK_SUCCESS) {
        vkFreeMemory(vkDevice, outMemory, nullptr);
        vkDestroyBuffer(vkDevice, outBuffer, nullptr);
        outMemory = VK_NULL_HANDLE;
        outBuffer = VK_NULL_HANDLE;
        throw std::runtime_error(std::string("[BodyOctreeSceneNode] vkBindBufferMemory failed for ") + context);
    }

    if (data != nullptr && size > 0) {
        void* mapped = nullptr;
        VK_CHECK_THROW(vkMapMemory(vkDevice, outMemory, 0, size, 0, &mapped), std::string("[BodyOctreeSceneNode] vkMapMemory failed for ") + context);
        std::memcpy(mapped, data, static_cast<size_t>(size));
        vkUnmapMemory(vkDevice, outMemory);
    }
}

// W-RTQUERY Slice A: buffer + VK_KHR_buffer_device_address memory flag, for AS
// build inputs (AABB/instance geometry, scratch, AS storage). CreateHostBuffer above is
// host-visible-only and never requests VK_MEMORY_ALLOCATE_FLAGS_INFO's DEVICE_ADDRESS_BIT
// -- AS build inputs need vkGetBufferDeviceAddressKHR to resolve, which requires the
// allocation itself to have been made with that flag (VUID-vkGetBufferDeviceAddress-buffer-02601).
// Mirrors AccelerationStructureCacher::BuildBLAS/BuildTLAS's own alloc shape (AllocateBufferTracked
// there; hand-rolled here — see EnsureRtQueryTlasBuilt's header comment for why this node
// doesn't route through that cacher).
void CreateDeviceAddressBuffer(VulkanDevice* device,
                                VkDeviceSize size,
                                VkBufferUsageFlags usage,
                                VkMemoryPropertyFlags memProps,
                                ResourceManagement::BufferAllocation& outAllocation,
                                const char* context)
{
    const auto location = (memProps & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) != 0
        ? ResourceManagement::MemoryLocation::HostVisible
        : ResourceManagement::MemoryLocation::DeviceLocal;
    auto allocation = device->AllocateBuffer(ResourceManagement::BufferAllocationRequest{
        size,
        usage | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
        location,
        context,
        false,
        false});
    if (!allocation) {
        throw std::runtime_error(std::string("[BodyOctreeSceneNode] tracked RTAccelStructures allocation failed for ") + context);
    }
    outAllocation = std::move(*allocation);
    return;
}

VkDeviceAddress GetBufferDeviceAddress(VulkanDevice* device, VkBuffer buffer) {
    VkBufferDeviceAddressInfo info{};
    info.sType  = VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO;
    info.buffer = buffer;
    return vkGetBufferDeviceAddress(device->device, &info);
}

// W-BRICKMAP Slice 2 boot-data-variation theory test: stable 64-bit hash over raw bytes,
// so per-boot octree/SDF-build data can be compared boot-to-boot in the log. FNV-1a — no
// crypto need, just a cheap stable fingerprint for a one-shot boot-time log line.
uint64_t Fnv1a64(const void* data, size_t size) {
    const uint8_t* bytes = static_cast<const uint8_t*>(data);
    uint64_t hash = 0xcbf29ce484222325ull;  // FNV offset basis
    for (size_t i = 0; i < size; ++i) {
        hash ^= bytes[i];
        hash *= 0x100000001b3ull;  // FNV prime
    }
    return hash;
}

template <typename T>
uint64_t Fnv1a64(const std::vector<T>& v) {
    return Fnv1a64(v.data(), v.size() * sizeof(T));
}

}  // namespace

// ============================================================================
// NODE TYPE FACTORY
// ============================================================================


// ============================================================================
// BODY OCTREE SCENE NODE
// ============================================================================

BodyOctreeSceneNode::BodyOctreeSceneNode(const std::string& instanceName, NodeType* nodeType)
    : TypedNode<BodyOctreeSceneNodeConfig>(instanceName, nodeType)
{
    wholesaleAdmissionEnabled_ = Vixen::Core::Env::Enabled("VIXEN_WHOLESALE_ADMISSION");
    if (Vixen::Core::Env::Enabled("VIXEN_WHOLESALE_ADMISSION_SURFACE")) {
        residencyRequested_ = true;
    }
    NODE_LOG_INFO("[BodyOctreeSceneNode] constructor");
}

namespace {

using RowRange = std::pair<uint32_t, uint32_t>;  // [first, second); empty when first >= second

void AddDirtyRows(std::vector<RowRange>& slots, size_t slotCount, RowRange rows) {
    if (rows.first >= rows.second) return;
    if (slots.size() < slotCount) slots.resize(slotCount, {0u, 0u});
    for (RowRange& range : slots) {
        range = range.first >= range.second
            ? rows
            : RowRange{std::min(range.first, rows.first), std::max(range.second, rows.second)};
    }
}

// The span of rows whose bytes differ; rows past the end of `before` count as different.
template <typename Row>
RowRange ChangedRows(const std::vector<Row>& before, const std::vector<Row>& after) {
    const size_t common = std::min(before.size(), after.size());
    const auto same = [&](size_t i) { return std::memcmp(&before[i], &after[i], sizeof(Row)) == 0; };
    size_t first = 0;
    while (first < common && same(first)) ++first;
    size_t last = after.size();
    if (last == common) {
        while (last > first && same(last - 1)) --last;
    }
    return {static_cast<uint32_t>(first), static_cast<uint32_t>(last)};
}

}  // namespace

Vixen::SVO::RecipeValues BodyOctreeSceneNode::BuiltinValues() {
    Vixen::SVO::RecipeValues result(kRingSize);
    constexpr std::array<float, 3> sphere{};  // radius, amplitude, frequency
    for (uint32_t id : {0u, 1u}) result.SetRecipe(id, sphere.size(), sphere);
    return result;
}

// Bodies that are missing or show wrong values must be reported in a Release build too, where the logger is
// compiled out.
void BodyOctreeSceneNode::ReportValueError(const std::string& text) {
#if VIXEN_LOG_OUTPUT && VIXEN_LOG_MIN_LEVEL <= VIXEN_LOG_LEVEL_ERROR
    NODE_LOG_ERROR("[BodyOctreeSceneNode] " + text);
#else
    std::fprintf(stderr, "[BodyOctreeSceneNode] %s\n", text.c_str());
#endif
}

bool BodyOctreeSceneNode::UpdateValues(uint32_t first, std::span<const float> values) {
    const auto host = recipeValues_.HostValues();
    if (first <= host.size() && values.size() <= host.size() - first) {
        if (values.empty() || std::memcmp(host.data() + first, values.data(), values.size_bytes()) == 0) return true;
        recipeValues_.Update(first, values);
        ++rtQueryInstanceEpoch_;
        emitterTableDirty_ = true;
        return true;
    }
    ReportValueError("UpdateValues refused: " + std::to_string(values.size()) +
                   " values from index " + std::to_string(first) + " do not fit a list of " +
                   std::to_string(recipeValues_.HostValues().size()));
    return false;
}

// Called by a frame, not when bodies are handed over: a host may do that before the graph is built, and the build
// brings the recipes' defaults.
void BodyOctreeSceneNode::ReportValueFaults() {
    auto faults = recipeValues_.Faults();
    if (faults == reportedFaults_) return;
    for (const Vixen::SVO::RecipeValueFault& fault : faults) ReportValueError(fault.Text());
    reportedFaults_ = std::move(faults);
}

Vixen::SVO::BodyInstanceMaterialGpu BodyOctreeSceneNode::BoundMaterial(
    Vixen::SVO::RecipeValues& values, const Vixen::SVO::BodyInstanceGpu& body, uint32_t row, size_t prefix) {
    auto material = body.material;
    if (material.providerKind != Vixen::SVO::PROVIDER_PROCEDURAL) {
        values.Unbind(row);
        return material;
    }
    const auto first = values.Bind(row, material.recipeId, body.values);
    if (!first) {
        material.recipeId = Vixen::SVO::kUnknownRecipe;
        material.parameterStart = material.previousParameterStart = 0;
        return material;
    }
    if (prefix + values.Values().size() > UINT32_MAX) throw std::length_error("recipe frame address overflow");
    material.parameterStart = static_cast<uint32_t>(prefix) + *first;
    material.previousParameterStart = static_cast<uint32_t>(prefix) +
        values.Previous(material.recipeId, body.previousValues, *first);
    return material;
}

uint32_t BodyOctreeSceneNode::SetInstances(std::vector<Vixen::SVO::BodyInstanceGpu> instances,
                                          std::span<const float> values) {
    // Stash the new list. ExecuteImpl uploads it each frame into the current ring slot and grows that
    // slot first when the list no longer fits, so neither a value change nor a new body needs a recompile.
    if (instances.size() > INT32_MAX) throw std::length_error("Instance stream exceeds shader address range");
    const int32_t previousInstanceCount = instanceCount_;
    recipeValues_.Submit(values, static_cast<uint32_t>(instances.size()));
    instances_     = std::move(instances);
    instanceCount_ = static_cast<int32_t>(instances_.size());
    RefreshInstanceStreams();
    ++rtQueryInstanceEpoch_;
    // Callers re-submit every frame; build the log string only when the count changes.
    if (instanceCount_ != previousInstanceCount) {
        NODE_LOG_INFO("[BodyOctreeSceneNode] SetInstances: " +
                      std::to_string(instanceCount_) + " instances staged for next Execute");
    }
    return FaultyBodies();
}

bool BodyOctreeSceneNode::UpdateInstanceRows(std::span<const Vixen::SVO::BodyInstanceRowDelta> rows) {
    if (instanceTransforms_.size() != instances_.size() ||
        instanceMaterials_.size() != instances_.size()) {
        return false;
    }
    for (const Vixen::SVO::BodyInstanceRowDelta& delta : rows) {
        if (delta.row >= instances_.size()) return false;
    }
    bool geometryChanged = false;
    bool materialChanged = false;
    RowRange materialRows{~0u, 0u};
    RowRange transformRows{~0u, 0u};
    const auto include = [](RowRange& rows, uint32_t row) {
        rows = {std::min(rows.first, row), std::max(rows.second, row + 1u)};
    };
    for (const Vixen::SVO::BodyInstanceRowDelta& delta : rows) {
        const uint32_t row = delta.row;
        const Vixen::SVO::BodyInstanceGpu& next = delta.instance;
        const Vixen::SVO::BodyInstanceGpu& cur = instances_[row];
        const bool transformChanged = std::memcmp(&next.transform, &cur.transform, sizeof(next.transform)) != 0;
        const bool inputsChanged = next.values != cur.values || next.previousValues != cur.previousValues;
        const bool materialRowChanged = inputsChanged || std::memcmp(&next.material, &cur.material, sizeof(next.material)) != 0;
        const bool motionChanged = motionGuidesEnabled_ &&
            std::memcmp(&next.motion, &cur.motion, sizeof(next.motion)) != 0;
        if (!transformChanged && !materialRowChanged && !motionChanged) continue;
        geometryChanged |= transformChanged ||
            next.material.providerKind != cur.material.providerKind ||
            next.material.octreeIndex != cur.material.octreeIndex ||
            next.material.recipeId != cur.material.recipeId ||
            (next.material.providerKind == Vixen::SVO::PROVIDER_PROCEDURAL &&
             (inputsChanged ||
              next.material.recipeBoundCenterX != cur.material.recipeBoundCenterX ||
              next.material.recipeBoundCenterY != cur.material.recipeBoundCenterY ||
              next.material.recipeBoundCenterZ != cur.material.recipeBoundCenterZ ||
              next.material.recipeBoundRadius != cur.material.recipeBoundRadius));
        if (transformChanged) {
            instanceTransforms_[row] = next.transform;
            include(transformRows, row);
        }
        if (motionGuidesEnabled_ && row < instanceMotions_.size()) instanceMotions_[row] = next.motion;
        if (materialRowChanged) {
            instanceMaterials_[row] = BoundMaterial(recipeValues_, next, row, occupancyGrid_.size());
            valueFaultsChanged_ = true;
            materialChanged = true;
            include(materialRows, row);
        }
        instances_[row] = next;
    }
    AddDirtyRows(materialDirtyRows_, kRingSize, materialRows);
    AddDirtyRows(transformDirtyRows_, kRingSize, transformRows);
    if (materialChanged || geometryChanged) emitterTableDirty_ = true;
    if (geometryChanged || materialChanged) ++rtQueryInstanceEpoch_;
    return true;
}

void BodyOctreeSceneNode::RefreshInstanceStreams() {
    std::vector<Vixen::SVO::BodyInstanceTransformGpu> nextTransforms;
    nextTransforms.reserve(instances_.size());
    instanceMotions_.clear();
    if (motionGuidesEnabled_) instanceMotions_.reserve(instances_.size());
    std::vector<Vixen::SVO::BodyInstanceMaterialGpu> nextMaterials;
    nextMaterials.reserve(instances_.size());
    for (const Vixen::SVO::BodyInstanceGpu& instance : instances_) {
        nextTransforms.push_back(instance.transform);
        if (motionGuidesEnabled_) instanceMotions_.push_back(instance.motion);
        nextMaterials.push_back(BoundMaterial(recipeValues_, instance, static_cast<uint32_t>(nextMaterials.size()),
                                              occupancyGrid_.size()));
    }

    valueFaultsChanged_ = true;
    AddDirtyRows(transformDirtyRows_, kRingSize, ChangedRows(instanceTransforms_, nextTransforms));
    instanceTransforms_ = std::move(nextTransforms);

    const bool materialsChanged = nextMaterials.size() != instanceMaterials_.size() ||
        (!nextMaterials.empty() &&
         std::memcmp(nextMaterials.data(), instanceMaterials_.data(),
                     nextMaterials.size() * sizeof(Vixen::SVO::BodyInstanceMaterialGpu)) != 0);
    if (materialsChanged) {
        instanceMaterials_ = std::move(nextMaterials);
        std::fill(materialDirty_.begin(), materialDirty_.end(), true);
    }
    emitterTableDirty_ = true;
}

void BodyOctreeSceneNode::SortInstancesFrontToBack(const glm::vec3& cameraPos) {
    // In-place; does NOT mark instanceCount_ dirty (count is unchanged by a reorder).
    // ExecuteImpl uploads whatever order instances_ is currently in — same seam as
    // SetInstances, just without replacing the list.
    //
    // Baked-Perf M5 Task 5.3: sort by each instance's TRUE occupied-region center
    // (traceBoundsMin/Max, Task 5.1), transformed by the same affine used by rendering.
    // This node has
    // concatenated_.configs available here (populated by EnsureOctreesBuilt/
    // Rematerialize before any SetInstances/Sort call), so it can compute the real
    // per-instance center instead of falling back to the plain worldPos-only overload.
    // Procedural-provider instances (no octreeIndex-indexed config; analytic SDF, not
    // ESVO) have no traceBounds to read — worldPos IS their true center for those
    // instances), so procedural centers are transformed by their instance affine too.
    constexpr float kWorldGridSize = 10.0f;  // ShellOctreeGpu.h's fixed octree-local->world span
    const std::vector<Vixen::SVO::OctreeConfig>& configs = concatenated_.configs;
    Vixen::SVO::SortInstancesFrontToBack(instances_, cameraPos,
        [&configs](const Vixen::SVO::BodyInstanceGpu& inst) {
            if (inst.material.providerKind != 0u /* PROVIDER_STORED */ ||
                inst.material.octreeIndex >= configs.size()) {
                return Vixen::SVO::TransformPoint(inst.transform.localToWorld, glm::vec3(0.0f));
            }
            return Vixen::SVO::traceBoundsWorldCenterOf(
                configs[inst.material.octreeIndex], inst.transform.localToWorld, kWorldGridSize);
        });
    RefreshInstanceStreams();
    ++rtQueryInstanceEpoch_;
}

void BodyOctreeSceneNode::SetBakeRecipe(std::vector<Vixen::SVO::Recipe::SdfInstruction> prog) {
    bakeRecipe_  = std::move(prog);
    recipeDirty_ = true;   // P2.3: if already compiled, ExecuteImpl re-materializes on the next frame;
                           //       if pre-Compile, CompileImpl bakes fresh and clears this.
    ++rtQueryGeometryEpoch_;
    // Lazy-Procedural-Delta-Baseline Inc0 M2 Task 4: a genuinely new pool is being staged —
    // any previous explicit residency grant applied to the OLD pool, not this one. Clearing
    // the latch here (not inside Rematerialize) means DeriveResidencyDefaultIfUnset's
    // "only on the node's first-ever Compile" guard still governs whether re-derivation
    // actually happens; this just makes a pre-first-Compile SetBakeRecipe call behave like
    // a fresh boot (see the latch's own doc comment on the header for the full hazard).
    residencyExplicitlyRequested_ = false;
    requestedPoolProducer_ = {};
    if (nodesBuffer_ != VK_NULL_HANDLE) {
        // Runtime recipe edits must not call EnsureOctreesBuilt from Execute. Bake the
        // immutable recipe snapshot through the same registry baker used by the editor;
        // mip, normal, and optional anisotropic pools are consequently part of the job.
        auto recipe = bakeRecipe_;
        if (!recipe.empty() &&
            (Vixen::Core::Env::Enabled("VIXEN_STORED_SDF_DEMO") || Vixen::Core::Env::Enabled("VIXEN_BRICKMAP_SCENE"))) {
            requestedPoolProducer_ = [recipe = std::move(recipe)]() mutable {
                Vixen::SVO::RecipeRegistry registry;
                Vixen::SVO::RecipeRegistry::RecipeEntry entry{};
                entry.bytecode = recipe;
                if (registry.Register(0u, entry) != Vixen::SVO::RecipeRegistry::RegisterResult::Ok) {
                    throw std::runtime_error("SetBakeRecipe producer could not register recipe bytecode");
                }
                Vixen::SVO::RecipeBakeResult baked =
                    Vixen::SVO::BakeRegistryToPool(registry, Vixen::SVO::RecipeBakeConfig{});
                if (!baked.ok) {
                    throw std::runtime_error("SetBakeRecipe producer failed: " + baked.err);
                }
                return std::move(baked.pool);
            };
        } else {
            // The legacy binary-shell path ignores bakeRecipe_; preserve its existing
            // behavior while still keeping the rematerialization work off the frame.
            auto source = std::make_shared<Vixen::SVO::ConcatenatedOctrees>(concatenated_);
            requestedPoolProducer_ = [source] { return *source; };
        }
    }
    materializationRequested_ = true;
    ++materializationRequestId_;
    NODE_LOG_INFO("[BodyOctreeSceneNode] SetBakeRecipe: " +
                  std::to_string(bakeRecipe_.size()) + " instructions — octree 0 will use recipe bake");
}

void BodyOctreeSceneNode::SetRecipePool(Vixen::SVO::ConcatenatedOctrees pool) {
    providedPool_ = std::make_shared<Vixen::SVO::ConcatenatedOctrees>(std::move(pool));
    poolProvided_ = true;
    octreesBuilt_ = false;   // force EnsureOctreesBuilt to pick up the new pool
    recipeDirty_  = true;    // post-Compile: triggers Rematerialize on next Execute
    ++rtQueryGeometryEpoch_;
    // Lazy-Procedural-Delta-Baseline Inc0 M2 Task 4: see SetBakeRecipe's comment above —
    // same latch-clear reasoning, mirrored for the pool-provided path.
    residencyExplicitlyRequested_ = false;
    const auto poolSnapshot = providedPool_;
    requestedPoolProducer_ = [poolSnapshot] { return *poolSnapshot; };
    materializationRequested_ = true;
    ++materializationRequestId_;
    NODE_LOG_INFO("[BodyOctreeSceneNode] SetRecipePool: " +
                  std::to_string(providedPool_->count) + " octrees staged");
}

void BodyOctreeSceneNode::SetMaterialTable(std::vector<std::uint8_t> tableBytes) {
    if (tableBytes.empty()) return;
    materialTableBytes_ = std::move(tableBytes);
    if (nodesBuffer_ == VK_NULL_HANDLE) {
        concatenated_.materials = materialTableBytes_;
        if (providedPool_) providedPool_->materials = materialTableBytes_;
        materialTableBufferDirty_ = false;
    } else {
        concatenated_.materials = materialTableBytes_;
        materialTableBufferDirty_ = true;
    }
    NODE_LOG_INFO("[BodyOctreeSceneNode] material table staged (" +
                  std::to_string(materialTableBytes_.size()) + "B, shader pipelines unchanged)");
}

void BodyOctreeSceneNode::SetRecipePoolProducer(
    std::function<Vixen::SVO::ConcatenatedOctrees()> producer) {
    if (!producer) {
        NODE_LOG_WARNING("[BodyOctreeSceneNode] SetRecipePoolProducer ignored an empty producer");
        return;
    }
    requestedPoolProducer_ = std::move(producer);
    recipeDirty_ = true;
    materializationRequested_ = true;
    ++materializationRequestId_;
}

bool BodyOctreeSceneNode::EditSourceBrickSdf(uint32_t brickId,
                                             const std::vector<float>& sdf512) {
    if (!Vixen::SVO::ApplyBrickSdfEdit(concatenated_, /*octreeIdx=*/0u, brickId,
                                       sdf512.data(), sdf512.size())) {
        return false;
    }
    ++rtQueryGeometryEpoch_;
    auto source = std::make_shared<Vixen::SVO::ConcatenatedOctrees>(concatenated_);
    requestedPoolProducer_ = [source] { return *source; };
    recipeDirty_ = true;
    materializationRequested_ = true;
    ++materializationRequestId_;
    NODE_LOG_DEBUG("[BodyOctreeSceneNode] EditSourceBrickSdf: brick " +
                   std::to_string(brickId) + " edited + marked dirty (" +
                   " queued for a full asynchronous generation");
    return true;
}

// The old allocation remains owned by the scene until Commit. In particular a
// failed second glyph allocation must release the first one, even on map failure.
namespace {
// EnsureStorageSlot rounds the whole directory up to a power of two. Comparing
// in words against the usable capacity avoids overflowing the byte count.
void CheckDistanceStorage(VulkanDevice* device, size_t words) {
    uint32_t limit = device->gpuProperties.limits.maxStorageBufferRange;
    if (!limit) {
        VkPhysicalDeviceProperties properties{};
        vkGetPhysicalDeviceProperties(*device->gpu, &properties);
        limit = properties.limits.maxStorageBufferRange;
    }
    if (words > std::bit_floor(limit) / sizeof(float))
        throw std::length_error("Distance frame exceeds storage buffer range");
}

struct RecipeBuffer {
    explicit RecipeBuffer(VulkanDevice* owner) : device(owner) {}
    RecipeBuffer(const RecipeBuffer&) = delete;
    RecipeBuffer& operator=(const RecipeBuffer&) = delete;

    VulkanDevice* device;
    VkBuffer buffer = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    VkDeviceSize size = 0;
    Resource* output = nullptr;

    ~RecipeBuffer() {
        if (buffer) vkDestroyBuffer(device->device, buffer, nullptr);
        if (memory) vkFreeMemory(device->device, memory, nullptr);
    }

    void Prepare(Resource* slot, const auto& rows, const char* name) {
        if (!device) return; // the first scene compile uploads the CPU tables
        output = slot;
        size = std::max<VkDeviceSize>(1, std::span(rows).size_bytes());
        CreateHostBuffer(device, size, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                         rows.empty() ? nullptr : rows.data(), buffer, memory, name);
    }

    void Commit(VkBuffer& target, VkDeviceMemory& allocation) noexcept {
        if (!buffer) return;
        target = std::exchange(buffer, VK_NULL_HANDLE);
        allocation = std::exchange(memory, VK_NULL_HANDLE);
        if (output) output->SetHandle<VkBuffer>(VkBuffer(target));
    }
};
} // namespace

BodyOctreeSceneNode::RecipeTables BodyOctreeSceneNode::PrepareTables(const Vixen::SVO::RecipeRegistry& registry,
    const Vixen::SVO::Recipe::CompiledRecipes& code,float tolerance,
    const DistanceBricks::Atlas& previous) {
    // R892.14: the walk reads baked rows only. A row registered without an imported
    // font, or a band no bake covers, stops the shader build with the reason.
    std::vector<std::uint32_t> glyphBakeStream;
    std::string glyphBakeError;
    const std::vector<std::uint32_t> unbakedGlyphRows = registry.UnbakedGlyphRows();
    if (!unbakedGlyphRows.empty())
        glyphBakeError = std::to_string(unbakedGlyphRows.size()) + " GlyphOutline row(s) were registered "
            "without a baked glyph (first: row " + std::to_string(unbakedGlyphRows.front()) +
            "). Fix: give the recipe entry glyphBakedRows from a font imported by glyph-bake";
    if (!glyphBakeError.empty() || !registry.BuildGlyphBakeStream(glyphBakeStream, &glyphBakeError)) {
        throw std::runtime_error("glyph rows cannot be rendered: " + glyphBakeError);
    }
    const auto glyphs = registry.GlyphOutlineBlob();
    RecipeTables tables;
    tables.glyphs.assign(glyphs.begin(), glyphs.end());
    tables.bake = std::move(glyphBakeStream);
    tables.emitters = Vixen::SVO::BuildRecipeEmitterShapes(registry);
    tables.bounds = CollectRecipeBoundSpheres(registry, code.fields);
    tables.atlas = DistanceBricks::Bake(registry, tables.bounds,previous);
    // Select the canonical function, independent of this instance's
    // operand base. Several chunks may enable the same compiled case.
    const auto first=code.words.empty() ? 0u : std::bit_cast<uint32_t>(code.words.at(1));
    if (first+2*tables.atlas.blocks.size()!=code.words.size())
        throw std::logic_error("chunk directory disagrees with compiled program");
    for (size_t i=first;i<code.words.size();i+=2)
        tables.atlas.selectors.push_back(std::bit_cast<uint32_t>(code.words[i]));
    // A body supplies the same values to every shell and to every call in
    // its drawn program. The lowering cache owns the count, including on an edit.
    for (const auto& [id, field] : code.fields) {
        const auto* entry = registry.Get(id);
        if (!entry || !field) throw std::logic_error("missing compiled recipe inputs");
        auto count = field->parameterCount;
        if (const auto* shells = registry.ShellVariants(id))
            for (uint32_t variant : *shells)
                count = std::max(count, code.fields.at(variant)->parameterCount);
        if (auto error = tables.values.SetRecipe(id, count, entry->parameterValues))
            throw std::runtime_error(*error);
    }
    tables.bands = BuildRecipeLodBandTable(registry, tolerance);
    return tables;
}

// A candidate owns its mapped storage until publication. After exchange
// this same object pins the old slots (including JIT modules) until both
// the owner queue and the last external reader have finished.
struct BodyOctreeSceneNode::Upload {
    PerFrameResources frames;
    std::vector<DistanceBricks::Slot> slots;
    std::vector<float> words;
    std::unique_ptr<RecipeBuffer> glyphs, bake;
    ~Upload() { frames.Cleanup(); }
};

void BodyOctreeSceneNode::BindRecipeRows(RecipeTables& tables, const Bodies& bodies,
    std::span<const float> inputs, uint64_t epoch, size_t wordCount) {
    tables.values.Submit(inputs, static_cast<uint32_t>(bodies.size()));
    tables.materials.clear();
    tables.materials.reserve(bodies.size());
    for (uint32_t row = 0; row < bodies.size(); ++row)
        tables.materials.push_back(BoundMaterial(tables.values, bodies[row], row, wordCount));
    BuildCameraBounds(bodies, tables.bounds, tables.bands, tables.cameraBounds, inputs);
    tables.boundEpoch = epoch;
}

std::function<bool(BodyOctreeSceneNode::Product&)> BodyOctreeSceneNode::PrepareUpload(uint64_t serial) {
    auto upload = staged ? staged->upload : std::exchange(spareUpload_, {});
    if (!upload) upload = std::make_shared<Upload>();
    auto key = CurrentKey();
    key.recipe = serial;
    return [upload, key, bodies = instances_, previous = Sources(),
            inputs = std::vector<float>(GetHostRecipeValues().begin(), GetHostRecipeValues().end()),
            device = GetDevice(), outlines = glyphOutlineInstances_, flat = glyphOutlineFlatWords_,
            glyphSlot = GetOutput(BodyOctreeSceneNodeConfig::GLYPH_OUTLINE_BUFFER.index),
            bakeSlot = GetOutput(BodyOctreeSceneNodeConfig::GLYPH_OUTLINE_FLAT_BUFFER.index)](Product& product) {
        if (!device) return false;
        auto& tables = product.tables;
        const bool refresh = product.upload != nullptr;
        const std::span<const float> words = refresh ? upload->words : product.code.words;
        BindRecipeRows(tables, bodies, inputs, key.instances, words.size());
        if (previous) tables.layout = std::make_shared<Layout>(Assemble(
            key, bodies, tables.bounds, tables.bands, tables.atlas, previous, inputs));
        if (!refresh) {
            if (tables.bake.empty()) tables.bake.push_back(0u);
            upload->glyphs = std::make_unique<RecipeBuffer>(device);
            upload->bake = std::make_unique<RecipeBuffer>(device);
            if (tables.bake != flat || outlines.size() != tables.glyphs.size() ||
                (!outlines.empty() && std::memcmp(outlines.data(), tables.glyphs.data(), std::span(outlines).size_bytes()))) {
                upload->glyphs->Prepare(glyphSlot, tables.glyphs, "glyph outlines");
                upload->bake->Prepare(bakeSlot, tables.bake, "glyph bake");
            }
        }
        const size_t prefix = words.size() + tables.values.Values().size();
        using DistanceBricks::Directory;
        const auto size = tables.layout ? Directory(*tables.layout, prefix,0).words
                                        : std::bit_ceil(prefix) + Directory::footer;
        CheckDistanceStorage(device, size);
        upload->slots.assign(kRingSize, {});
        const auto delta = Vixen::SVO::Recipe::ChangedRecipeWords(upload->words, words);
        for (uint32_t i = 0; i < kRingSize; ++i) {
            const bool grown = EnsureStorageSlot(upload->frames, device, i, size * sizeof(float));
            auto* base = static_cast<float*>(upload->frames.GetUniformBufferMapped(i));
            if (!base) return false;
            const auto changed = grown ? words : delta;
            if (!changed.empty()) {
                auto* dst = base + (changed.data() - words.data());
                std::memcpy(dst, changed.data(), changed.size_bytes());
                VIXEN_LEDGER_WRITTEN(dst, changed.size_bytes());
            }
            upload->slots[i].prefixUploaded = true;
        }
        if (!refresh) upload->words.assign(words.begin(), words.end());
        product.upload = upload;
        return true;
    };
}

// Compilation can outlive the host snapshot. Refresh once with the latest
// pose using the same worker and private ring. Further motion belongs to
// the normal per-draw view latch, so a moving camera cannot starve an edit.
bool BodyOctreeSceneNode::RefreshStagedView(uint64_t serial) {
    if (!staged || staged->refreshed || !staged->upload) return false;
    const auto& tables = staged->tables;
    auto key = CurrentKey();
    key.recipe = serial;
    if (tables.layout && tables.layout->sources->solarPart != UINT32_MAX)
        key.sun = tables.layout->sources->sun;
    if (tables.boundEpoch == key.instances &&
        (!distanceLayout_ || (tables.layout && tables.layout->key == key))) return false;

    auto prepare = PrepareUpload(serial);
    auto candidate = std::shared_ptr<Product>(std::move(staged));
    changes.submit(++changeJob, [candidate, prepare = std::move(prepare)] {
        candidate->refreshed = true;
        if (!prepare(*candidate)) candidate->error = "recipe view refresh failed";
        return std::move(*candidate);
    });
    return true;
}

void BodyOctreeSceneNode::PublishRecipes(
    Vixen::SVO::Recipe::RecipePublication& programs, uint64_t serial, RecipeTables tables,
    const std::function<void()>& activate, const std::function<void(std::string_view)>& checkpoint) {
    using C = BodyOctreeSceneNodeConfig;
    const auto check = [&](std::string_view step) { if (checkpoint) checkpoint(step); };
    const auto same = [](const auto& a, const auto& b) {
        return a.size() == b.size() && (a.empty() ||
            std::memcmp(a.data(), b.data(), std::span(a).size_bytes()) == 0);
    };
    auto* device = GetDevice();
    auto upload = staged ? staged->upload : nullptr;
    std::vector<float> initial;
    if (!upload) initial = programs.Staged().words;
    auto& words = upload ? upload->words : initial;
    // The worker may have finished after a host submission. Bind the newest
    // rows against the candidate defaults before activation can change a reader.
    if (tables.boundEpoch != rtQueryInstanceEpoch_)
        BindRecipeRows(tables, instances_, recipeValues_.HostValues(), rtQueryInstanceEpoch_, words.size());
    auto& values = tables.values;
    auto& materials = tables.materials;

    // Validate the same layout we will publish. A row edit or camera change
    // during compilation can invalidate the worker's directory.
    const size_t prefix = words.size() + values.Values().size();
    if (!upload && distanceLayout_) {
        auto key = CurrentKey();
        key.recipe = serial;
        if (tables.layout && tables.layout->sources->solarPart != UINT32_MAX)
            key.sun = tables.layout->sources->sun;
        if (!tables.layout || !(tables.layout->key == key)) {
            key.sun = DistanceBricks::KeyDirection(look_);
            tables.layout = std::make_shared<Layout>(Assemble(key, instances_, tables.bounds,
                tables.bands, tables.atlas, distanceLayout_, values.HostValues()));
        }
    }
    if (device) {
        // Before the first camera frame only the aligned prefix and footer
        // are known. DistanceFrame checks the actual view on every rebuild.
        using DistanceBricks::Directory;
        CheckDistanceStorage(device, tables.layout ? Directory(*tables.layout, prefix,0).words
                                                   : std::bit_ceil(prefix) + Directory::footer);
    }
    if (tables.bake.empty()) tables.bake.push_back(0u);
    const bool newGlyphs = !same(tables.glyphs, glyphOutlineInstances_) || tables.bake != glyphOutlineFlatWords_;
    const bool newBands = tables.bands.slotByRecipe != recipeLodBands_.slotByRecipe ||
                          !same(tables.bands.rows, recipeLodBands_.rows);
    RecipeBuffer initialGlyphs{device}, initialBake{device};
    auto& glyphs = upload ? *upload->glyphs : initialGlyphs;
    auto& bake = upload ? *upload->bake : initialBake;
    RetiredBufferGeneration retired;
    retired.lastUse = LastSceneUse();
    retired.lastReader = lastBoundSlot_;
    {
        // Parameters are part of the current fenced distance frame. The
        // old non-ring descriptor remains immutable during streaming.
        check("values");
        check("parameters");
        if (!upload && newGlyphs) glyphs.Prepare(GetOutput(C::GLYPH_OUTLINE_BUFFER.index), tables.glyphs, "glyph outlines");
        check("glyphs");
        if (!upload && newGlyphs) bake.Prepare(GetOutput(C::GLYPH_OUTLINE_FLAT_BUFFER.index), tables.bake, "glyph bake");
        check("bake");
        // Grow only the current band slot during Execute, after its fence.
        check("bands");
        // The world shadow queries use the parent prefix. Camera calls
        // share the same directory and append their certified child bounds.
        check("world bounds");
        // EnsureInstanceSlot grows this frame after the fence wait.
        check("camera rings");

        const auto retire = [&](const RecipeBuffer& next, VkBuffer old, VkDeviceMemory memory) {
            if (next.buffer && old) retired.buffers.emplace_back(old, memory);
        };
        retire(glyphs, glyphOutlineBuffer_, glyphOutlineMemory_);
        retire(bake, glyphOutlineFlatBuffer_, glyphOutlineFlatMemory_);
        retired.upload = upload;
        if (staged) retired.readers = staged->readers;
        if (upload || !retired.buffers.empty()) pendingRetire_.reserve(pendingRetire_.size() + 1);
        uploadLedger_.reserve(uploadLedger_.size() + 3);
        check("retirement");
        if (!programs.CanPublish(serial)) throw std::logic_error("Superseded recipe version");
        if (activate) activate();
        if (!programs.Publish(serial)) throw std::logic_error("Superseded recipe version during activation");
    }
    if (upload || !retired.buffers.empty()) pendingRetire_.push_back(std::move(retired));
    glyphs.Commit(glyphOutlineBuffer_, glyphOutlineMemory_);
    bake.Commit(glyphOutlineFlatBuffer_, glyphOutlineFlatMemory_);
    if (upload) {
        if (!distanceVersions_.empty()) upload->slots.front().sequence = distanceVersions_.front().sequence;
        distanceFrames_.Swap(upload->frames);
        distanceVersions_.swap(upload->slots);
        occupancyGrid_.swap(words);
        // A partial old ring has no common prefix we can safely reuse.
        if (upload->slots.size() != kRingSize || std::ranges::any_of(upload->slots, [&](const auto& slot) {
                return !slot.prefixUploaded && (slot.key.recipe != distanceSerial_ || slot.valuesAt != words.size());
            })) words.clear();
        wordUpdate_ = {};
    } else {
        wordUpdate_ = Vixen::SVO::Recipe::RecipeWordUpdate::Between(distanceSerial_, occupancyGrid_, words);
        occupancyGrid_.swap(words);
    }
    recipeValues_ = std::move(values);
    valueFaultsChanged_ = true;
    if (!same(instanceMaterials_, materials)) {
        instanceMaterials_.swap(materials);
        std::fill(materialDirty_.begin(), materialDirty_.end(), true);
    }
    distanceLayout_ = std::move(tables.layout);
    distanceAtlas_ = std::move(tables.atlas);
    distanceSerial_ = serial;
    glyphOutlineInstances_.swap(tables.glyphs);
    glyphOutlineFlatWords_.swap(tables.bake);
    emitterShapes_ = std::move(tables.emitters);
    emitterTableDirty_ = true;
    recipeBoundSpheres_.swap(tables.bounds);
    cameraBounds_.swap(tables.cameraBounds);
    if (newBands) {
        recipeLodBands_ = std::move(tables.bands);
        ++recipeLodBandGeneration_;
    }
    for (const auto* buffer : {&glyphs, &bake})
        if (buffer->size) RecordWholeBufferUpload(buffer->size);
}

void BodyOctreeSceneNode::SetOccupancyGrid(std::vector<float> concatenatedGrid) {
    wordUpdate_ = {};
    occupancyGrid_ = std::move(concatenatedGrid);
    for (auto& slot : distanceVersions_) slot.prefixUploaded = false;
    RefreshInstanceStreams();
    ++rtQueryInstanceEpoch_;
    for (auto& slot : distanceVersions_) slot.valuesAt = SIZE_MAX;
    NODE_LOG_INFO("[BodyOctreeSceneNode] SetOccupancyGrid: " +
                  std::to_string(occupancyGrid_.size()) + " floats staged");
}

void BodyOctreeSceneNode::RefreshMaterialTableBuffer() {
    VulkanDevice* device = GetDevice();
    if (!device || materialTableBytes_.empty()) return;

    VkBuffer replacement = VK_NULL_HANDLE;
    VkDeviceMemory replacementMemory = VK_NULL_HANDLE;
    CreateHostBuffer(device, std::max<VkDeviceSize>(materialTableBytes_.size(), 1),
        VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
        materialTableBytes_.data(), replacement, replacementMemory, "runtime material table SSBO refresh");

    if (materialsBuffer_ != VK_NULL_HANDLE || materialsMemory_ != VK_NULL_HANDLE) {
        RetiredBufferGeneration retired;
        retired.lastUse = LastSceneUse();
        retired.lastReader = lastBoundSlot_;
        retired.buffers.emplace_back(materialsBuffer_, materialsMemory_);
        pendingRetire_.push_back(std::move(retired));
    }
    materialsBuffer_ = replacement;
    materialsMemory_ = replacementMemory;
    if (Resource* output = GetOutput(BodyOctreeSceneNodeConfig::OCTREE_MATERIALS_BUFFER.index, 0))
        output->SetHandle<VkBuffer>(VkBuffer(materialsBuffer_));
    RecordWholeBufferUpload(static_cast<uint64_t>(materialTableBytes_.size()));
    NODE_LOG_INFO("[BodyOctreeSceneNode] refreshed runtime material table (" +
                  std::to_string(materialTableBytes_.size()) + "B)");
}

void BodyOctreeSceneNode::SetRecipeLodBands(RecipeLodBandTable table) {
    const auto sameRow = [](const Vixen::Codegen::Gpu::RecipeLodBand& a, const Vixen::Codegen::Gpu::RecipeLodBand& b) {
        return std::memcmp(&a, &b, sizeof(a)) == 0;
    };
    if (table.slotByRecipe == recipeLodBands_.slotByRecipe &&
        std::equal(table.rows.begin(), table.rows.end(), recipeLodBands_.rows.begin(),
                   recipeLodBands_.rows.end(), sameRow))
        return;
    recipeLodBands_ = std::move(table);
    ++recipeLodBandGeneration_;
    preparedLayout_.reset();
    distanceLayout_.reset();
    distanceVersions_.clear();
}

const Vixen::SVO::EmitterTable& BodyOctreeSceneNode::GetEmitterTable() {
    if (emitterTableDirty_ || emitterTableMipData_ != concatenated_.mipPool.data() ||
        emitterTableMipSize_ != concatenated_.mipPool.size()) {
        const std::vector<float> rootPower = published_ &&
                publishedEmitterRootPowers_.size() == concatenated_.configs.size()
            ? publishedEmitterRootPowers_
            : Vixen::SVO::EmitterRootPowers(concatenated_);
        emitterTable_ = Vixen::SVO::BuildEmitterTable(instances_, emitterShapes_, rootPower);
        emitterTableDirty_ = false;
        emitterTableMipData_ = concatenated_.mipPool.data();
        emitterTableMipSize_ = concatenated_.mipPool.size();
    }
    return emitterTable_;
}

void BodyOctreeSceneNode::RequestBrickResidency(bool resident) {
    if (wholesaleAdmissionEnabled_ && Vixen::Core::Env::Enabled("VIXEN_WHOLESALE_ADMISSION_SURFACE")) {
        resident = true;
    }
    // Stash only — mirrors SetBakeRecipe/SetRecipePool's dirty-flag pattern. ExecuteImpl
    // performs the actual BatchedUploader call next frame; never upload synchronously here.
    residencyRequested_  = resident;
    brickResidencyDirty_ = (resident != brickPoolUploaded_);
    // Lazy-Procedural-Delta-Baseline Inc0 M2 Task 4: an explicit call always wins over the
    // capability-derived default — latch it so DeriveResidencyDefaultIfUnset (first Compile
    // only) and any later Rematerialize both leave this value alone.
    residencyExplicitlyRequested_ = true;
    NODE_LOG_INFO(std::string("[BodyOctreeSceneNode] RequestBrickResidency: ") +
                  (resident ? "true" : "false") + " (dirty=" +
                  (brickResidencyDirty_ ? "true" : "false") + ")");
}

void BodyOctreeSceneNode::DeriveResidencyDefaultIfUnset() {
    // Lazy-Procedural-Delta-Baseline Inc0 M2 Task 4: capability-derived residency default.
    // Called exactly once — from CompileImpl, gated on "first Compile ever" (nodesBuffer_
    // still null) — never from Rematerialize, so a live grant survives an editor-toggle
    // rebuild with the camera unmoved (see the header's residencyExplicitlyRequested_ doc
    // comment for the full hazard this avoids).
    if (residencyExplicitlyRequested_) {
        NODE_LOG_INFO("[BodyOctreeSceneNode] DeriveResidencyDefault: skipped (explicit request already set)");
        return;
    }

    // Scope note (M2): this derivation gates only the binary concatenated_.bricks blob's
    // boot-time population (CreateOctreeBuffers/UploadBrickPool). The channelPool, nodes,
    // mips, lookup tables, and both shell-cache slots still upload whole at Compile — their
    // laziness is a future increment's paged pool, not this milestone.
    //
    // Pure logic lives in ResidencyDefault.h (mirrors ResidencyTrigger.h's own
    // dependency-free-function pattern) so it is unit-testable directly against a
    // ConcatenatedOctrees with no device/node involved.
    uint32_t mipCapableCount = 0;
    for (uint32_t i = 0; i < concatenated_.count; ++i) {
        if (Vixen::SVO::IsOctreeMipCapable(concatenated_, i)) {
            ++mipCapableCount;
        }
    }
    residencyRequested_ = Vixen::SVO::DeriveResidencyDefault(concatenated_);
    NODE_LOG_INFO("[BodyOctreeSceneNode] DeriveResidencyDefault: " +
                  std::to_string(mipCapableCount) + "/" + std::to_string(concatenated_.count) +
                  " octrees mip-capable -> residencyRequested_=" +
                  (residencyRequested_ ? "true (eager)" : "false (lazy)"));
}

void BodyOctreeSceneNode::TypedSetupImpl(TypedSetupContext& /*ctx*/) {
    // Graph-scope initialization only (no input access).
    NODE_LOG_DEBUG("[BodyOctreeSceneNode] Setup (graph-scope initialization)");
}

void BodyOctreeSceneNode::TypedCompileImpl(TypedCompileContext& ctx) {
    NODE_LOG_INFO("[BodyOctreeSceneNode] Compile START");

    VulkanDevice* devicePtr = ctx.In(BodyOctreeSceneNodeConfig::VULKAN_DEVICE_IN);
    if (!devicePtr) {
        throw std::runtime_error("[BodyOctreeSceneNode] VULKAN_DEVICE_IN is null");
    }
    SetDevice(devicePtr);

    // COMMAND_POOL is a required input (mirrors VoxelGridNode); validate it is present
    // even though host-coherent upload needs no transfer command buffer here.
    VkCommandPool commandPool = ctx.In(BodyOctreeSceneNodeConfig::COMMAND_POOL);
    if (commandPool == VK_NULL_HANDLE) {
        throw std::runtime_error("[BodyOctreeSceneNode] COMMAND_POOL is null");
    }

    // 1+2) Build the source pool once. A staged producer takes precedence on the
    // first compile; it may carry a recipe bake and emitter power lane that are
    // absent from the node's default scene pool.
    if (nodesBuffer_ == VK_NULL_HANDLE && requestedPoolProducer_) {
        auto initialPoolProducer = std::move(requestedPoolProducer_);
        concatenated_ = initialPoolProducer();
        octreesBuilt_ = true;
    } else {
        EnsureOctreesBuilt();
    }

    // 3a) Octree GPU buffers — persistent across recompile (create only once).
    if (nodesBuffer_ == VK_NULL_HANDLE) {
        // Lazy-Procedural-Delta-Baseline Inc0 M2 Task 4: derive the capability-based
        // residency default exactly once — the node's first-ever Compile, before
        // CreateOctreeBuffers reads residencyRequested_ to decide whether to populate
        // bricksBuffer_ at creation. Deliberately NOT called from Rematerialize (a later
        // pool swap re-enters CompileImpl with nodesBuffer_ already valid, so this branch
        // is skipped) — see DeriveResidencyDefaultIfUnset's own doc comment.
        DeriveResidencyDefaultIfUnset();

        // Outputs are bound by downstream nodes as Compile returns. The first shell
        // generation must therefore be complete before those handles are published;
        // a later Execute cannot replace a placeholder handle already captured by a
        // consumer. Runtime edits still use ScheduleShellGeneration's async path.
        auto* graph = GetOwningGraph();
        const uint32_t workers = graph
            ? graph->GetMainCacher().GetTaskExecutor().Profile().WorkerCount(
                  Vixen::KernelDispatch::TaskLane::FrameCompute, 2u)
            : 1u;
        ShellGenerationPayload initial = BuildShellGenerationPayload(
            std::move(concatenated_), shellDilation_,
            Vixen::Core::Env::Enabled("VIXEN_SHELL_NORMALS"), workers);
        concatenated_ = std::move(initial.pool);
        shellCache_ = std::move(initial.shell);
        publishedEmitterRootPowers_ = std::move(initial.emitterRootPowers);
        emitterTableDirty_ = true;
        CreateOctreeBuffers(devicePtr, initial.metrics);
        published_ = nextPublishedGeneration_++;
        ++shellFullDeriveCount_;
        materializationRequested_ = false;
    } else {
        NODE_LOG_INFO("[BodyOctreeSceneNode] Reusing persistent octree buffers across recompile");
    }

    // 3b) Hot transform and cold material rings — allocate once, persistent across recompile.
    // A placeholder capacity of at least 1 record keeps both descriptors valid for an empty scene.
    {
        BuildCameraBounds(instances_, recipeBoundSpheres_, recipeLodBands_, cameraBounds_, GetHostRecipeValues());
        // Only the first compile creates the slots. Later growth belongs to Execute, where the slot's
        // fence has completed; here another frame may still read it.
        if (!transformPerFrame_.IsInitialized())
            for (uint32_t slot = 0; slot < kRingSize; ++slot) EnsureInstanceSlot(devicePtr, slot);
        // Motion guides may be switched on after the first compile; their new slots are read by no frame yet.
        if (motionGuidesEnabled_ && !motionPerFrame_.IsInitialized())
            for (uint32_t slot = 0; slot < kRingSize; ++slot)
                EnsureStorageSlot(motionPerFrame_, devicePtr, slot,
                                  std::max<size_t>(instances_.size(), 1u) * sizeof(Vixen::Gpu::BodyInstanceMotion));
    }

    // 4) Publish outputs. Both stream handles start at ring slot 0;
    //    ExecuteImpl overwrites it each frame with the current ring slot.
    ctx.Out(BodyOctreeSceneNodeConfig::OCTREE_NODES_BUFFER,         nodesBuffer_);
    ctx.Out(BodyOctreeSceneNodeConfig::OCTREE_BRICKS_BUFFER,        bricksBuffer_);
    ctx.Out(BodyOctreeSceneNodeConfig::OCTREE_MATERIALS_BUFFER,     materialsBuffer_);
    ctx.Out(BodyOctreeSceneNodeConfig::OCTREE_CONFIG_BUFFER,        configBuffer_);
    ctx.Out(BodyOctreeSceneNodeConfig::INSTANCE_BUFFER,    materialPerFrame_.GetUniformBuffer(0));
    ctx.Out(BodyOctreeSceneNodeConfig::INSTANCE_TRANSFORM_BUFFER,   transformPerFrame_.GetUniformBuffer(0));
    ctx.Out(BodyOctreeSceneNodeConfig::CALL_COUNT, static_cast<int32_t>(cameraBounds_.size() - instances_.size()));
    ctx.Out(BodyOctreeSceneNodeConfig::INSTANCE_MOTION_BUFFER,
            motionGuidesEnabled_ ? motionPerFrame_.GetUniformBuffer(0) : VkBuffer(VK_NULL_HANDLE));
    ctx.Out(BodyOctreeSceneNodeConfig::INSTANCE_COUNT,              instanceCount_);
    // Inc2 M3: SDF + lookup buffers (bindings 11/12). Always emitted — placeholder
    // for binary/Procedural, real data for Stored-SDF bodies.
    ctx.Out(BodyOctreeSceneNodeConfig::OCTREE_SDF_BUFFER,           sdfBuffer_);
    ctx.Out(BodyOctreeSceneNodeConfig::OCTREE_BRICKLOOKUP_BUFFER,   brickLookupBuffer_);
    // Sparse-Mip ESVO LOD Inc1 M3: mip pool buffer (binding 13). Always emitted —
    // placeholder for a tree that was never mip-baked, real data otherwise.
    ctx.Out(BodyOctreeSceneNodeConfig::OCTREE_MIPPOOL_BUFFER,       mipPoolBuffer_);
    // Tiered-ESVO Inc2 M3: tier-ref table buffer (binding 15). Always emitted —
    // placeholder for a scene with no tier-crossing leaves, real data otherwise.
    ctx.Out(BodyOctreeSceneNodeConfig::OCTREE_TIERREFTABLE_BUFFER,  tierRefTableBuffer_);
    // Lazy-Procedural-Delta-Baseline Inc0 M6 Task 13: occupancy grid buffer (binding 16).
    // Always emitted — placeholder for a scene with no derivable procedural recipe grids.
    ctx.Out(BodyOctreeSceneNodeConfig::OCTREE_OCCUPANCYGRID_BUFFER, occupancyGridBuffer_);
    // R631: runtime glyph-outline SSBO (GlyphOutlineBuffer), always emitted with a descriptor-valid
    // one-byte placeholder when the active recipe set contains no glyph data.
    ctx.Out(BodyOctreeSceneNodeConfig::GLYPH_OUTLINE_BUFFER, glyphOutlineBuffer_);
    ctx.Out(BodyOctreeSceneNodeConfig::GLYPH_OUTLINE_FLAT_BUFFER, glyphOutlineFlatBuffer_);
    // Surface-Shell ESVO cache — publish descriptor-valid placeholders until the
    // first complete generation is produced and re-emitted by ExecuteImpl.
    ctx.Out(BodyOctreeSceneNodeConfig::SHELL_DATA_BUFFER,           shellDataBuffer_);
    ctx.Out(BodyOctreeSceneNodeConfig::SHELL_LOOKUP_BUFFER,
                shellCache_.compact.configs.empty() ? brickLookupBuffer_ : shellLookupBuffer_);
    // W-RTQUERY Slice A: consumers write this handle into their descriptor sets as
    // Compile returns, like the shell handles above, so build it here from the staged
    // instances. A null handle is an invalid descriptor (no nullDescriptor feature),
    // so a scene with nothing to instance gets an empty TLAS. ExecuteImpl rebuilds on change.
    EnsureRtQueryTlasBuilt(devicePtr);
    ctx.Out(BodyOctreeSceneNodeConfig::RTQUERY_TLAS,                CurrentRtQueryTlas());
    // Raster-proxy B2 binder publishes the exact live count beside its buffer.
    ctx.Out(BodyOctreeSceneNodeConfig::PROXY_AABB_BUFFER,            proxyAabbBuffer_);
    ctx.Out(BodyOctreeSceneNodeConfig::PROXY_AABB_COUNT,             proxyAabbCount_);

    NODE_LOG_INFO("[BodyOctreeSceneNode] Outputs published (octrees=" +
                  std::to_string(concatenated_.count) + ", instances=" +
                  std::to_string(instanceCount_) + ", ringSlots=" +
                  std::to_string(kRingSize) + ")");

    if (!published_ && !materializationRequested_ && !shellGenerationJob_) {
        ++materializationRequestId_;
        materializationRequested_ = true;
    }
    ScheduleShellGeneration();

    // A fresh compile already consumed the source recipe snapshot. Shell/mip generation
    // is a separate producer job and is published by Execute when its future is ready.
    recipeDirty_ = false;
}

void BodyOctreeSceneNode::TypedExecuteImpl(TypedExecuteContext& ctx) {
    if (recipeValues_.NeedsSubmit()) {
        recipeValues_.Submit(recipeValues_.HostValues(), static_cast<uint32_t>(instances_.size()));
        RefreshInstanceStreams();
        ++rtQueryInstanceEpoch_;
    }
    if (std::exchange(valueFaultsChanged_, false)) ReportValueFaults();
    const uint64_t executeFrame = ++executeFrameCounter_;
    const uint32_t frameIndex = ctx.In(BodyOctreeSceneNodeConfig::CURRENT_FRAME_INDEX) % kRingSize;
    // CURRENT_FRAME_INDEX is handed back only after the last reader
    // signals. Repeating or skipping a slot cannot age out a different one.
    if (lastBoundSlot_ == frameIndex) lastBoundSlot_.reset();
    for (auto& gen : pendingRetire_)
        if (gen.lastReader == frameIndex) gen.lastReader.reset();
    for (auto& slot : rtQueryTlasSlots_)
        if (slot.lastReader == frameIndex) slot.lastReader.reset();
    // The previous view was the last possible consumer. No consumer of
    // the new view has recorded yet, even in a parallel producer wave.
    if (rtQueryTlasBuilt_) rtQueryTlasSlots_[rtQueryTlasCurrent_].lastUse = LastSceneUse();
    ReclaimRetiredBuffers();

    // A runtime edit stages its immutable input before Execute. This safe point only
    // requests the producer, polls completion, and publishes a complete generation.
    bool octreeRepublished = false;
    if (recipeDirty_) {
        recipeDirty_      = false;
        materializationRequested_ = true;
    }
    ScheduleShellGeneration();
    octreeRepublished = PollShellGeneration(executeFrame);

    // Inc1 M2: a residency request toggled since the last Execute is serviced here — the
    // same fence-waited safe point recipeDirty_ uses, never synchronously in the setter.
    const auto classifiedRegime = residencyRequested_
        ? Vixen::SVO::CellFootprintRegime::Surface
        : Vixen::SVO::CellFootprintRegime::MipHit;
    const bool wholesaleTransition = wholesaleAdmissionEnabled_ &&
        Vixen::SVO::AdvanceWholesaleAvailability(
            wholesaleAvailability_, classifiedRegime,
            static_cast<uint32_t>(Vixen::SVO::WholesalePayload::ChannelPool) |
            static_cast<uint32_t>(Vixen::SVO::WholesalePayload::BrickLookup));
    if (wholesaleTransition && wholesaleAvailability_.committedRegime ==
        Vixen::SVO::CellFootprintRegime::Surface) {
        brickResidencyDirty_ = true;
        if (wholesaleAvailability_.reusablePopulatedBytes != 0u) {
            PublishWholesaleReuse();
            brickResidencyDirty_ = false;
        }
    }
    if (wholesaleTransition) {
        NODE_LOG_INFO("[WholesaleAvailability] transition generation=" +
                      std::to_string(wholesaleAvailability_.generation) +
                      " desired=" + std::to_string(static_cast<uint32_t>(wholesaleAvailability_.desiredRegime)) +
                      " pendingMask=" + std::to_string(wholesaleAvailability_.pendingMask) +
                      " readyMask=" + std::to_string(wholesaleAvailability_.readyMask));
    }
    if (brickResidencyDirty_) {
        brickResidencyDirty_ = !UploadBrickPool();
    }

    // Inc1 M4c: poll (non-blocking) for in-flight brick/config uploads queued by
    // UploadBrickPool above, on THIS or an earlier frame — a multi-frame latency between
    // "residency requested" and "brickResident actually visible on GPU" is expected and
    // correct (that's the whole point of not blocking); every frame checks, no frame waits.
    PollBrickUploadCompletion();

    // --- Surface-Shell ESVO generation selection ---
    // The worker only writes its private CPU result. The Execute safe point swaps the
    // complete shell/config generation after its future becomes ready; the published
    // VkBuffers are never mapped or overwritten by a later producer.
    VulkanDevice* device = GetDevice();
    if (materialTableBufferDirty_ && device != nullptr) {
        RefreshMaterialTableBuffer();
        materialTableBufferDirty_ = false;
    }
    if (shellDataBuffer_ != VK_NULL_HANDLE) {
        ctx.Out(BodyOctreeSceneNodeConfig::SHELL_DATA_BUFFER, shellDataBuffer_);
        ctx.Out(BodyOctreeSceneNodeConfig::SHELL_LOOKUP_BUFFER,
                shellCache_.compact.configs.empty() ? brickLookupBuffer_ : shellLookupBuffer_);
        ctx.Out(BodyOctreeSceneNodeConfig::PROXY_AABB_BUFFER, proxyAabbBuffer_);
        ctx.Out(BodyOctreeSceneNodeConfig::PROXY_AABB_COUNT, proxyAabbCount_);
    }

    // The fence for frameIndex has already completed, so this slot may be replaced and written. It grows
    // before the copy: the copy clears the slot's range, so a row that did not fit would never arrive.
    // A value edit can change the child call count without changing the parent list.
    const int32_t calls = BuildCameraBounds(instances_, recipeBoundSpheres_, recipeLodBands_, cameraBounds_, GetHostRecipeValues());
    if (device != nullptr) EnsureInstanceSlot(device, frameIndex);

    // Copy the transform rows this ring slot does not have yet.
    if (frameIndex < transformDirtyRows_.size() &&
        transformDirtyRows_[frameIndex].first < transformDirtyRows_[frameIndex].second) {
        constexpr size_t kRow = sizeof(Vixen::SVO::BodyInstanceTransformGpu);
        const Vixen::SVO::BodyInstanceTransformGpu emptyTransform{};
        const auto* source = instanceTransforms_.empty() ? &emptyTransform : instanceTransforms_.data();
        const size_t rows = std::max<size_t>(instanceTransforms_.size(), 1u);
        RowRange& range = transformDirtyRows_[frameIndex];
        if (void* mapped = transformPerFrame_.GetUniformBufferMapped(frameIndex)) {
            const size_t end = std::min(static_cast<size_t>(range.second), rows);
            if (range.first < end) {
                void* target = static_cast<char*>(mapped) + range.first * kRow;
                std::memcpy(target, source + range.first, (end - range.first) * kRow);
                VIXEN_LEDGER_WRITTEN(target, (end - range.first) * kRow);
            }
            range = {0u, 0u};
        }
    }

    if (motionGuidesEnabled_) {
        const Vixen::Gpu::BodyInstanceMotion emptyMotion{};
        const auto* motions = instanceMotions_.empty() ? &emptyMotion : instanceMotions_.data();
        const size_t bytes = instanceMotions_.empty() ? sizeof(emptyMotion) : instanceMotions_.size() * sizeof(emptyMotion);
        if (auto* mappedMotion = motionPerFrame_.GetUniformBufferMapped(frameIndex)) {
            std::memcpy(mappedMotion, motions, bytes);
            VIXEN_LEDGER_WRITTEN(mappedMotion, bytes);
            if (octreeRepublished) {
                auto* records = static_cast<Vixen::Gpu::BodyInstanceMotion*>(mappedMotion);
                for (size_t i = 0; i < bytes / sizeof(emptyMotion); ++i) records[i].valid = 0u;
            }
        }
        ctx.Out(BodyOctreeSceneNodeConfig::INSTANCE_MOTION_BUFFER, motionPerFrame_.GetUniformBuffer(frameIndex));
    }

    // Cold material bytes are uploaded only for slots dirtied by an instance change.
    if (materialDirty_[frameIndex]) {
        Vixen::SVO::BodyInstanceMaterialGpu emptyMaterial{};
        const auto* materialSource = instanceMaterials_.empty() ? &emptyMaterial : instanceMaterials_.data();
        const size_t materialSourceBytes = instanceMaterials_.empty()
            ? sizeof(emptyMaterial)
            : instanceMaterials_.size() * sizeof(Vixen::SVO::BodyInstanceMaterialGpu);
        void* materialMapped = materialPerFrame_.GetUniformBufferMapped(frameIndex);
        if (materialMapped && materialSourceBytes != 0) {
            std::memcpy(materialMapped, materialSource, materialSourceBytes);
            VIXEN_LEDGER_WRITTEN(materialMapped, materialSourceBytes);
            materialDirty_[frameIndex] = false;
            if (frameIndex < materialDirtyRows_.size()) materialDirtyRows_[frameIndex] = {0u, 0u};
        }
    } else if (frameIndex < materialDirtyRows_.size() &&
               materialDirtyRows_[frameIndex].first < materialDirtyRows_[frameIndex].second) {
        auto& range = materialDirtyRows_[frameIndex];
        constexpr size_t kRow = sizeof(Vixen::SVO::BodyInstanceMaterialGpu);
        void* materialMapped = materialPerFrame_.GetUniformBufferMapped(frameIndex);
        const size_t end = std::min(static_cast<size_t>(range.second),
                                    instanceMaterials_.size());
        if (materialMapped && range.first < end) {
            std::memcpy(static_cast<char*>(materialMapped) + range.first * kRow,
                        instanceMaterials_.data() + range.first, (end - range.first) * kRow);
        }
        if (materialMapped) range = {0u, 0u};
    }

    // Emit this frame's paired buffers so every consumer sees matching record order.
    ctx.Out(BodyOctreeSceneNodeConfig::INSTANCE_BUFFER,
            materialPerFrame_.GetUniformBuffer(frameIndex));
    ctx.Out(BodyOctreeSceneNodeConfig::INSTANCE_TRANSFORM_BUFFER,
            transformPerFrame_.GetUniformBuffer(frameIndex));

    ctx.Out(BodyOctreeSceneNodeConfig::CALL_COUNT, calls);
    // The slot was grown to the staged list above, so every submitted body is in this frame.
    ctx.Out(BodyOctreeSceneNodeConfig::INSTANCE_COUNT, instanceCount_);

    ctx.Out(BodyOctreeSceneNodeConfig::GLYPH_OUTLINE_BUFFER, glyphOutlineBuffer_);
    ctx.Out(BodyOctreeSceneNodeConfig::GLYPH_OUTLINE_FLAT_BUFFER, glyphOutlineFlatBuffer_);
    ctx.Out(BodyOctreeSceneNodeConfig::OCTREE_OCCUPANCYGRID_BUFFER, occupancyGridBuffer_);

    // Re-emit the octree slots with the freshly-created handles after a re-materialize,
    // so GetOutput()->GetHandle() (and any per-frame descriptor re-bind) sees the new buffers.
    if (octreeRepublished) {
        ctx.Out(BodyOctreeSceneNodeConfig::OCTREE_NODES_BUFFER,       nodesBuffer_);
        ctx.Out(BodyOctreeSceneNodeConfig::OCTREE_BRICKS_BUFFER,      bricksBuffer_);
        ctx.Out(BodyOctreeSceneNodeConfig::OCTREE_MATERIALS_BUFFER,   materialsBuffer_);
        ctx.Out(BodyOctreeSceneNodeConfig::OCTREE_CONFIG_BUFFER,      configBuffer_);
        ctx.Out(BodyOctreeSceneNodeConfig::OCTREE_SDF_BUFFER,         sdfBuffer_);
        ctx.Out(BodyOctreeSceneNodeConfig::OCTREE_BRICKLOOKUP_BUFFER, brickLookupBuffer_);
        ctx.Out(BodyOctreeSceneNodeConfig::OCTREE_MIPPOOL_BUFFER,     mipPoolBuffer_);
        ctx.Out(BodyOctreeSceneNodeConfig::OCTREE_TIERREFTABLE_BUFFER, tierRefTableBuffer_);
        ctx.Out(BodyOctreeSceneNodeConfig::GLYPH_OUTLINE_BUFFER, glyphOutlineBuffer_);
        ctx.Out(BodyOctreeSceneNodeConfig::GLYPH_OUTLINE_FLAT_BUFFER, glyphOutlineFlatBuffer_);
        // Publish shell handles with the config created from the same complete pool.
        ctx.Out(BodyOctreeSceneNodeConfig::SHELL_DATA_BUFFER, shellDataBuffer_);
        ctx.Out(BodyOctreeSceneNodeConfig::SHELL_LOOKUP_BUFFER,
                shellCache_.compact.configs.empty() ? brickLookupBuffer_ : shellLookupBuffer_);
        ctx.Out(BodyOctreeSceneNodeConfig::PROXY_AABB_BUFFER, proxyAabbBuffer_);
        ctx.Out(BodyOctreeSceneNodeConfig::PROXY_AABB_COUNT, proxyAabbCount_);
    }

    // W-RTQUERY Slice A: (re)build the proxy-AABB TLAS once octree buffers AND the
    // current instance list are both known -- a no-op when policy is off or the
    // RayQueryLighting capability is unavailable (auto selects the DDA twin).
    // instanceCount_==0 || octreeRepublished-without-instances is handled inside (rebuild
    // is keyed on (instanceCount_, concatenated_.count) identity, not called unconditionally
    // every frame past the first successful build).
    if (device) {
        EnsureRtQueryTlasBuilt(device);
        ctx.Out(BodyOctreeSceneNodeConfig::RTQUERY_TLAS, CurrentRtQueryTlas());
        if (rtQueryTlasBuilt_) rtQueryTlasSlots_[rtQueryTlasCurrent_].lastReader = frameIndex;
    }
    lastBoundSlot_ = frameIndex;
}


// Extend the recipe binding without changing offsets used by the generated
// materials. The slot fence has retired. Rewrite the immutable prefix only
// on publication or growth, the spatial lists on motion or light changes.
// A footer in the final 21 words locates the live sections despite capacity
// rounding. All addresses in the footer are word offsets.
BodyOctreeSceneNode::Layout BodyOctreeSceneNode::Assemble(DistanceBricks::Key key,const Bodies& bodies,
    const RecipeBoundSpheres& bounds,const RecipeLodBandTable& bands,const DistanceBricks::Atlas& atlas,
    std::shared_ptr<const Layout> previous, std::span<const float> hostValues) {
    using namespace DistanceBricks;
    const auto start=RecipeJit::Clock::now();
    std::vector<Vixen::Codegen::Gpu::InstanceBound> rows;
    BuildCameraBounds(bodies,bounds,bands,rows,hostValues);
    Layout next;
    next.key=key;
    // The first key component is always the ordinary field mask.
    // Only closed, covered programs enter a specialized primary dispatch.
    for(auto& [id,bound]:bounds) {
        if (!bound.field || bound.field->edit.empty()) continue;
        RecipeJit::Shape ops{UINT32_MAX,id};
        ops.insert(ops.end(),bound.field->edit.begin(),bound.field->edit.end());
        next.edits.insert(std::move(ops));
    }
    next.parts=Place(bodies,bounds,bands,atlas,key.view,rows,next.selection,next.bands,hostValues);
    const auto& placed=next.parts;
    // Camera motion can change LOD, and the grove expands with depth.
    // Validate the full placed directory before sharing any spatial index.
    bool reuseWorld=previous && previous->selection==next.selection &&
        previous->parts.size()==placed.size() && (placed.empty() ||
            !std::memcmp(previous->parts.data(),placed.data(),placed.size()*sizeof(Part)));
    const auto* old=previous ? previous->sources.get() : nullptr;
    if (reuseWorld && old->recipe==key.recipe && old->instances==key.instances)
        next.sources=previous->sources;
    else next.sources=std::make_shared<Publication>(key,placed,atlas.blocks,bodies,next.selection,old);
    // Publication compacts emission addresses by the one promoted part.
    // Remove that exact part before assigning world, camera and light IDs.
    if(next.sources->solarPart!=UINT32_MAX) {
        next.key.sun=key.sun=next.sources->sun;
        next.parts.erase(next.parts.begin()+next.sources->solarPart);
        reuseWorld=false;
    }
    next.pages=RecipeJit::compactPages(next.parts);
    if (placed.size()>LightNodeCache::partCount) throw std::length_error("light cache part budget");
    for (auto& p:placed) {
        if (p.bound.radius>0) next.fields.kinds|=RayBound::sphereMask;
        next.fields.include(p.kind,p.usesRecipe() ? atlas.selectors.at(p.chunk) : 0,p.cut!=0);
        if (p.cut) {
            ++next.altered;
        }
    }
    for(int sign:next.pages) (void)Delta::Get(sign>0);
    // Keep both projections across a value-only edit. A changed bound,
    // inserted row or different LOD invalidates the affected addresses.
    const bool sameView=previous && !std::memcmp(&previous->key.view,&key.view,sizeof(key.view));
    const bool payloadEdit=sameView && (previous->key.instances!=key.instances || previous->key.recipe!=key.recipe);
    const bool sameBounds=previous && previous->key.worldOrigin==key.worldOrigin &&
        (reuseWorld || (payloadEdit && previous->world->matches(placed)));
    if (sameBounds) next.world=previous->world;
    else {
        auto tree=std::make_shared<SpatialTree>(placed,key.worldOrigin);
        next.world=std::move(tree);
    }
    if (sameBounds && previous->key.instances==key.instances && previous->key.recipe==key.recipe &&
        previous->selection==next.selection)
        next.summaries=previous->summaries;
    else next.summaries=Summarize(next,bodies,atlas,bands,hostValues,previous.get());
    auto projectSun=[&] {
        if (sameBounds && previous->key.sun==key.sun) {
            next.projection=previous->projection;
            next.cuts=previous->cuts;
            next.light=previous->light;
        } else {
            next.projection=Sun(placed,key.sun);
            next.cuts=std::make_shared<SunCuts>(placed,next.projection);
            next.light=std::make_shared<List>(Bin(*next.world,next.projection,next.cuts.get()));
        }
    };
    auto projectCamera=[&] {
        if (sameBounds && sameView) next.camera=previous->camera;
        else next.camera=Bin(*next.world,Camera(key.view),nullptr,1.f/key.view.tileSize);
    };
    // Both lists read the same immutable tree and publish disjoint fields.
    if (!sameBounds && placed.size()>=2048)
        oneapi::tbb::parallel_invoke(projectSun,projectCamera);
    else {
        projectSun();
        projectCamera();
    }
    std::printf("[ASSEMBLE] reused=%d ms=%.4f\n",int(reuseWorld),std::chrono::duration<double,std::milli>(RecipeJit::Clock::now()-start).count());
    return next;
}

void BodyOctreeSceneNode::Adopt(Layout layout) {
    // A completed edit may have been overtaken by a sort or an instance update.
    // Keep the original epoch so the live camera can reject a stale directory.
    distanceLayout_=std::make_shared<Layout>(std::move(layout));
}

void BodyOctreeSceneNode::PrepareDistanceLayout(const DistanceBricks::View& view) {
    auto key = CurrentKey();
    key.view = view;
    if (distanceLayout_ && distanceLayout_->key == key) return;
    // Speculation produces only CPU data. Keep the live publication, mapped
    // slot, JIT observation and dispatch sequence unchanged until the latch.
    preparedLayout_ = std::make_shared<Layout>(Assemble(
        key, instances_, recipeBoundSpheres_, recipeLodBands_, distanceAtlas_, distanceLayout_, GetHostRecipeValues()));
}

static uint64_t AvailableHeap(VulkanDevice* device) {
    uint64_t available=0;
    const auto& memory=device->gpuMemoryProperties;
    for (uint32_t i=0;i<memory.memoryHeapCount;++i)
        if (memory.memoryHeaps[i].flags&VK_MEMORY_HEAP_DEVICE_LOCAL_BIT)
            available+=memory.memoryHeaps[i].size;
    if (!available) available=UINT32_MAX;
    if (auto* manager=device->GetBudgetManager()) {
        const auto stats=manager->GetStats();
        const auto live=manager->GetLiveBudget();
        if (stats.totalDeviceMemory) available=std::min(available,stats.availableDeviceMemory);
        if (live.fromExtension && live.budgetBytes)
            available=std::min(available,live.budgetBytes-std::min(live.budgetBytes,live.usageBytes));
    }
    return available;
}

VkDeviceSize BodyOctreeSceneNode::LightStorage(VulkanDevice* device,VkExtent2D e,uint64_t atlas,bool readback) {
    const auto& policy=ActiveRenderSettings().device_budgets;
    const uint64_t range=device->gpuProperties.limits.maxStorageBufferRange;
    const auto extra=readback ? LightNodeCache::ObservationBytes(e.width,e.height) : 0;
    const auto available=AvailableHeap(device);
    const auto share=uint64_t(double(available-std::min(available,atlas))*policy.lighting_share);
    const auto minimum=LightNodeCache::fixedBytes+LightNodeCache::SpotBytes(e.width,e.height)+
                       2*LightNodeCache::nodeBytes+extra;
    const auto ceiling=std::min<uint64_t>(range,std::max<uint64_t>(minimum,share));
    if (ceiling<minimum) throw std::length_error("light cache exceeds storage binding");
    historyBytes_=LightNodeCache::Bytes(e.width,e.height,ceiling-extra)+extra;
    atlasBytes_=atlas;
    return historyBytes_;
}

VkBuffer BodyOctreeSceneNode::DistanceFrame(uint32_t frame, const DistanceBricks::View& view) {
    using namespace DistanceBricks;

    distanceVersions_.resize(kRingSize);
    auto& version = distanceVersions_[frame];
    // The graph owns the actual camera, including resize and interactive edits.
    // Only reuse an edit worker's snapshot when it describes this exact draw.
    auto requested=CurrentKey();
    requested.view=view;
    if (distanceLayout_ && distanceLayout_->sources->solarPart!=UINT32_MAX)
        requested.sun=distanceLayout_->sources->sun;
    if (auto preview = std::move(preparedLayout_); preview && preview->key == requested)
        distanceLayout_ = std::move(preview);
    if (!distanceLayout_ || !(requested==distanceLayout_->key)) {
        requested.sun=KeyDirection(look_);
        Adopt(Assemble(requested,instances_,recipeBoundSpheres_,recipeLodBands_,distanceAtlas_,distanceLayout_,GetHostRecipeValues()));
    }
    static const bool ahead=!std::getenv("RECIPE_DEMAND_ONLY");
    if(ahead) {
        if(!observer_) observer_=std::make_shared<RecipeJit::Observer>();
        observer_->observe(distanceLayout_,distanceAtlas_,distanceVersions_,frame,predictions_);
    }
    auto report=[&](size_t writes,unsigned forwarded) {
        auto count=distanceLayout_->pages.size();
        std::printf("[DELTA] slot=%u pages=%zu written=%zu bytes=%zu altered=%u forwarded=%u\n",
            frame,count,writes,count*Delta::Words*4,distanceLayout_->altered,forwarded);
    };
    auto bits = [](size_t n) { return std::bit_cast<float>(uint32_t(n)); };
    static const bool reportBands = Vixen::Core::Env::Enabled("VIXEN_LOD_BAND_STATS");
    if (reportBands) ReportLodBands();
    const auto& emission=*distanceLayout_->sources;
    const bool distant=emission.solarPart!=UINT32_MAX;
    const auto sun=distant ? emission.sun : KeyDirection(look_);
    const DistanceBricks::Key key{distanceSerial_,rtQueryInstanceEpoch_,sun,view,worldOrigin_};
    const auto& settings=ActiveRenderSettings();
    const auto& gi=settings.photon_gi_settings;
    glm::vec3 spectrum=distant ? emission.radiance : glm::vec3(0);
    uint32_t direct=0;
    if (look_) {
        const auto lights=look_->Resolve().lights;
        if (lights) for (unsigned i=0;i<lights->lightCount;++i) {
            const auto row=yeroket::render::ProjectLightGpuFacet(lights->lights[i]);
            if (!distant && row.kind==0u && spectrum==glm::vec3(0))
                spectrum={row.radiance[0],row.radiance[1],row.radiance[2]};
            if (row.kind!=2u && (row.radiance[0] || row.radiance[1] || row.radiance[2])) ++direct;
        }
    }
    uint32_t launches=0, spare=0;
    if (gi.transport_enabled) {
        const auto width=uint32_t(view.centerX*2.f),height=uint32_t(view.centerY*2.f);
        // A standalone scene has a device but no graph timeline. Use the
        // budget resolver's cold-device path until there are measurements.
        const auto* graph = GetOwningGraph();
        const auto* timeline = graph ? &graph->GetCapacityTracker() : nullptr;
        const auto range = GetDevice()->gpuProperties.limits.maxStorageBufferRange;
        const auto target = ResolveRayTarget(settings.device_budgets, gi.frame_ray_cap,
            range / yeroket::render::kFrameHitPayloadStrideBytes,
            timeline ? timeline->GetConfig().gpuTimeBudgetNs : 0,
            timeline ? visibilityGroupNs_.load() : 0.,
            timeline ? timeline->GetAverageGPUUtilization() : 0., previousRayTarget_);
        const auto budget = LightNodeCache::Budget(width,height,direct,
            settings.shading_sampling_settings.enabled!=0,target,gi.bounce_max);
        launches=budget.launches;
        spare=std::min(budget.spare,launches);
        const auto full = LightNodeCache::Walks(width,height);
        const auto demand = budget.mandatory + 3ull * gi.bounce_max * full;
        if (target != previousRayTarget_ || demand != previousDemand_) {
            const auto message = "[DeviceBudgets] target=" + std::to_string(target) +
                " mandatory=" + std::to_string(budget.mandatory) +
                " walks=" + std::to_string(launches) + "/" + std::to_string(full) +
                " starved=" + std::to_string(full-launches) +
                " mandatoryOverrun=" + std::to_string(budget.mandatory>target ? budget.mandatory-target : 0) +
                " overrun=" + std::to_string(budget.total > target ? budget.total-target : 0);
            // Headless captures do not attach the graph node loggers.
            std::fprintf(stderr, "%s\n", message.c_str());
            if (launches < full) { NODE_LOG_WARNING(message); }
            else { NODE_LOG_INFO(message); }
            previousRayTarget_ = target;
            previousDemand_ = demand;
        }
    }
    walkLaunches_.store(launches);
    const std::array<float,10> policy{
        bits(launches),gi.launch_share,bits(gi.bounce_min),bits(gi.bounce_max),gi.global_share,
        gi.detail_weight,gi.enclosure_weight,gi.light_weight,gi.tail_floor,
        bits(launches ? (1u | (uint32_t(gi.budget_view) << 1u)) : 0u)};
    // Geometry and the binned sun can stay unchanged when a point
    // switches on. Reserve visibility again even on a cached frame.
    auto publishTransport = [&](float* words) {
        auto* start = words + distanceFrames_.GetFrameData(frame).uniformBufferSize/sizeof(float)
                     - 29 - policy.size();
        // The light intensity may change without moving either projection.
        const std::array<float,3> radiance{spectrum.x,spectrum.y,spectrum.z};
        std::memcpy(start-5,radiance.data(),sizeof(radiance));
        VIXEN_LEDGER_WRITTEN(start-5,sizeof(radiance));
        std::memcpy(start,policy.data(),sizeof(policy));
        VIXEN_LEDGER_WRITTEN(start,sizeof(policy));
    };
    const size_t valuesAt = occupancyGrid_.size();
    const auto inputs = recipeValues_.Values();
    const bool moved = version.valuesAt != valuesAt;
    auto publishValues = [&](float* data, bool grown) {
        version.inputBytesWritten = 0;
        if (grown || moved) recipeValues_.MarkAll(frame);
        for (auto [begin, end] : recipeValues_.TakeDirty(frame)) {
            auto* target = data + valuesAt + begin;
            const size_t bytes = (end - begin) * sizeof(float);
            std::memcpy(target, inputs.data() + begin, bytes);
            version.inputBytesWritten += bytes;
            VIXEN_LEDGER_WRITTEN(target, bytes);
        }
        version.valuesAt = valuesAt;
        version.valueCount = inputs.size();
    };
    // Advance even when all geometry and both projections are cached.
    const float phase = std::bit_cast<float>(++distanceVersions_[0].sequence);
    const auto& prepared=*distanceLayout_;
    auto* device = GetDevice();
    const auto range=device->gpuProperties.limits.maxStorageBufferRange;
    const auto limit=DirectoryCapacity(AvailableHeap(device),range ? range : UINT32_MAX,
        atlasBytes_,historyBytes_,kRingSize,settings.device_budgets.staging_share);
    std::span<const float> hits;
    if (version.scoutCount && version.world.lock()==prepared.world &&
        version.key.recipe==key.recipe && version.key.instances==key.instances) {
        const auto* mapped=static_cast<const float*>(distanceFrames_.GetUniformBufferMapped(frame));
        hits={mapped+version.scoutAt,version.scoutCount};
    }
    std::span<const uint32_t> predicted;
    if (observer_ && observer_->prepared) predicted=observer_->prepared->owners;
    const Directory directory(prepared,valuesAt+inputs.size(),limit,spare,predicted,hits);
    // Release optional capacity on pressure, only after this slot's fence.
    const auto allocated=distanceFrames_.IsInitialized() && distanceFrames_.GetUniformBuffer(frame) ?
        distanceFrames_.GetFrameData(frame).uniformBufferSize/sizeof(float) : 0;
    const bool shrink=allocated>limit && allocated>std::bit_ceil(directory.words);
    if (distanceFrames_.IsInitialized() && distanceFrames_.GetUniformBuffer(frame) && version.key == key &&
        !shrink && !moved && version.valueCount == inputs.size() && version.resident==directory.resident &&
        version.scoutCount==directory.scoutCount && version.world.lock()==prepared.world) {
        auto* words = static_cast<float*>(distanceFrames_.GetUniformBufferMapped(frame));
        if (version.scoutCount) {
            std::fill_n(words+version.scoutAt,version.scoutCount,0.f);
            VIXEN_LEDGER_WRITTEN(words+version.scoutAt,version.scoutCount*sizeof(float));
        }
        publishValues(words, false);
        publishTransport(words);
        report(0,0);
        auto* tick = words + distanceFrames_.GetFrameData(frame).uniformBufferSize/sizeof(float)-22;
        *tick = phase;
        VIXEN_LEDGER_WRITTEN(tick,sizeof(float));
        return distanceFrames_.GetUniformBuffer(frame);
    }

    const auto& sources=prepared.sources;
    const auto& pageKeys=prepared.pages;
    const size_t words = directory.words;
    const size_t pageStart = directory.pageStart;
    CheckDistanceStorage(device, words);
    if (shrink) distanceFrames_.CreateStorageBuffer(frame,std::bit_ceil(words*sizeof(float)));
    bool grown = shrink || EnsureStorageSlot(distanceFrames_, device, frame, words*sizeof(float));
    const bool uploaded = std::exchange(version.prefixUploaded, false);
    auto* data = static_cast<float*>(distanceFrames_.GetUniformBufferMapped(frame));
    if (!data) throw std::runtime_error("Cannot publish distance frame");
    auto write = [&](size_t address, const auto& rows) {
        const size_t bytes = std::span(rows).size_bytes();
        if (bytes) {
            std::memcpy(data+address,rows.data(),bytes);
            VIXEN_LEDGER_WRITTEN(data+address,bytes);
        }
    };
    if (grown || (!uploaded && (moved || version.key.recipe != distanceSerial_))) {
        const auto changed = wordUpdate_.ForSlot(occupancyGrid_, version.key.recipe, grown || moved);
        if (!changed.empty()) write(size_t(changed.data()-occupancyGrid_.data()), changed);
    }
    publishValues(data, grown);
    if (grown || version.samplesAt != directory.samples || version.emission!=sources) {
        version.samplesAt = directory.samples;
        write(directory.samples,sources->records);
        version.emission=sources;
    }
    unsigned writes=0,forwarded=0;
    for (size_t i=0;i<pageKeys.size();++i) {
        if (!grown && version.pageStart==pageStart && i<version.pageKeys.size() && version.pageKeys[i]==pageKeys[i]) continue;
        const Delta::Page* data=nullptr;
        if(observer_ && observer_->prepared) {
            auto& ready=observer_->prepared->pages;
            auto it=ready.find(pageKeys[i]<0);
            if(it!=ready.end()) { data=it->second; ++forwarded; }
        }
        write(pageStart+i*Delta::Words,data ? *data : Delta::Get(pageKeys[i]>0));
        ++writes;
    }
    version.pageKeys=pageKeys;
    version.pageStart=pageStart;
    report(writes,forwarded);
    const auto capacity=distanceFrames_.GetFrameData(frame).uniformBufferSize;
    std::printf("[FRAME_STORAGE] slot=%u live=%zu capacity=%zu camera=%zu light=%zu\n",
                frame,words*4,size_t(capacity),prepared.camera.entries.size(),prepared.light->entries.size());
    const bool sameWorld = !grown && version.world.lock() == prepared.world;
    // Sharing spatial addresses never implies identical material or edit rows.
    const bool sameParts = sameWorld && version.key.instances == key.instances &&
        version.key.recipe == key.recipe && version.key.sun == key.sun;
    directory.publish(capacity/sizeof(float), phase,
        !sameParts || version.partsAt != directory.parts,
        !sameWorld || version.nodesAt != directory.nodes, write);
    version.world = prepared.world;
    version.scoutAt=directory.scoutAt;
    version.scoutCount=directory.scoutCount;
    version.peakRows=std::max(version.peakRows,directory.resident.size());
    size_t kept=0;
    if (sameWorld && version.key.recipe==key.recipe && version.key.instances==key.instances)
        for (auto i:version.resident)
            kept+=std::binary_search(directory.resident.begin(),directory.resident.end(),i);
    std::printf("[RESIDENCY] slot=%u rows=%zu peak=%zu loads=%zu evictions=%zu scouts=%zu overrunWords=%zu\n",
        frame,directory.resident.size(),version.peakRows,directory.resident.size()-kept,
        version.resident.size()-kept,directory.scoutCount,words>limit ? words-limit : 0);
    version.resident=directory.resident;
    version.nodesAt = directory.nodes;
    version.partsAt = directory.parts;
    publishTransport(data);
    version.key = key;
    return distanceFrames_.GetUniformBuffer(frame);
}
// Each retired slot releases precisely the module it recorded. The library
// and its immutable SPIR-V stay pinned until the last worker has stopped.
struct BodyOctreeSceneNode::RecipeRuntime {
    std::shared_ptr<::ShaderManagement::ShaderDataBundle> source;
    VkPipelineLayout layout;
    RecipeJit::Compiler compiler;
    RecipeJit::Cache<RecipeJit::Module> cache;
    const std::string cut=std::getenv("RECIPE_EDIT_CUT") ? std::getenv("RECIPE_EDIT_CUT") : "unit";
    bool switching=false;
    const std::string mode;
    RecipeRuntime(VkDevice device,VkPhysicalDevice gpu,VkPipelineLayout l,decltype(source) input)
        :source(std::move(input)),layout(l),compiler(device,gpu,l,source),
         cache(12,[this](auto& key){return compiler.compile(key);},2),
         mode(std::getenv("RECIPE_MODE") ? std::getenv("RECIPE_MODE") : "fused") {}
};

bool BodyOctreeSceneNode::QuiesceRecipeCompiler() {
    if (!runtime_) return true;
    runtime_->cache.retain({});
    runtime_->switching=true;
    return runtime_->cache.idle();
}

VkPipeline BodyOctreeSceneNode::SelectRecipePipeline(VkPipeline base,VkPipelineLayout layout,uint32_t frame) {
    if (!distanceLayout_ || !recipeSource || !recipeSource->RecipeBundle()) return base;
    if (!runtime_) runtime_=std::make_shared<RecipeRuntime>(GetDevice()->device,*GetDevice()->gpu,
        layout,recipeSource->RecipeBundle());
    auto& jit=*runtime_;
    auto& slot=distanceVersions_.at(frame%kRingSize);
    if(slot.key.recipe!=distanceSerial_ || distanceLayout_->key.recipe!=slot.key.recipe)
        throw std::logic_error("recipe layout and parameter generation differ");
    auto& pin=slot.module;
    pin.reset();
    const auto& f=distanceLayout_->fields;
    const char* tier="base";
    if (jit.source!=recipeSource->RecipeBundle() || jit.layout!=layout) {
        if (!QuiesceRecipeCompiler()) return base;
        jit.source=recipeSource->RecipeBundle();
        jit.layout=layout;
        jit.compiler.retarget(layout,jit.source);
        jit.switching=false;
    }
    if (!jit.switching && jit.mode!="base") {
        jit.cache.publish();
        RecipeJit::Key shape{{f.kinds,UINT32_MAX,f.changed}}, fused{{f.kinds,f.chunks,f.changed}};
        std::set<RecipeJit::Key> keep{shape,fused};
        std::vector<RecipeJit::Demand> jobs{{shape,1.e12}};
        const auto& edits=distanceLayout_->edits;
        if (!edits.empty() && jit.cut!="data") {
            tier=RecipeJit::SelectEdits(jit.cache,shape,fused,edits,jit.cut=="fused",keep,jobs,pin);
        } else if (jit.mode=="fused") {
            double work=0;
            if(observer_ && observer_->prepared) {
                auto& plan=*observer_->prepared;
                work=plan.pixels;
                auto forecast=plan.forecast;
                // This module is speculative. Binding below still uses the
                // complete current set, including all off-camera occluders.
                if(forecast.kinds) {
                    RecipeJit::Key ahead{{forecast.kinds,forecast.chunks,forecast.changed}};
                    keep.insert(ahead);
                    jobs.push_back({ahead,double(plan.owners.size()+1)});
                }
                if(f.kinds&2u) {
                    // Both edit states share the same closed plant program.
                    RecipeJit::Key toggle{{f.kinds,f.chunks,1u-f.changed}};
                    keep.insert(toggle);
                    jobs.push_back({toggle,work+1});
                }
            }
            jobs.push_back({fused,1.e11+work});
            pin=jit.cache.get(fused);
            if(pin) tier="fused";
        }
        jit.cache.retain(keep);
        jit.cache.submit(std::move(jobs));
        if (!pin && (pin=jit.cache.get(shape))) tier="shape";
        if (pin && pin->layout!=layout) throw std::logic_error("recipe pipeline layout mismatch");
    }
    if(observer_ && pin) observer_->compileMs=pin->ns/1.e6;
    std::printf("[PIPELINE] tier=%s kinds=%u chunks=%u changed=%u\n",tier,f.kinds,f.chunks,f.changed);
    return pin ? pin->pipeline : base;
}

void BodyOctreeSceneNode::TypedDeviceReleaseImpl(TypedCleanupContext& ctx) {
    // Device-scoped: kept across recompiles (CleanupImpl does not touch it); released on device
    // loss and shutdown.
    // CRITICAL: these buffers must never be freed by a recompile (in-flight GPU objects; the
    // WSL/Dozen VM-panic trap), which is why they live here and not in TypedCleanupImpl.
    changes.stop();
    pipelines.stop();
    staged.reset();
    spareUpload_.reset();
    observer_.reset();
    runtime_.reset();
    NODE_LOG_INFO("[BodyOctreeSceneNode] DeviceRelease - destroying buffers");
    DestroyBuffers();
}

// ============================================================================
// Octree build + serialization (cached)
// ============================================================================

void BodyOctreeSceneNode::EnsureOctreesBuilt() {
    if (octreesBuilt_) {
        return;
    }

    // I4.1: a pre-baked pool from SetRecipePool takes priority over ALL built-in paths.
    if (poolProvided_) {
        if (!providedPool_) {
            throw std::runtime_error("[BodyOctreeSceneNode] poolProvided_ without a pool snapshot");
        }
        concatenated_ = *providedPool_;
        octreesBuilt_ = true;
        NODE_LOG_INFO("[BodyOctreeSceneNode] Using provided recipe pool (" +
                      std::to_string(concatenated_.count) + " octrees, channelPool=" +
                      std::to_string(concatenated_.channelPool.size()) + "B)");
        return;
    }

    // VIXEN_STORED_SDF_DEMO: bake the 3 body kinds as Stored-SDF octrees so the
    // Stored-SDF shader path (formatId == STORED_SDF, bindings 11/12) can be A/B'd
    // against the Procedural path (default when env var is unset).
    // VIXEN_BRICKMAP_SCENE (W-BRICKMAP Slice 2 round 3): the coarse-grid DDA
    // backend now serves STORED_SDF only (see SceneBindings.glsl's
    // traverseCoarseGridInstancedSdf header) -- reuses this SAME bake so
    // BuildRenderGraph.cpp's VIXEN_BRICKMAP_SCENE block points instances at
    // real STORED_SDF octrees instead of the FORMAT_BINARY shells brickGridLookup
    // was never populated for.
    // Round 12 (far-field default-coef parity): VIXEN_BRICKMAP_SCENE bakes a 4TH
    // Stored-SDF octree (kind 3, plain sphere, same recipe as kind 2) so
    // BuildRenderGraph.cpp's brickmapBodies block can place a far body beyond the
    // true default-coef tier-crossing distance (596.75wu) -- the first 3 near
    // bodies (D≈507-539wu, see plan ledger's Batch 11 entry) can never cross it.
    // VIXEN_STORED_SDF_DEMO keeps the original 3-body bake unchanged.
    const bool isBrickmapScene = Vixen::Core::Env::Enabled("VIXEN_BRICKMAP_SCENE");
    // Round-18 multi-distance close: +2 more far bodies (kinds 4/5, D~800/D~1200) past
    // the round-12 far body (kind 3), reusing the plain-sphere recipe.
    // Deep-field-mip-policy design-doc regime-3 divergence scene (2026-08-08): +1 more
    // body (kind 6), gated on its OWN env var (VIXEN_SPARSE_BODY, default off, orthogonal
    // to VIXEN_BRICKMAP_SCENE the same way VIXEN_BRICKMAP_SCENE is orthogonal to
    // VIXEN_STORED_SDF_DEMO) -- an env-unset boot must bake exactly the round-18 six
    // bodies, byte-identical to every prior batch's regression baseline. Kind 6 is a
    // SCATTERED SHELL (not a solid sphere like kinds 0-5): baked via a custom eval
    // passed straight to BakeSdfWorld below (bypassing SdfRecipes.h/evalSdf entirely --
    // safe because the Stored-SDF provider never re-evaluates the analytic recipe on
    // GPU, it only samples the baked grid; confirmed via SceneBindings.glsl's
    // formatId==FORMAT_STORED_SDF dispatch, no RECIPE_* branch is reachable from that
    // path). ~40% of the shell's brick-granular surface is punched out by a coarse
    // hash mask, so the octree's coarse mip levels see fractional occupancy (coverage
    // strictly between 0 and 1 per node, by MipSample.h's fraction-of-8-child-octants
    // definition) -- the nebula-over-galaxy case the design doc calls for, as opposed
    // to a solid body whose mips saturate to coverage=1.
    // ponytail: sparse body only ever asked for alongside the brickmap scene (the
    // divergence matrix is brickmap-based end to end) -- no standalone combination.
    const bool isSparseBody = isBrickmapScene && Vixen::Core::Env::Enabled("VIXEN_SPARSE_BODY");
    // Batch 50 / KI-047 residual (VIXEN_SPARSE_BODY_OVERLAP, sol-b49-validation.md
    // V1.3): +1 more kind, a plain sphere placed directly behind the round-12
    // D~612wu body on the SAME camera ray (BuildRenderGraph.cpp's
    // overlapBehindCenter) -- gives TraceWorld.glsl a genuine same-pass second
    // candidate to populate secondColor with, unlike the existing near/FAR/NEBULA
    // kinds which sit on distinct, non-overlapping rays. Orthogonal to
    // VIXEN_SPARSE_BODY the same way NEBULA is orthogonal to FAR: gated only on
    // VIXEN_SPARSE_BODY being set too, so an overlap-off boot bakes exactly the
    // same kind count as before (byte-identical, criterion C1).
    const bool isSparseBodyOverlap = isSparseBody && Vixen::Core::Env::Enabled("VIXEN_SPARSE_BODY_OVERLAP");
    const uint32_t sdfKindCount =
        (isBrickmapScene ? kKindCount + 3 : kKindCount) + (isSparseBody ? 1 : 0) +
        (isSparseBodyOverlap ? 1 : 0);
    if (Vixen::Core::Env::Enabled("VIXEN_STORED_SDF_DEMO") || isBrickmapScene) {
        NODE_LOG_INFO("[BodyOctreeSceneNode] VIXEN_STORED_SDF_DEMO/VIXEN_BRICKMAP_SCENE/VIXEN_SPARSE_BODY: baking " +
                      std::to_string(sdfKindCount) + " Stored-SDF octrees");

        // Grid: n=64 → bricksPerAxis=8 (2^(log2(64)-brickDepth=3) = 2^3 = 8).
        // center=(32,32,32); radius 26 leaves a 6-voxel margin to the [0,64] walls.
        // bandVoxels=2.5 → HONEST narrow-band SDF (interior + far-exterior bricks are
        // unallocated). The renderer must traverse this sparse field correctly — see the
        // "ESVO-leaf-hit traversal" plan in the Inc2 design/plan docs (the next step).
        // (Live gate found the standalone marchStoredSdf flat sphere-trace mishandles the
        //  sparse edges; the fix is to reuse the ESVO traversal with an SDF leaf-hit, NOT
        //  to densify the data.)
        constexpr int   kSdfN          = 64;
        constexpr float kSdfCenter     = 32.0f;
        constexpr float kSdfRadius     = 26.0f;  // 6-voxel margin to the [0,64] walls
        constexpr float kSdfBand       = 2.5f;   // narrow band (honest sparse data)
        constexpr int   kSdfBrickDepth = 3;

        const glm::vec3 center(kSdfCenter, kSdfCenter, kSdfCenter);

        // Bake 3 Stored-SDF bodies:
        //   kind 0 — smooth sphere (left,   materialId=1 red)
        //   kind 1 — displaced sphere (centre, materialId=2 green; amp≈2.7, freq≈0.375)
        //   kind 2 — smooth sphere (right,  materialId=3 white)
        //
        // amp=2.7 ≈ 2.7 grid-voxels of displacement; freq=0.375 gives ≈3 sinusoidal
        // cycles across the [0,64] grid. The displaced body is visibly distinct from
        // the plain spheres without blowing out the narrow-band.
        struct SdfKind {
            uint32_t recipeId;
            float    displaceAmp;
            float    displaceFreq;
        };
        constexpr SdfKind kSdfKinds[kKindCount + 3] = {
            { Vixen::SVO::RECIPE_SPHERE,           0.0f, 0.0f   },  // kind 0: smooth
            { Vixen::SVO::RECIPE_DISPLACED_SPHERE, 2.7f, 0.375f },  // kind 1: displaced
            { Vixen::SVO::RECIPE_SPHERE,           0.0f, 0.0f   },  // kind 2: smooth
            { Vixen::SVO::RECIPE_SPHERE,           0.0f, 0.0f   },  // kind 3: smooth (VIXEN_BRICKMAP_SCENE far body, D~612wu)
            { Vixen::SVO::RECIPE_SPHERE,           0.0f, 0.0f   },  // kind 4: smooth (round-18 multi-distance, D~800wu)
            { Vixen::SVO::RECIPE_SPHERE,           0.0f, 0.0f   },  // kind 5: smooth (round-18 multi-distance, D~1200wu)
        };

        std::vector<Vixen::SVO::SdfBodyOctree> sdfOctrees;
        sdfOctrees.reserve(sdfKindCount);

        // Deep-field-mip-policy regime-3 scene: kind 6 (VIXEN_SPARSE_BODY only) is a
        // SCATTERED SHELL, not a solid recipe -- baked via a raw eval lambda straight
        // into BakeSdfWorld (same core BakeRecipeToSdfWorld itself calls), so it never
        // touches kSdfKinds/evalSdf/SdfRecipes.h. Shell: signed distance to a thin
        // spherical band (|len(p-center)-radius| - halfThickness), occupancy-gated the
        // same way every other body is (sd <= bandVoxels marks a brick occupied) --
        // BakeSdfWorld's own two-pass occupancy/dilation logic is untouched. On top of
        // the shell distance, a coarse hash mask pushes most of the shell's bricks
        // OUTSIDE the band (sd forced to a large positive value there), so only a
        // fraction of the shell's surface actually bakes as occupied.
        // ⚠ BATCH-41 LESSON (validator-measured): the mask must out-run SdfBake.h's
        // one-brick occupancy DILATION (SdfBake.h:176-201). The first cut masked
        // single bricks (keep 40%): every gap was exactly one brick wide, dilation
        // sealed ALL of them, and the baked body came out 98% dense -- coverage<1
        // never existed in the data. Fix: mask on 4-BRICK cells (gaps >= 4 bricks
        // survive a 1-brick skirt as >= 2-brick holes) and keep only ~25% of cells,
        // since the dilated skirt re-inflates whatever is kept (~(6/4)^2 on the
        // shell surface). Truth instrument: the baked pool BYTES ([BrickDataHash]
        // sizes:, printed unconditionally) must land well below a dense body's ~6.24MB.
        constexpr uint32_t kSparseBodyKind = kKindCount + 3;  // = 6
        constexpr uint32_t kSparseBodyOverlapKind = kKindCount + 4;  // = 7 (VIXEN_SPARSE_BODY_OVERLAP only)
        // Coarse occupancy tally (measured evidence tier, not behavioral inference):
        // counts every DISTINCT brick index sparseShellEval is asked to classify and
        // how many it keeps, giving an exact kept-brick fraction for the boot log
        // (a stronger claim than "the eval formula implies ~40%" -- this is the actual
        // fraction realized against the shell's true brick footprint, since a brick
        // near the shell's radius may be queried many times but only counts once).
        std::unordered_map<uint64_t, bool> sparseBrickSeen;
        auto sparseShellEval = [&](const glm::vec3& p) -> float {
            constexpr float kShellRadius    = kSdfRadius;       // same radius as the other far bodies
            constexpr float kShellHalfThick = 6.0f;             // grid voxels, thick enough to survive brickDepth=3 dilation
            constexpr int   kBrickSide      = 1 << kSdfBrickDepth;  // 8
            const glm::vec3 d = p - center;
            const float shellSd = std::fabs(glm::length(d) - kShellRadius) - kShellHalfThick;
            // Coarse per-brick hash mask (deterministic, no RNG state -- same brick
            // index always masks the same way, so the bake is reproducible run to
            // run, required by the determinism convention this repo holds sim/bake
            // code to elsewhere).
            // Source-faithful offline search (2026-08-09, batch-46): with the
            // bake's 26-neighbour dilation, a 6-brick cell at 25% re-densifies
            // too much. A 2-brick mask cell at 3% keep leaves fractional
            // level-2 nodes and fractional level-1 nodes on the +Z shell front.
            // The selected geometry realizes 111 active bricks (21.7% of 512)
            // in the source-faithful model.
            constexpr int kMaskCellBricks = 2;
            const int bx = static_cast<int>(p.x) / (kBrickSide * kMaskCellBricks);
            const int by = static_cast<int>(p.y) / (kBrickSide * kMaskCellBricks);
            const int bz = static_cast<int>(p.z) / (kBrickSide * kMaskCellBricks);
            uint32_t h = static_cast<uint32_t>(bx * 73856093) ^
                         static_cast<uint32_t>(by * 19349663) ^
                         static_cast<uint32_t>(bz * 83492791);
            h ^= h >> 13; h *= 0x5bd1e995u; h ^= h >> 15;
            const bool brickMaskedOut = (h % 100u) >= 3u;  // keep 3% of mask cells (pre-dilation)
            if (shellSd <= kSdfBand) {
                const uint64_t brickKey = (static_cast<uint64_t>(static_cast<uint32_t>(bx)) << 42) ^
                                           (static_cast<uint64_t>(static_cast<uint32_t>(by)) << 21) ^
                                            static_cast<uint64_t>(static_cast<uint32_t>(bz));
                sparseBrickSeen[brickKey] = !brickMaskedOut;
            }
            return brickMaskedOut ? 1e6f : shellSd;
        };

        for (uint32_t k = 0; k < sdfKindCount; ++k) {
            Vixen::SVO::SdfBakeResult baked;
            // ponytail: recipe injection for octree 0 only; analytic path unchanged for k>0
            if (k == 0 && !bakeRecipe_.empty()) {
                NODE_LOG_INFO("[BodyOctreeSceneNode] octree 0: baking via recipe ("
                              + std::to_string(bakeRecipe_.size()) + " instructions)");
                baked = Vixen::SVO::BakeRecipeInstructionsToSdfWorld(
                    bakeRecipe_.data(), static_cast<uint32_t>(bakeRecipe_.size()),
                    center, kSdfN, kSdfBand, kSdfBrickDepth);
            } else if (k == kSparseBodyKind) {
                baked = Vixen::SVO::BakeSdfWorld(sparseShellEval, center, kSdfN, kSdfBand, kSdfBrickDepth);
            } else if (k == kSparseBodyOverlapKind) {
                // Plain solid sphere, same recipe/radius as kinds 3/4/5 -- the
                // "behind" body only needs to be a real, brick-resident SDF body
                // TraceWorld.glsl can actually hit; placement (not baked shape)
                // is what makes it overlap the D~612wu body's ray.
                Vixen::SVO::RecipeParams rp{};
                rp.radius = kSdfRadius;
                baked = Vixen::SVO::BakeRecipeToSdfWorld(Vixen::SVO::RECIPE_SPHERE, center, rp, kSdfN, kSdfBand);
            } else {
                const SdfKind& sk = kSdfKinds[k];
                Vixen::SVO::RecipeParams rp{};
                rp.radius       = kSdfRadius;
                rp.displaceAmp  = sk.displaceAmp;
                rp.displaceFreq = sk.displaceFreq;
                baked = Vixen::SVO::BakeRecipeToSdfWorld(sk.recipeId, center, rp, kSdfN, kSdfBand);
            }
            sdfOctrees.push_back(
                Vixen::SVO::BuildSdfBodyOctree(baked, kSdfBrickDepth));
        }

        if (isSparseBody && !sparseBrickSeen.empty()) {
            size_t kept = 0;
            for (const auto& [key, isKept] : sparseBrickSeen) {
                if (isKept) ++kept;
            }
            const double keptFraction = static_cast<double>(kept) / static_cast<double>(sparseBrickSeen.size());
            NODE_LOG_INFO("[SparseBodyCoverage] shellBricksSeen=" + std::to_string(sparseBrickSeen.size()) +
                          " kept=" + std::to_string(kept) +
                          " keptFraction=" + std::to_string(keptFraction) +
                          " (measured brick-granular occupancy; NOT the octree mip-node coverage --"
                          " see [Regime3]/[PolicyEntryDispatch] GPU counters for the runtime coverage signal)");
        }

        std::vector<const Vixen::SVO::SdfBodyOctree*> sdfPtrs;
        sdfPtrs.reserve(sdfOctrees.size());
        for (const Vixen::SVO::SdfBodyOctree& s : sdfOctrees) {
            sdfPtrs.push_back(&s);
        }

        // Lazy-Procedural-Delta-Baseline Inc0 M1 Task 2: bake mips alongside the
        // Stored-SDF concat so mip-fallback rendering is available for this demo
        // path too (the default binary-shell branch below stays on plain
        // Concatenate — binary trees have channelCount==0, mips are structurally
        // impossible for them per MipFallback.glsl).
        //
        // Deep-Field Mip Policy — anisotropic coarse mips: same flag
        // (VIXEN_MIP_ANISO_BAKE) RecipeBaker.h consults, so a boot exercising
        // this Stored-SDF demo path prints the same [MipAnisoPool] evidence.
        // Flag-off (default) keeps this call byte-identical to before —
        // ConcatenateSdfWithMips only, no mipAnisoPool attached, identity
        // hash unmoved.
        if (Vixen::Core::Env::Enabled("VIXEN_MIP_ANISO_BAKE")) {
            concatenated_ = Vixen::SVO::ConcatenateSdfWithAniso(
                sdfPtrs, {}, Vixen::Core::Env::Enabled("VIXEN_SHELL_NORMALS"));
            // Batch-32 JOB 2a: the [MipAnisoPool] print RecipeBaker.h emits
            // lives off this runtime path (BodyOctreeSceneNode's Stored-SDF
            // demo boot never calls into RecipeBaker) -- reuses the pool
            // ConcatenateSdfWithAniso just built rather than re-baking for
            // diagnostics, so a SCENE=1 boot under VIXEN_MIP_ANISO_BAKE=1
            // carries the same evidence tag in its log.
            std::printf("[MipAnisoPool] bodies=%zu totalPoolBytes=%zu source=BodyOctreeSceneNode runtime pool-load\n",
                        sdfPtrs.size(), concatenated_.mipAnisoPool.size());
        } else {
            concatenated_ = Vixen::SVO::ConcatenateSdfWithMips(
                sdfPtrs, {}, Vixen::Core::Env::Enabled("VIXEN_SHELL_NORMALS"));
        }
        octreesBuilt_ = true;

        NODE_LOG_INFO("[BodyOctreeSceneNode] Stored-SDF: built " +
                      std::to_string(concatenated_.count) + " SDF octrees (channelPool=" +
                      std::to_string(concatenated_.channelPool.size()) + "B, lookup=" +
                      std::to_string(concatenated_.brickGridLookup.size()) + "B)");
        return;
    }

    // Default (binary shell octrees): Build one owning shell octree per kind.
    // ShellOctree is move-only (unique_ptr members) and OWNS its world/registry/octree,
    // so the cached vector keeps them alive for the node's lifetime — required because
    // Serialize() reads the world.
    shellOctrees_.clear();
    shellOctrees_.reserve(kKindCount);
    for (uint32_t k = 0; k < kKindCount; ++k) {
        shellOctrees_.push_back(
            Vixen::SVO::BuildShellOctree(kShellDepth, MaterialIdForKind(k)));
    }

    std::vector<const Vixen::SVO::ShellOctree*> ptrs;
    ptrs.reserve(shellOctrees_.size());
    for (const Vixen::SVO::ShellOctree& s : shellOctrees_) {
        ptrs.push_back(&s);
    }

    concatenated_ = Vixen::SVO::Concatenate(ptrs);
    octreesBuilt_ = true;

    NODE_LOG_INFO("[BodyOctreeSceneNode] Built " + std::to_string(concatenated_.count) +
                  " shell octrees (nodes=" + std::to_string(concatenated_.nodes.size()) +
                  "B, bricks=" + std::to_string(concatenated_.bricks.size()) +
                  "B, materials=" + std::to_string(concatenated_.materials.size()) + "B)");
}

void BodyOctreeSceneNode::CreateOctreeBuffers(VulkanDevice* device,
                                               const ShellGenerationMetrics& prepared) {
    if (!materialTableBytes_.empty()) concatenated_.materials = materialTableBytes_;
    // nodes / bricks / materials SSBOs from the concatenated byte buffers.
    // Each buffer must be non-empty for a valid VkBuffer; pad to a minimum if a
    // table happened to be empty (defensive — shell octrees produce real data).
    const VkDeviceSize nodesSize =
        std::max<VkDeviceSize>(concatenated_.nodes.size(), 1);
    const VkDeviceSize bricksSize =
        std::max<VkDeviceSize>(concatenated_.bricks.size(), 1);
    const VkDeviceSize materialsSize =
        std::max<VkDeviceSize>(concatenated_.materials.size(), 1);

    CreateHostBuffer(device, nodesSize,
        VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
        concatenated_.nodes.empty() ? nullptr : concatenated_.nodes.data(),
        nodesBuffer_, nodesMemory_, "octree nodes SSBO");

    // Inc1 M2: allocate the bricks SSBO at FULL capacity, but only populate it now if
    // residency was already requested before this Compile (e.g. Rematerialize re-running
    // with residencyRequested_ already true). Default is unpopulated ("mip-only tree") —
    // ExecuteImpl's UploadBrickPool (via BatchedUploader) fills it lazily on request.
    // hasBrick() (SVOTypes.h) reads ChildDescriptor.contourPointer, which lives in the
    // NODE array (nodesBuffer_, populated above unconditionally) — never in bricksBuffer_
    // itself, so an unwritten-but-allocated bricks buffer is already safely distinguishable
    // from a populated one at traversal time; no additional GPU-side flag is needed.
    //
    // Tiered-ESVO Inc2 M5 Task 11: TRANSFER_DST_BIT is REQUIRED here, not just STORAGE_BUFFER_BIT
    // -- UploadBrickPool's post-Compile residency grant (device->Upload -> BatchedUploader's
    // vkCmdCopyBuffer) targets this exact buffer, and a lazy false->true RequestBrickResidency
    // grant landing AFTER the first Compile (the real "residency arrives mid-flight while a ray
    // is crossing" case this milestone's live gate exercises for the first time — M4's own tests
    // only ever toggled residency BEFORE the first Compile/upload cycle) hit
    // VUID-vkCmdCopyBuffer-dstBuffer-00120 on real hardware with validation on: this buffer was
    // created host-visible/mapped-write-only, with no path for a later GPU-side copy into it.
    const bool populateBricks = residencyRequested_ && !concatenated_.bricks.empty();
    CreateHostBuffer(device, bricksSize,
        VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
        populateBricks ? concatenated_.bricks.data() : nullptr,
        bricksBuffer_, bricksMemory_, "octree bricks SSBO");
    brickPoolUploaded_ = populateBricks;
    if (brickPoolUploaded_) {
        Vixen::SVO::SetCommittedRegime(wholesaleAvailability_, Vixen::SVO::CellFootprintRegime::Surface);
        wholesaleAvailability_.readyMask =
            static_cast<uint32_t>(Vixen::SVO::WholesalePayload::ChannelPool) |
            static_cast<uint32_t>(Vixen::SVO::WholesalePayload::BrickLookup);
    }
    for (auto& cfg : concatenated_.configs) {
        cfg._tailPad[0] = wholesaleAvailability_.readyMask;
    }

    CreateHostBuffer(device, materialsSize,
        VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
        concatenated_.materials.empty() ? nullptr : concatenated_.materials.data(),
        materialsBuffer_, materialsMemory_, "octree materials SSBO");

    // Inc1 M3 Task 7: stamp brickResident into every octree's config so the shader's
    // leaf-hit existence check can distinguish "allocated but not populated" from
    // "fully uploaded" — hasBrick()/contourPointer alone cannot (M2's descriptor
    // pointer stays valid regardless of residency). Config bytes are re-uploaded
    // below this same Compile/Rematerialize call, so this always reflects the
    // brickPoolUploaded_ value just computed above -- UNLESS a caller already
    // stamped heterogeneous per-octree residency directly on the provided pool
    // (SetRecipePool, before this Compile) -- test_tier_crossing_lod_residency.cpp's
    // documented convention for driving one octree non-resident within an otherwise-
    // resident concatenated pool, since RequestBrickResidency is a whole-node flag
    // and structurally cannot express per-octree divergence. Detected by scanning for
    // any two configs that already disagree; if none disagree, every config is at
    // either its post-copy default or a prior uniform stamp, so the normal uniform
    // stamp applies exactly as before (zero behavior change for every ordinary
    // single-residency scene). brickPoolUploaded_==false is a hard hardware truth
    // (no bricks physically landed in bricksBuffer_ at all) and always wins --
    // heterogeneous-but-unuploaded configs are still forced to non-resident.
    bool residencyHeterogeneous = false;
    for (size_t i = 1; i < concatenated_.configs.size(); ++i) {
        if (Vixen::SVO::brickResidentOf(concatenated_.configs[i]) !=
            Vixen::SVO::brickResidentOf(concatenated_.configs[0])) {
            residencyHeterogeneous = true;
            break;
        }
    }
    if (!brickPoolUploaded_ || !residencyHeterogeneous) {
        for (auto& cfg : concatenated_.configs) {
            Vixen::SVO::setBrickResident(cfg, brickPoolUploaded_);
        }
    }
    // else: bricks are uploaded AND the caller's per-octree stamps already diverge
    // -- preserve them untouched (this is the ONLY branch that changes behavior).

    // The async shell was derived from an immutable source snapshot before this
    // generation's brick upload decision. Keep its compact configs' residency bits
    // aligned with the finalized source configs before CreateShellBuffers publishes
    // them into the render's config buffer.
    const size_t shellConfigCount = std::min(shellCache_.compact.configs.size(),
                                             concatenated_.configs.size());
    for (size_t i = 0; i < shellConfigCount; ++i) {
        Vixen::SVO::setBrickResident(
            shellCache_.compact.configs[i],
            Vixen::SVO::brickResidentOf(concatenated_.configs[i]));
        shellCache_.compact.configs[i]._tailPad[0] =
            concatenated_.configs[i]._tailPad[0];
    }

    // Config SSBO (binding 5, std430): one 432-byte OctreeConfig per octree.
    // ponytail: min 1 entry so the buffer is never zero-byte.
    //
    // Tiered-ESVO Inc2 M5 Task 11: also needs TRANSFER_DST_BIT, same reasoning as bricksBuffer_
    // above -- PollBrickUploadCompletion's phase-2 re-upload (device->Upload(...configBuffer_...),
    // stamping brickResident=1 config bytes once the brick copy lands) targets this buffer via
    // the same vkCmdCopyBuffer path and hit the identical VUID-vkCmdCopyBuffer-dstBuffer-00120
    // without it.
    //
    // B1 M4 A/B gate: also needs TRANSFER_SRC_BIT -- test_b1_occlusion_ab.cpp reads this buffer
    // back via vkCmdCopyBuffer (to patch traceBounds and cross-check the CPU cull mirror against
    // the real device config), which requires TRANSFER_SRC_BIT on the copy source
    // (VUID-vkCmdCopyBuffer-srcBuffer-00118). The node only exposes VkBuffer via
    // OCTREE_CONFIG_BUFFER (never the backing VkDeviceMemory), so a caller-side vkMapMemory
    // readback isn't possible -- a copy is the only externally-reachable path. This VUID silently
    // downgrades to a no-op instead of failing on WSL/Dozen's weaker validation, which is why the
    // gap surfaced only on native Windows/AMD (iterCounts read back all-zero from a copy whose
    // destination buffer was never actually written).
    const VkDeviceSize configSize =
        static_cast<VkDeviceSize>(std::max<uint32_t>(concatenated_.count, 1u)) *
        static_cast<VkDeviceSize>(sizeof(Vixen::SVO::OctreeConfig));
    CreateHostBuffer(device, configSize,
        VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
        concatenated_.configs.empty() ? nullptr : concatenated_.configs.data(),
        configBuffer_, configMemory_, "octree config SSBO");

    // Inc3 M2: Generic multi-channel pool buffer (binding 11) + brick-grid lookup (binding 12).
    // Pad to 1 byte when empty — binary/Procedural bodies leave channelPool empty;
    // the shader only reads these when OctreeConfig.formatId == FORMAT_STORED_SDF (1u).
    // S5: when the compact shell is the active render payload, the legacy
    // source pair remains descriptor-valid but no longer needs a wholesale
    // allocation. Keep the full source buffers for flag-off identity and for
    // non-shell paths; the shell pair owns the real shader-readable bytes.
    const bool shellReplacesSourcePair = wholesaleAdmissionEnabled_ &&
        !shellCache_.compact.channelPool.empty() &&
        !shellCache_.compact.brickGridLookup.empty();
    const VkDeviceSize sdfSize = shellReplacesSourcePair ? 1 :
        std::max<VkDeviceSize>(concatenated_.channelPool.size(), 1);
    const VkDeviceSize brickLookupSize = shellReplacesSourcePair ? 1 :
        std::max<VkDeviceSize>(concatenated_.brickGridLookup.size(), 1);

    // E23-S3: a mip-only wholesale leg keeps the mip payload populated, but the
    // fine pair is deliberately reserved without being copied. This removes the
    // legacy compile-time wholesale path from the admission transfer; the
    // descriptor remains valid because the destination still has its full size.
    const bool suppressFineWholesale = wholesaleAdmissionEnabled_ &&
        wholesaleAvailability_.committedRegime != Vixen::SVO::CellFootprintRegime::Surface;

    CreateHostBuffer(device, sdfSize,
        VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
        suppressFineWholesale || concatenated_.channelPool.empty() ? nullptr : concatenated_.channelPool.data(),
        sdfBuffer_, sdfMemory_, "channel pool SSBO");

    CreateHostBuffer(device, brickLookupSize,
        VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
        suppressFineWholesale || concatenated_.brickGridLookup.empty() ? nullptr : concatenated_.brickGridLookup.data(),
        brickLookupBuffer_, brickLookupMemory_, "brick-grid lookup SSBO");
    // Reuse the exact hashes from this immutable generation for both
    // residency and diagnostics.
    const auto poolHash = prepared.poolHash;
    const auto lookupHash = prepared.lookupHash;
    Vixen::SVO::RetainWholesalePayload(wholesaleAvailability_, Vixen::SVO::WholesalePayloadMask(),
        concatenated_.channelPool.size(), concatenated_.brickGridLookup.size(), poolHash, lookupHash);

    // Sparse-Mip ESVO LOD Inc1 M3: mip pool buffer (binding 13). Pad to 1 byte when empty
    // — a tree that was never mip-baked (ConcatenateSdf's plain, non-mip sibling) leaves
    // mipPool empty; the shader's readMipSample bounds-checks against mipPool.length()
    // and never reads past it.
    const VkDeviceSize mipPoolSize =
        std::max<VkDeviceSize>(concatenated_.mipPool.size(), 1);
    CreateHostBuffer(device, mipPoolSize,
        VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
        concatenated_.mipPool.empty() ? nullptr : concatenated_.mipPool.data(),
        mipPoolBuffer_, mipPoolMemory_, "mip pool SSBO");

    // Tiered-ESVO Inc2 M3: tier-crossing reference table buffer (binding 15). Pad to
    // 1 byte when empty — a scene with no tier-crossing leaves anywhere (the
    // overwhelming common case; M2's farBit==1 construction path is explicit opt-in)
    // leaves tierRefTable empty; the shader's traversal-restart bounds-checks against
    // tierRefTable.length() and never reads past it, exactly like mipPool above.
    // E24-S4: an unavailable table is represented by the one-byte placeholder.  The
    // traversal's bounds check then leaves far references unresolved, preserving the
    // parent mip fallback and any-hit no-occluder behavior; it must never see stale or
    // partially admitted tier records.
    const bool suppressTierRefTable = wholesaleAdmissionEnabled_ &&
        (wholesaleAvailability_.readyMask & static_cast<uint32_t>(Vixen::SVO::WholesalePayload::TierRefTable)) == 0u;
    const VkDeviceSize tierRefTableBytes = suppressTierRefTable ? 0u :
        concatenated_.tierRefTable.size() * sizeof(Vixen::SVO::TierRef);
    const VkDeviceSize tierRefTableSize =
        std::max<VkDeviceSize>(tierRefTableBytes, 1);
    CreateHostBuffer(device, tierRefTableSize,
        VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
        suppressTierRefTable || concatenated_.tierRefTable.empty() ? nullptr : concatenated_.tierRefTable.data(),
        tierRefTableBuffer_, tierRefTableMemory_, "tier-ref table SSBO");

    // Lazy-Procedural-Delta-Baseline Inc0 M6 Task 13: occupancy grid buffer (binding 16).
    // Pad to 1 byte when empty — a scene with no derivable procedural recipe occupancy
    // grids (no procedural recipes, or all non-whitelisted-opcode) leaves occupancyGrid_
    // empty; the shader's getRecipeOccupancyGrid switch only ever emits gridDim>0 cases
    // for recipes that HAD a grid, and treats gridDim==0 as "skip the fast-path," so it
    // never indexes into this buffer when it's the 1-byte placeholder.
    const VkDeviceSize occupancyGridSize =
        std::max<VkDeviceSize>(occupancyGrid_.size() * sizeof(float), 1);
    CreateHostBuffer(device, occupancyGridSize,
        VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
        occupancyGrid_.empty() ? nullptr : occupancyGrid_.data(),
        occupancyGridBuffer_, occupancyGridMemory_, "occupancy grid SSBO");
    occupancyGridCapacity_ = occupancyGridSize;

    // R631: the glyph outline payload is runtime data. Keeping it out of the generated GLSL
    // source prevents the driver from unrolling one large compile-time object per recipe.
    const VkDeviceSize glyphOutlineSize = std::max<VkDeviceSize>(
        glyphOutlineInstances_.size() * sizeof(Yeroket::Sdf::Kernels::GlyphOutlineInstance), 1);
    CreateHostBuffer(device, glyphOutlineSize,
        VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
        glyphOutlineInstances_.empty() ? nullptr : glyphOutlineInstances_.data(),
        glyphOutlineBuffer_, glyphOutlineMemory_, "glyph outline SSBO");
    const VkDeviceSize glyphOutlineFlatSize = std::max<VkDeviceSize>(
        glyphOutlineFlatWords_.size() * sizeof(std::uint32_t), 1);
    CreateHostBuffer(device, glyphOutlineFlatSize,
        VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
        glyphOutlineFlatWords_.empty() ? nullptr : glyphOutlineFlatWords_.data(),
        glyphOutlineFlatBuffer_, glyphOutlineFlatMemory_, "packed glyph outline SSBO");

    // E6-T2: charge every wholesale CreateHostBuffer call separately.  A
    // one-byte placeholder is still a known allocation and remains visible in
    // the ledger; it is not silently folded into the brick upload row.
    RecordWholeBufferUpload(static_cast<uint64_t>(nodesSize));
    RecordWholeBufferUpload(static_cast<uint64_t>(bricksSize));
    RecordWholeBufferUpload(static_cast<uint64_t>(materialsSize));
    RecordWholeBufferUpload(static_cast<uint64_t>(configSize));
    if (!suppressFineWholesale) {
        RecordWholeBufferUpload(static_cast<uint64_t>(sdfSize));
        RecordWholeBufferUpload(static_cast<uint64_t>(brickLookupSize));
    }
    RecordWholeBufferUpload(static_cast<uint64_t>(mipPoolSize));
    RecordWholeBufferUpload(static_cast<uint64_t>(tierRefTableSize));
    RecordWholeBufferUpload(static_cast<uint64_t>(occupancyGridSize));
    RecordWholeBufferUpload(static_cast<uint64_t>(glyphOutlineSize));
    RecordWholeBufferUpload(static_cast<uint64_t>(glyphOutlineFlatSize));

    NODE_LOG_INFO("[BodyOctreeSceneNode] Created octree buffers (nodes=" +
                  std::to_string(static_cast<uint64_t>(nodesSize)) + "B, bricks=" +
                  std::to_string(static_cast<uint64_t>(bricksSize)) + "B, materials=" +
                  std::to_string(static_cast<uint64_t>(materialsSize)) + "B, config=" +
                  std::to_string(static_cast<uint64_t>(configSize)) + "B, channelPool=" +
                  std::to_string(static_cast<uint64_t>(sdfSize)) + "B, brickLookup=" +
                  std::to_string(static_cast<uint64_t>(brickLookupSize)) + "B, mipPool=" +
                  std::to_string(static_cast<uint64_t>(mipPoolSize)) + "B, tierRefTable=" +
                  std::to_string(static_cast<uint64_t>(tierRefTableSize)) + "B, occupancyGrid=" +
        std::to_string(static_cast<uint64_t>(occupancyGridSize)) + "B, glyphOutline=" +
                  std::to_string(static_cast<uint64_t>(glyphOutlineSize)) + "B)");

    // Batch 10 (validator-requested cheap add): NODE_LOG_INFO above is disabled
    // by default for these nodes and its absence blocked settling the batch-9
    // question from artifacts. Mirror the mipPool size on the proven std::cout
    // channel (same route as VoxelGridNode's [FarField*] counters) so boot logs
    // record whether the mip pool is non-empty at all.
    std::cout << "[MipPoolSize] n=" << static_cast<uint64_t>(mipPoolSize) << std::endl;

    // W-BRICKMAP Slice 2 boot-data-variation theory test: hash the CPU-side finalized
    // octree/SDF data at the exact point it's uploaded (bytes above are copied verbatim
    // from these same vectors). Unconditional, INFO level — boot-time one-shot, cheap.
    {
        const uint64_t nodesHash  = Fnv1a64(concatenated_.nodes);
        const uint64_t configsHash = Fnv1a64(concatenated_.configs);
        char hexBuf[160];
        std::snprintf(hexBuf, sizeof(hexBuf),
            "[BrickDataHash] nodes=%016llx pool=%016llx lookup=%016llx configs=%016llx",
            static_cast<unsigned long long>(nodesHash),
            static_cast<unsigned long long>(poolHash),
            static_cast<unsigned long long>(lookupHash),
            static_cast<unsigned long long>(configsHash));
        // FIX 5: nodeLogger is disabled by default for this node (never SetEnabled(true) anywhere
        // in BuildRenderGraph, unlike deviceNode/provider/camera) -- NODE_LOG_INFO is therefore a
        // silent no-op for every line in this file. Emit straight to stdout instead, the same
        // channel mainLogger->Info(...) ultimately reaches (Logger::Log's terminalOutput path),
        // which every boot-log capture in the sweep tooling redirects to a file.
        std::cout << hexBuf << std::endl;
        std::cout << "[BrickDataHash] sizes: nodes=" << concatenated_.nodes.size() <<
                      "B pool=" << concatenated_.channelPool.size() <<
                      "B lookup=" << concatenated_.brickGridLookup.size() <<
                      "B configs=" << (concatenated_.configs.size() * sizeof(Vixen::SVO::OctreeConfig)) << "B" << std::endl;
    }

    // Surface-Shell ESVO buffers use the currently published CPU image. Initial
    // compile creates valid placeholders; the RunAsync producer supplies the first
    // compact pool, lookup, proxy list, and matching config at the safe point.
    CreateShellBuffers(device);

    // A newly-created buffer set is a new content generation. A lazy generation starts with
    // full dirty ranges; an eager generation was copied by CreateHostBuffer/CreateShellBuffers
    // already and is therefore marked consumed without entering the uploader.
    Vixen::SVO::BrickConfigDirtyRanges dirty;
    if (!brickPoolUploaded_) {
        if (!concatenated_.bricks.empty()) {
            dirty.bricks.push_back({0, concatenated_.bricks.size()});
        }
        const auto* activeConfigs = shellCache_.compact.configs.empty()
            ? &concatenated_.configs
            : &shellCache_.compact.configs;
        if (!activeConfigs->empty()) {
            dirty.configs.push_back({0, activeConfigs->size() * sizeof(Vixen::SVO::OctreeConfig)});
        }
    }
    ++brickConfigGeneration_;
    brickConfigUploadState_.Stage(brickConfigGeneration_, std::move(dirty));
    if (brickPoolUploaded_) {
        brickConfigUploadState_.MarkSubmitted(brickConfigGeneration_);
    }
}

// Makes one ring slot hold `bytes`. A slot that is too small is replaced by the smallest power of two that
// fits; its contents are lost and true is returned. The caller must know that no frame still reads the slot.
bool BodyOctreeSceneNode::EnsureStorageSlot(PerFrameResources& ring, VulkanDevice* device, uint32_t slot,
                                            VkDeviceSize bytes) {
    if (!ring.IsInitialized()) ring.Initialize(device, kRingSize);
    if (ring.GetUniformBuffer(slot) != VK_NULL_HANDLE && bytes <= ring.GetFrameData(slot).uniformBufferSize)
        return false;
    ring.CreateStorageBuffer(slot, std::bit_ceil(bytes));
    return true;
}

// Every per-instance stream of one ring slot holds the staged list; an empty list keeps one row, so the
// descriptors stay valid.
void BodyOctreeSceneNode::EnsureInstanceSlot(VulkanDevice* device, uint32_t slot) {
    const VkDeviceSize rows = std::max<size_t>(instances_.size(), 1u);
    materialDirty_.resize(kRingSize, true);
    materialDirtyRows_.resize(kRingSize, {0u, 0u});
    transformDirtyRows_.resize(kRingSize, {0u, 0u});
    const bool grown = EnsureStorageSlot(transformPerFrame_, device, slot,
                                         rows * sizeof(Vixen::SVO::BodyInstanceTransformGpu));
    if (EnsureStorageSlot(materialPerFrame_, device, slot, rows * sizeof(Vixen::SVO::BodyInstanceMaterialGpu)))
        materialDirty_[slot] = true;
    if (motionGuidesEnabled_)
        EnsureStorageSlot(motionPerFrame_, device, slot, rows * sizeof(Vixen::Gpu::BodyInstanceMotion));
    if (grown) {
        transformDirtyRows_[slot] = {0u, ~0u};
        NODE_LOG_INFO("[BodyOctreeSceneNode] Instance ring slot " + std::to_string(slot) + " now holds " +
                      std::to_string(transformPerFrame_.GetFrameData(slot).uniformBufferSize /
                                     sizeof(Vixen::SVO::BodyInstanceTransformGpu)) + " bodies");
    }
}

void BodyOctreeSceneNode::ReportLodBands() {
    const auto& bands = distanceLayout_->bands;
    const size_t rows = bands.size();
    ++lodBandReportFrame_;
    uint32_t histogram[kLodBandsPerRecipe] = {};
    uint32_t changed = 0;
    uint32_t firstChanged = ~0u;
    lastReportedBands_.resize(rows, ~0u);
    for (size_t i = 0; i < rows; ++i) {
        const uint32_t band = bands[i];
        ++histogram[band];
        if (lastReportedBands_[i] != ~0u && lastReportedBands_[i] != band) {
            ++changed;
            if (firstChanged == ~0u) firstChanged = static_cast<uint32_t>(i);
        }
        lastReportedBands_[i] = band;
    }
    // stdout: the load scenario's run log keeps it (node logs do not reach it).
    std::printf("[LOD_BANDS] report=%llu instances=%zu bands=%u/%u/%u/%u changed=%u first=%d\n",
                static_cast<unsigned long long>(lodBandReportFrame_), rows, histogram[0], histogram[1],
                histogram[2], histogram[3], changed, changed ? static_cast<int>(firstChanged) : -1);
    std::fflush(stdout);
}

void BodyOctreeSceneNode::Rematerialize(
    uint64_t executeFrame,
    Vixen::SVO::ConcatenatedOctrees pool,
    Vixen::SVO::ShellPool shell,
    std::vector<float> emitterRootPowers,
    const ShellGenerationMetrics& metrics) {
    const auto publishStart = std::chrono::steady_clock::now();
    VulkanDevice* device = GetDevice();
    if (!device) {
        NODE_LOG_ERROR("[BodyOctreeSceneNode] Rematerialize called with no device");
        return;
    }
    RetireOctreeBuffers();
    concatenated_ = std::move(pool);
    shellCache_ = std::move(shell);
    publishedEmitterRootPowers_ = std::move(emitterRootPowers);
    emitterTableDirty_ = true;
    octreesBuilt_ = true;

    // CreateOctreeBuffers allocates fresh handles and a config buffer for this exact
    // compact pool. Retired handles stay alive until completion, so an in-flight
    // frame can keep using the old generation while the new one becomes visible.
    CreateOctreeBuffers(device, metrics);
    published_ = nextPublishedGeneration_++;
    ++shellFullDeriveCount_;
    const double publishMs = std::chrono::duration<double, std::milli>(
        std::chrono::steady_clock::now() - publishStart).count();
    std::printf("[Rematerialize] bricks=%llu shell_bricks=%llu bytes=%llu ms=%.3f "
                "workers=%u derive_ms=%.3f producer_ms=%.3f\n",
        static_cast<unsigned long long>(metrics.bricks),
        static_cast<unsigned long long>(metrics.shellBricks),
        static_cast<unsigned long long>(metrics.bytes),
        publishMs, metrics.workers, metrics.deriveMs, metrics.producerMs);
    NODE_LOG_INFO("[BodyOctreeSceneNode] Rematerialize published generation " +
                  std::to_string(*published_) + " at execute frame " +
                  std::to_string(executeFrame));
}

BodyOctreeSceneNode::ShellGenerationPayload BodyOctreeSceneNode::BuildShellGenerationPayload(
    Vixen::SVO::ConcatenatedOctrees pool,
    uint32_t shellDilation,
    bool bakeNormals,
    uint32_t workerCount) {
    ShellGenerationPayload payload;
    const auto workerStart = std::chrono::steady_clock::now();
    // RecipePoolProducer completes RecipeBaker's mip and emitter-power-lane bakes
    // before this immutable pool reaches the generation payload.
    payload.emitterRootPowers = Vixen::SVO::EmitterRootPowers(pool);
    const auto deriveStart = std::chrono::steady_clock::now();
    payload.shell = DeriveShellCache(pool, shellDilation, bakeNormals, workerCount);
    const auto finished = std::chrono::steady_clock::now();

    uint64_t bricks = 0;
    for (uint32_t count : pool.brickCounts) bricks += count;
    uint64_t shellBricks = 0;
    for (const auto& perOctree : payload.shell.perOctree) shellBricks += perOctree.shellBrickCount;
    const uint64_t bytes = payload.shell.compact.channelPool.size() +
        payload.shell.compact.brickGridLookup.size() + payload.shell.compact.mipPool.size() +
        payload.shell.compact.mipAnisoPool.size() +
        payload.shell.compact.tierRefTable.size() * sizeof(Vixen::SVO::TierRef) +
        payload.shell.compact.configs.size() * sizeof(Vixen::SVO::OctreeConfig);
    const double deriveMs = std::chrono::duration<double, std::milli>(finished - deriveStart).count();
    const auto poolHash = Fnv1a64(pool.channelPool);
    const auto lookupHash = Fnv1a64(pool.brickGridLookup);
    const double producerMs = std::chrono::duration<double, std::milli>(
        std::chrono::steady_clock::now() - workerStart).count();
    payload.metrics = {bricks, shellBricks, bytes, workerCount, deriveMs, producerMs, poolHash, lookupHash};
    std::printf("[ShellDerive] bricks=%llu shell_bricks=%llu bytes=%llu ms=%.3f workers=%u\n",
        static_cast<unsigned long long>(bricks),
        static_cast<unsigned long long>(shellBricks),
        static_cast<unsigned long long>(bytes), deriveMs, workerCount);
    payload.pool = std::move(pool);
    return payload;
}

void BodyOctreeSceneNode::ScheduleShellGeneration() {
    if (!materializationRequested_ || shellGenerationJob_) return;

    auto* graph = GetOwningGraph();
    const uint32_t workers = graph
        ? graph->GetMainCacher().GetTaskExecutor().Profile().WorkerCount(
              Vixen::KernelDispatch::TaskLane::FrameCompute, 2u)
        : 1u;
    const uint64_t requestId = materializationRequestId_;

    auto poolProducer = std::move(requestedPoolProducer_);
    if (!poolProducer) {
        auto source = std::make_shared<Vixen::SVO::ConcatenatedOctrees>(concatenated_);
        poolProducer = [source] { return *source; };
    }

    auto payload = std::make_shared<ShellGenerationPayload>();
    const uint32_t dilation = shellDilation_;
    const bool bakeNormals = Vixen::Core::Env::Enabled("VIXEN_SHELL_NORMALS");
    const uint64_t owner = static_cast<uint64_t>(reinterpret_cast<std::uintptr_t>(this));
    const Vixen::KernelDispatch::TaskId taskId{owner == 0 ? 1u : owner,
                                                static_cast<uint32_t>(requestId)};
    auto produce = [payload, poolProducer = std::move(poolProducer), dilation,
                    bakeNormals, workers]() mutable {
        *payload = BodyOctreeSceneNode::BuildShellGenerationPayload(
            poolProducer(), dilation, bakeNormals, workers);
    };

    if (!graph) {
        // Graph-free callers (including standalone render fixtures) have no
        // executor. Keep their historical synchronous materialization behavior,
        // then send the completed payload through the normal publication path.
        produce();
        std::promise<Vixen::KernelDispatch::AsyncRunResult> completed;
        auto completion = completed.get_future();
        completed.set_value(Vixen::KernelDispatch::AsyncRunResult{true, {}});

        ShellGenerationJob job;
        job.requestId = requestId;
        job.payload = std::move(payload);
        job.completion = std::move(completion);
        shellGenerationJob_ = std::move(job);
        materializationRequested_ = false;
        return;
    }

    auto& executor = graph->GetMainCacher().GetTaskExecutor();
    Vixen::KernelDispatch::VirtualTask task;
    task.id = taskId;
    task.execute = std::move(produce);

    std::vector<Vixen::KernelDispatch::VirtualTask> tasks;
    tasks.push_back(std::move(task));
    std::vector<std::vector<Vixen::KernelDispatch::TaskId>> waves{{taskId}};
    ShellGenerationJob job;
    job.requestId = requestId;
    job.payload = std::move(payload);
    job.completion = executor.RunAsync(std::move(tasks), std::move(waves),
                                      static_cast<int>(workers));
    shellGenerationJob_ = std::move(job);
    materializationRequested_ = false;
}

bool BodyOctreeSceneNode::PollShellGeneration(uint64_t executeFrame) {
    if (!shellGenerationJob_ ||
        shellGenerationJob_->completion.wait_for(std::chrono::seconds(0)) != std::future_status::ready) {
        return false;
    }
    // Keep at most the published and one retiring GPU generation live. If an edit
    // finishes before the previous generation's in-flight frames retire, leave its
    // completed CPU payload queued and keep rendering the published generation.
    if (!pendingRetire_.empty()) {
        return false;
    }

    ShellGenerationJob job = std::move(*shellGenerationJob_);
    shellGenerationJob_.reset();
    const auto result = job.completion.get();
    if (!result.succeeded) {
        NODE_LOG_WARNING("[BodyOctreeSceneNode] Shell producer failed; keeping the published generation");
        for (const auto& error : result.errors) {
            NODE_LOG_WARNING("[BodyOctreeSceneNode] Shell producer error: " + error.message);
        }
        return false;
    }
    if (job.requestId != materializationRequestId_) {
        // An edit arrived while this immutable snapshot was being derived. Discard its
        // complete result and let the newest request use the producer on the next Execute.
        materializationRequested_ = true;
        return false;
    }

    Rematerialize(executeFrame, std::move(job.payload->pool),
                  std::move(job.payload->shell),
                  std::move(job.payload->emitterRootPowers), job.payload->metrics);
    return true;
}

// OOC R1: retire the current octree/shell/proxy GPU buffers and the RT acceleration structure
// into a generation stamped with the frame that last bound them, WITHOUT destroying any of them
// or waiting on the queue. The members are nulled so CreateOctreeBuffers/DestroyRtQueryTlas's
// callers build a fresh generation cleanly. This replaces the DestroyOctreeBuffers() +
// DestroyRtQueryTlas() + vkDeviceWaitIdle triad that Rematerialize used to run inline.
void BodyOctreeSceneNode::RetireOctreeBuffers() {
    RetiredBufferGeneration gen;
    gen.lastUse = LastSceneUse();
    gen.lastReader = lastBoundSlot_;

    const auto retire = [&gen](VkBuffer& buf, VkDeviceMemory& mem) {
        if (buf != VK_NULL_HANDLE || mem != VK_NULL_HANDLE) {
            gen.buffers.emplace_back(buf, mem);
        }
        buf = VK_NULL_HANDLE;
        mem = VK_NULL_HANDLE;
    };

    // Same buffer set DestroyOctreeBuffers frees, but retired instead of destroyed.
    retire(nodesBuffer_,         nodesMemory_);
    retire(bricksBuffer_,        bricksMemory_);
    retire(materialsBuffer_,     materialsMemory_);
    retire(configBuffer_,        configMemory_);
    retire(sdfBuffer_,           sdfMemory_);
    retire(brickLookupBuffer_,   brickLookupMemory_);
    retire(shellDataBuffer_,   shellDataMemory_);
    retire(shellLookupBuffer_, shellLookupMemory_);
    retire(proxyAabbBuffer_,   proxyAabbMemory_);
    shellDataCapacity_ = 0;
    shellLookupCapacity_ = 0;
    proxyAabbCapacity_ = 0;
    proxyAabbCount_ = 0;
    retire(mipPoolBuffer_,       mipPoolMemory_);
    retire(tierRefTableBuffer_,  tierRefTableMemory_);
    retire(occupancyGridBuffer_, occupancyGridMemory_);
    retire(glyphOutlineBuffer_,  glyphOutlineMemory_);
    retire(glyphOutlineFlatBuffer_, glyphOutlineFlatMemory_);

    // The ray-query structures hold their own copy of the boxes, so they do not refer to these
    // buffers. The next refresh compares every shape with the new generation and replaces only
    // the ones that differ.
    rtQueryTlasBuilt_ = false;

    if (!gen.buffers.empty() || !gen.accelStructures.empty() || !gen.allocations.empty()) {
        pendingRetire_.push_back(std::move(gen));
        ++retiredBufferGenerationCount_;
    }
}

void BodyOctreeSceneNode::DestroyRetired(VulkanDevice* device, RetiredBufferGeneration& gen) {
    const auto vkDestroyAS = device->fpDestroyAccelerationStructure;
    for (VkAccelerationStructureKHR as : gen.accelStructures) {
        if (vkDestroyAS && as != VK_NULL_HANDLE) vkDestroyAS(device->device, as, nullptr);
    }
    for (ResourceManagement::BufferAllocation& alloc : gen.allocations) {
        device->FreeBuffer(alloc);
    }
    for (auto& [buf, mem] : gen.buffers) {
        if (buf != VK_NULL_HANDLE) vkDestroyBuffer(device->device, buf, nullptr);
        if (mem != VK_NULL_HANDLE) vkFreeMemory(device->device, mem, nullptr);
    }
    gen = {};
}

QueueUse BodyOctreeSceneNode::LastSceneUse() {
    auto* device = GetDevice();
    auto* graph = GetOwningGraph();
    return device && graph ? graph->LastSubmittedUse(device->queue) : QueueUse{};
}

bool BodyOctreeSceneNode::ReadersDone(QueueUse use) {
    if (!use.value) return true;
    uint64_t reached = 0;
    const auto result = vkGetSemaphoreCounterValue(GetDevice()->device, use.semaphore, &reached);
    if (result != VK_SUCCESS) {
        GetOwningGraph()->ReportGpuFault("BodyOctreeSceneNode::ReadersDone", result);
        return false;
    }
    return reached >= use.value;
}

void BodyOctreeSceneNode::ReclaimRetiredBuffers() {
    VulkanDevice* device = GetDevice();
    if (!device) return;

    for (size_t i = 0; i < pendingRetire_.size();) {
        RetiredBufferGeneration& gen = pendingRetire_[i];
        if (gen.lastReader || !ReadersDone(gen.lastUse)) { ++i; continue; }
        if (gen.upload && !spareUpload_) spareUpload_ = std::move(gen.upload);
        DestroyRetired(device, gen);
        pendingRetire_.erase(pendingRetire_.begin() + static_cast<std::ptrdiff_t>(i));
        ++reclaimedBufferGenerationCount_;
    }
}

// ============================================================================
// Surface-Shell ESVO cache
// ============================================================================

void BodyOctreeSceneNode::SetShellThickness(uint32_t dilation) {
    const uint32_t clamped = dilation < 1u ? 1u : (dilation > 3u ? 3u : dilation);
    if (clamped != shellDilation_) {
        shellDilation_ = clamped;
        // A live node needs a fresh immutable shell generation. Keep the current
        // published pool visible while the producer derives the new dilation.
        // If another recipe/pool request is already staged, that producer will
        // observe the new shellDilation_ when it is scheduled instead.
        if (published_ && !recipeDirty_) {
            auto source = std::make_shared<Vixen::SVO::ConcatenatedOctrees>(concatenated_);
            requestedPoolProducer_ = [source] { return *source; };
            recipeDirty_ = true;
            materializationRequested_ = true;
            ++materializationRequestId_;
        }
        NODE_LOG_INFO("[BodyOctreeSceneNode] SetShellThickness: shellDilation=" +
                      std::to_string(shellDilation_));
    }
}

Vixen::SVO::ShellPool BodyOctreeSceneNode::DeriveShellCache(
    const Vixen::SVO::ConcatenatedOctrees& source,
    uint32_t shellDilation,
    bool bakeNormals,
    uint32_t workerCount) {
    if (source.count == 0u || source.channelPool.empty()) return {};
    Vixen::SVO::ShellDeriveParams params;
    params.shellDilation = shellDilation;
    params.bakeNormals = bakeNormals;
    params.workerCount = workerCount;
    auto shell = Vixen::SVO::DeriveShellPool(source, params);
    // Publish each grid followed by the compact slot -> source brick map.
    // A pick must still address the editable source after shell compaction.
    auto& grid = shell.compact.brickGridLookup;
    std::vector<uint8_t> packed;
    packed.reserve(grid.size());
    for (size_t i=0; i<shell.compact.configs.size(); ++i) {
        auto& config = shell.compact.configs[i];
        const size_t side = config.bricksPerAxis;
        const size_t start = size_t(config.brickLookupBase)*sizeof(uint32_t);
        const size_t end = start + side*side*side*sizeof(uint32_t);
        if (end > grid.size()) throw std::runtime_error("incomplete shell grid");
        config.brickLookupBase = uint32_t(packed.size()/sizeof(uint32_t));
        packed.insert(packed.end(), grid.begin()+start, grid.begin()+end);
        const auto& sourceIds = shell.perOctree[i].shellLookup;
        if (!sourceIds.empty()) {
            const auto* data = reinterpret_cast<const uint8_t*>(sourceIds.data());
            packed.insert(packed.end(), data, data + sourceIds.size()*sizeof(uint32_t));
        }
    }
    grid = std::move(packed);
    return shell;
}

void BodyOctreeSceneNode::CreateShellBuffers(VulkanDevice* device) {
    const Vixen::SVO::ShellPool& sp = shellCache_;

    // Compact pool (binding-11 replacement) — pad to 1 byte when empty so the
    // descriptor is always valid (binary/Procedural non-regression invariant).
    const VkDeviceSize dataSize =
        std::max<VkDeviceSize>(sp.compact.channelPool.size(), 1);
    const VkDeviceSize lookupSize =
        std::max<VkDeviceSize>(sp.compact.brickGridLookup.size(), 1);

    // Reuse is only possible when no generation is being replaced. Rematerialize
    // retires the old handles before reaching here, so a generation that may still
    // be referenced by an in-flight frame always gets fresh buffers.
    auto ensure = [&](VkBuffer& buf, VkDeviceMemory& mem, VkDeviceSize& cap,
                      VkDeviceSize needed, const void* data, size_t dataBytes,
                      const char* ctx) {
        if (buf != VK_NULL_HANDLE && cap >= needed) {
            // Reuse: re-map and overwrite in place (host-coherent).
            if (data && dataBytes > 0) {
                void* mapped = nullptr;
                if (vkMapMemory(device->device, mem, 0, dataBytes, 0, &mapped) == VK_SUCCESS) {
                    std::memcpy(mapped, data, dataBytes);
                    vkUnmapMemory(device->device, mem);
                }
            }
            return;
        }
        // Recreate at the new capacity.
        if (buf != VK_NULL_HANDLE) { vkDestroyBuffer(device->device, buf, nullptr); buf = VK_NULL_HANDLE; }
        if (mem != VK_NULL_HANDLE) { vkFreeMemory(device->device, mem, nullptr);    mem = VK_NULL_HANDLE; }
        CreateHostBuffer(device, needed, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                         (data && dataBytes > 0) ? data : nullptr, buf, mem, ctx);
        cap = needed;
        RecordWholeBufferUpload(static_cast<uint64_t>(needed));
    };

    const uint8_t emptyByte = 0u;
    ensure(shellDataBuffer_, shellDataMemory_, shellDataCapacity_,
           dataSize, sp.compact.channelPool.empty() ? &emptyByte : sp.compact.channelPool.data(),
           std::max<size_t>(sp.compact.channelPool.size(), 1u), "shell data SSBO");
    ensure(shellLookupBuffer_, shellLookupMemory_, shellLookupCapacity_,
           lookupSize, sp.compact.brickGridLookup.empty() ? &emptyByte : sp.compact.brickGridLookup.data(),
           std::max<size_t>(sp.compact.brickGridLookup.size(), 1u), "shell lookup SSBO");

    // Raster-proxy artifact: flatten the per-octree proxy AABB lists (template-
    // local space) into one contiguous SSBO for the proxy raster pre-pass. Value
    // edits never move a brick's box, so a revalidate re-upload rewrites identical
    // bytes; the flatten stays here (not just Create) so a future re-derive at a
    // new dilation/membership keeps slot content and capacity honest.
    std::vector<Vixen::SVO::ShellProxyAabb> flatProxies;
    {
        size_t proxyCount = 0;
        for (const auto& r : sp.perOctree) proxyCount += r.proxyAabbs.size();
        flatProxies.reserve(proxyCount);
        for (const auto& r : sp.perOctree)
            flatProxies.insert(flatProxies.end(), r.proxyAabbs.begin(), r.proxyAabbs.end());
    }
    const VkDeviceSize proxySize = std::max<VkDeviceSize>(
        flatProxies.size() * sizeof(Vixen::SVO::ShellProxyAabb), 1);
    proxyAabbCount_ = static_cast<uint32_t>(flatProxies.size());
    const void* proxyData = flatProxies.empty()
        ? static_cast<const void*>(&emptyByte)
        : static_cast<const void*>(flatProxies.data());
    ensure(proxyAabbBuffer_, proxyAabbMemory_, proxyAabbCapacity_,
           proxySize, proxyData,
           std::max<size_t>(flatProxies.size() * sizeof(Vixen::SVO::ShellProxyAabb), 1u),
           "shell proxy AABB SSBO");
    ++proxyAabbUploadCount_;

    // The render reads binding 5 (OCTREE_CONFIG_BUFFER) for poolBrickBase /
    // brickStrideFloats / bricksPerAxisSdf. The COMPACT pool re-packs bricks so its
    // per-octree poolBrickBase differs from the source; rewrite the config buffer to
    // the compact configs so binding-5 addressing matches the compact pool the
    // render now reads. (For a single-octree pool poolBrickBase is 0 in both, so
    // this is a no-op; it is the multi-octree correctness fix.)
    if (!sp.compact.configs.empty() && configBuffer_ != VK_NULL_HANDLE) {
        const VkDeviceSize cfgBytes =
            sp.compact.configs.size() * sizeof(Vixen::SVO::OctreeConfig);
        void* mapped = nullptr;
        if (vkMapMemory(device->device, configMemory_, 0, cfgBytes, 0, &mapped) == VK_SUCCESS) {
            std::memcpy(mapped, sp.compact.configs.data(), static_cast<size_t>(cfgBytes));
            vkUnmapMemory(device->device, configMemory_);
        }
    }
    size_t proxyCount = 0;
    for (const auto& r : sp.perOctree) proxyCount += r.proxyAabbs.size();
    NODE_LOG_INFO("[BodyOctreeSceneNode] Shell GPU generation created (data=" +
                  std::to_string(static_cast<uint64_t>(shellDataCapacity_)) + "B lookup=" +
                  std::to_string(static_cast<uint64_t>(shellLookupCapacity_)) + "B; proxyAabbs=" +
                  std::to_string(proxyCount) + " x32B)");
}

bool BodyOctreeSceneNode::UploadBrickPool() {
    VulkanDevice* device = GetDevice();
    if (!device) {
        NODE_LOG_ERROR("[BodyOctreeSceneNode] UploadBrickPool called with no device");
        return false;
    }
    if (!published_ && !concatenated_.channelPool.empty()) {
        // Keep Stored-SDF in mip-only mode until its compact shell/config tuple has
        // published. The first generation rebuild applies the current residency request.
        return false;
    }

    // De-residency (false): Inc1 §0 scope is per-tree binary "not requested"/"fully
    // uploaded" with no GPU-memory-reclaim requirement this increment (M4c's optional
    // concern, decided by M5's bandwidth measurement) — "stop requesting" is sufficient;
    // there is no brick data to un-write. Only handle the populate (true) direction here.
    if (!residencyRequested_ || concatenated_.bricks.empty()) {
        NODE_LOG_INFO("[BodyOctreeSceneNode] UploadBrickPool: no-op (residencyRequested_=" +
                      std::string(residencyRequested_ ? "true" : "false") + ", bricks=" +
                      std::to_string(concatenated_.bricks.size()) + "B)");
        return true;
    }
    if (brickPoolUploaded_) {
        NODE_LOG_INFO("[BodyOctreeSceneNode] UploadBrickPool: already uploaded, skipping");
        return true;
    }

    if (!brickConfigUploadState_.NeedsSubmission(brickConfigGeneration_)) {
        NODE_LOG_INFO("[BodyOctreeSceneNode] UploadBrickPool: generation " +
                      std::to_string(brickConfigGeneration_) + " already submitted, skipping");
        return true;
    }

    // Stamp the exact config view bound by the renderer. The ordered uploader records all brick
    // ranges first and all config ranges second, so resident=1 cannot become visible before the
    // preceding brick writes complete on the queue.
    auto* activeConfigs = Vixen::SVO::StampAndSelectActiveConfigs(concatenated_, shellCache_);
    const uint32_t readinessMask = wholesaleAdmissionEnabled_
        ? wholesaleAvailability_.pendingMask
        : Vixen::SVO::WholesalePayloadMask();
    for (auto& cfg : *activeConfigs) {
        cfg._tailPad[0] = readinessMask;
    }

    std::vector<ResourceManagement::BatchedUploader::UploadRequest> requests;
    requests.reserve(brickConfigUploadState_.pending.bricks.size() +
                     brickConfigUploadState_.pending.configs.size());
    const auto appendRequests = [&requests](
        const std::vector<Vixen::SVO::BrickConfigByteRange>& ranges,
        const std::uint8_t* source,
        VkBuffer destination) {
        for (const auto& range : ranges) {
            requests.push_back({source + range.offset,
                                static_cast<VkDeviceSize>(range.size),
                                destination,
                                static_cast<VkDeviceSize>(range.offset)});
        }
    };
    appendRequests(brickConfigUploadState_.pending.bricks,
                   concatenated_.bricks.data(), bricksBuffer_);
    appendRequests(brickConfigUploadState_.pending.configs,
                   reinterpret_cast<const std::uint8_t*>(activeConfigs->data()), configBuffer_);

    const auto handle = device->UploadOrdered(requests);
    if (handle == ResourceManagement::InvalidUploadHandle) {
        NODE_LOG_ERROR("[BodyOctreeSceneNode] UploadBrickPool: ordered brick/config staging failed");
        return false;
    }

    uint64_t uploadedBrickBytes = 0;
    for (const auto& range : brickConfigUploadState_.pending.bricks) {
        uploadedBrickBytes += range.size;
    }
    // T-042: one non-blocking submission for both payloads. The command buffer records the brick
    // copies before the resident-config copies, moving the invariant into queue ordering.
    device->FlushUploads();
    pendingBrickUploadHandle_ = handle;
    brickConfigUploadState_.MarkSubmitted(brickConfigGeneration_);
    ++wholesalePairTransferCount_;

    const VkDeviceSize size = static_cast<VkDeviceSize>(concatenated_.bricks.size());
    RecordBrickPoolUpload(static_cast<uint64_t>(size));

    // Inc1 M4 Task 6b: first-ever queue is "boot", every later one (a residency toggle) is
    // "steady-state". brickPoolUploaded_ hasn't flipped true yet at this point (that happens
    // in PollBrickUploadCompletion once the GPU-side copy lands), so bootBytesUploaded_==0
    // is exactly "boot upload never queued".
    if (!bootUploadRecorded_) {
        bootBytesUploaded_ += static_cast<uint64_t>(size);
        bootUploadRecorded_ = true;
    } else {
        steadyStateBytesUploaded_ += static_cast<uint64_t>(size);
    }

    NODE_LOG_INFO("[BodyOctreeSceneNode] UploadBrickPool: queued " +
                  std::to_string(uploadedBrickBytes) + "B bricks + " +
                  std::to_string(static_cast<uint64_t>(activeConfigs->size() * sizeof(Vixen::SVO::OctreeConfig))) +
                  "B config via one ordered BatchedUploader submission (async)");
    return true;
}

void BodyOctreeSceneNode::PublishWholesaleReuse() {
    VulkanDevice* device = GetDevice();
    if (!device) return;
    lastWholesaleReusableBytes_ = wholesaleAvailability_.reusablePopulatedBytes;
    auto* activeConfigs = Vixen::SVO::StampAndSelectActiveConfigs(concatenated_, shellCache_);
    for (auto& cfg : *activeConfigs) cfg._tailPad[0] = Vixen::SVO::WholesalePayloadMask();
    const VkDeviceSize configSize = static_cast<VkDeviceSize>(activeConfigs->size()) * sizeof(Vixen::SVO::OctreeConfig);
    if (configSize == 0) return;
    const auto handle = device->Upload(activeConfigs->data(), configSize, configBuffer_, 0);
    if (handle == ResourceManagement::InvalidUploadHandle) return;
    device->FlushUploads();
    wholesaleAvailability_.readyMask = Vixen::SVO::WholesalePayloadMask();
    wholesaleAvailability_.pendingMask = 0u;
    wholesaleAvailability_.reusablePopulatedBytes = 0u;
    NODE_LOG_INFO("[WholesaleAvailability] reused retained channelPool+brickLookup; transfer_count=" +
                  std::to_string(wholesalePairTransferCount_));
}

void BodyOctreeSceneNode::RecordWholeBufferUpload(uint64_t bytes) {
    uploadLedger_.push_back(UploadLedgerEntry{
        UINT32_MAX, kWholePayloadLevel, bytes, 1u, true});
    // Diagnostics must not throw after publication has installed the new handles.
    std::fprintf(stdout, "[UploadLedger] body=whole-buffer level=whole-buffer-payload bytes=%llu events=1\n",
                 static_cast<unsigned long long>(bytes));
    if (!bootUploadRecorded_) {
        bootBytesUploaded_ += bytes;
    } else {
        steadyStateBytesUploaded_ += bytes;
    }
}

void BodyOctreeSceneNode::RecordBrickPoolUpload(uint64_t bytes) {
    // Serialized metadata exposes per-octree brick counts, but not a reliable
    // per-level histogram. Attribute each segment to the explicit whole-payload
    // bucket instead of fabricating level attribution.
    uint64_t accounted = 0;
    for (uint32_t body = 0; body < concatenated_.brickCounts.size(); ++body) {
        const uint64_t remaining = bytes - std::min(bytes, accounted);
        const uint64_t bodyBytes = std::min<uint64_t>(
            remaining,
            static_cast<uint64_t>(concatenated_.brickCounts[body]) *
                static_cast<uint64_t>(Vixen::SVO::SerializedOctree::kBrickStrideBytes));
        if (bodyBytes == 0) continue;
        uploadLedger_.push_back(UploadLedgerEntry{
            body, kWholePayloadLevel, bodyBytes, 1u, true});
        std::cout << "[UploadLedger] body=" << body
                  << " level=whole-brick-payload bytes=" << bodyBytes
                  << " events=1" << std::endl;
        accounted += bodyBytes;
    }
    if (accounted < bytes) {
        uploadLedger_.push_back(UploadLedgerEntry{
            UINT32_MAX, kWholePayloadLevel, bytes - accounted, 1u, true});
        std::cout << "[UploadLedger] body=whole-buffer level=whole-brick-payload bytes="
                  << (bytes - accounted) << " events=1" << std::endl;
    }
}

void BodyOctreeSceneNode::PollBrickUploadCompletion() {
    VulkanDevice* device = GetDevice();
    if (!device) {
        return;
    }

    // The ordered batch contains all brick ranges first and all resident-config ranges second.
    // One completion handle therefore proves both copies are visible; no CPU-side phase 2 or
    // second flush is needed.
    if (pendingBrickUploadHandle_ != ResourceManagement::InvalidUploadHandle) {
        if (!device->IsUploadComplete(pendingBrickUploadHandle_)) {
            return;  // still in flight — check again next frame
        }
        pendingBrickUploadHandle_ = ResourceManagement::InvalidUploadHandle;
        brickPoolUploaded_ = true;
        Vixen::SVO::PublishWholesaleReady(wholesaleAvailability_);
        NODE_LOG_INFO("[BodyOctreeSceneNode] PollBrickUploadCompletion: ordered brick+config submission visible on GPU");
    }
}

void BodyOctreeSceneNode::DestroyOctreeBuffers() {
    if (!GetDevice()) return;
    VkDevice vkDevice = GetDevice()->device;

    auto destroy = [&](VkBuffer& buf, VkDeviceMemory& mem) {
        if (buf != VK_NULL_HANDLE) { vkDestroyBuffer(vkDevice, buf, nullptr); buf = VK_NULL_HANDLE; }
        if (mem != VK_NULL_HANDLE) { vkFreeMemory(vkDevice, mem, nullptr);    mem = VK_NULL_HANDLE; }
    };

    destroy(nodesBuffer_,         nodesMemory_);
    destroy(bricksBuffer_,        bricksMemory_);
    destroy(materialsBuffer_,     materialsMemory_);
    destroy(configBuffer_,        configMemory_);
    destroy(sdfBuffer_,           sdfMemory_);         // Inc2 M3
    destroy(brickLookupBuffer_,   brickLookupMemory_); // Inc2 M3
    // Surface-Shell ESVO cache for the currently published generation.
    destroy(shellDataBuffer_,   shellDataMemory_);
    destroy(shellLookupBuffer_, shellLookupMemory_);
    destroy(proxyAabbBuffer_,   proxyAabbMemory_);
    shellDataCapacity_ = 0;
    shellLookupCapacity_ = 0;
    proxyAabbCapacity_ = 0;
    proxyAabbCount_ = 0;
    destroy(mipPoolBuffer_,       mipPoolMemory_);      // Inc1 M3
    destroy(tierRefTableBuffer_,  tierRefTableMemory_); // Tiered-ESVO Inc2 M3
    destroy(occupancyGridBuffer_, occupancyGridMemory_); // Lazy-Procedural-Delta-Baseline Inc0 M6 Task 13
    destroy(glyphOutlineBuffer_,  glyphOutlineMemory_);  // R631
    destroy(glyphOutlineFlatBuffer_, glyphOutlineFlatMemory_); // R768
}

// Command buffers of one refresh. R715: each build rides the graph's submission stream instead of
// submit plus wait idle. A command buffer (and a BLAS's scratch) is released once the queue
// timeline reaches it; queue order plus the barriers recorded in the TLAS command order the TLAS
// after every BLAS and every later frame read after the TLAS.
struct BodyOctreeSceneNode::RtQueryBuildCommands {
    BodyOctreeSceneNode& node;
    VkDevice device;
    uint32_t queueFamily;
    VkCommandPool pool = VK_NULL_HANDLE;

    RtQueryBuildCommands(BodyOctreeSceneNode& owner, VkDevice vkDevice, uint32_t family)
        : node(owner), device(vkDevice), queueFamily(family) {}
    RtQueryBuildCommands(const RtQueryBuildCommands&) = delete;
    RtQueryBuildCommands& operator=(const RtQueryBuildCommands&) = delete;
    // The pool goes after everything issued so far, on the failure path too.
    ~RtQueryBuildCommands() {
        if (pool == VK_NULL_HANDLE) return;
        (void)node.GetOwningGraph()->ReleaseAfterIssued(
            &node, [vkDevice = device, buildPool = pool] { vkDestroyCommandPool(vkDevice, buildPool, nullptr); });
    }

    VkCommandBuffer Begin() {
        if (pool == VK_NULL_HANDLE) {
            VkCommandPoolCreateInfo poolInfo{};
            poolInfo.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
            poolInfo.flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT;
            poolInfo.queueFamilyIndex = queueFamily;
            VK_CHECK_THROW(vkCreateCommandPool(device, &poolInfo, nullptr, &pool),
                "[BodyOctreeSceneNode] ray-query build: vkCreateCommandPool failed");
        }
        VkCommandBufferAllocateInfo allocInfo{};
        allocInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
        allocInfo.commandPool = pool;
        allocInfo.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        allocInfo.commandBufferCount = 1;
        VkCommandBuffer cmd = VK_NULL_HANDLE;
        VK_CHECK_THROW(vkAllocateCommandBuffers(device, &allocInfo, &cmd),
            "[BodyOctreeSceneNode] ray-query build: vkAllocateCommandBuffers failed");
        VkCommandBufferBeginInfo beginInfo{};
        beginInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        beginInfo.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        vkBeginCommandBuffer(cmd, &beginInfo);
        return cmd;
    }

    void Submit(VkCommandBuffer cmd, std::function<void()> release) { Submit(pool, cmd, std::move(release)); }
    void Submit(VkCommandPool from, VkCommandBuffer cmd, std::function<void()> release) {
        vkEndCommandBuffer(cmd);
        VK_CHECK_THROW(node.GetOwningGraph()->SubmitOneShot(&node, from, cmd, std::move(release)),
            "[BodyOctreeSceneNode] ray-query build: vkQueueSubmit failed");
    }

    // The last submit of a refresh takes the pool with it, which saves the marker submit above.
    void SubmitLast(VkCommandBuffer cmd) {
        const VkCommandPool last = std::exchange(pool, VK_NULL_HANDLE);
        Submit(last, cmd, [vkDevice = device, last] { vkDestroyCommandPool(vkDevice, last, nullptr); });
    }
};

// ============================================================================
// W-RTQUERY Slice A: per-brick-AABB TLAS for the ray_query traversal backend
// ============================================================================
// Hand-rolled (see BodyOctreeSceneNode.h's field comment for why this doesn't route
// through CashSystem::AccelerationStructureCacher -- that cacher builds ONE BLAS from
// a single VoxelAABBData blob + ONE single-instance TLAS; this needs one BLAS PER
// OCTREE (each with its own per-brick AABB set, read from concatenated_.brickGridLookup)
// plus one TLAS with one instance PER BODYOCTREESCENENODE INSTANCE, each carrying its
// own local-to-world transform and instanceCustomIndex = instance index -- shaped
// differently enough from the cacher's single-instance contract that reusing it would
// mean bending the cacher's API, not the AS build itself). Mirrors
// AccelerationStructureCacher::BuildBLAS/BuildTLAS's Vulkan call sequence verbatim
// with graph-ordered submissions and deferred command pool retirement.
void BodyOctreeSceneNode::EnsureRtQueryTlasBuilt(VulkanDevice* device) {
    const RtLightingMode rtLightingMode = ParseRtLightingMode();
    if (rtLightingMode == RtLightingMode::Off) {
        return;
    }

    // The graph's RayQueryLighting composite is the single selection authority.
    // Personalized builds discard the unsupported BLAS/TLAS implementation body;
    // full builds select it at runtime from the live device graph.
    Vixen::WithConfiguredOptionalPath<Vixen::BuildCapabilityId::RayQueryLighting>(
        device->GetCapabilityGraph(), true,
        [&] {

    // Rebuild only when the source geometry or instance transform/order epoch has
    // changed. Counts remain diagnostic, not the lifecycle key.
    if (rtQueryTlasBuilt_ &&
        rtQueryTlasBuiltForInstanceCount_ == instanceCount_ &&
        rtQueryTlasBuiltForOctreeCount_   == concatenated_.count &&
        rtQueryTlasBuiltForGeometryEpoch_ == rtQueryGeometryEpoch_ &&
        rtQueryTlasBuiltForInstanceEpoch_ == rtQueryInstanceEpoch_) {
        return;
    }

    if (!device->fpCreateAccelerationStructure || !device->fpGetAccelerationStructureBuildSizes ||
        !device->fpCmdBuildAccelerationStructures || !device->fpGetAccelerationStructureDeviceAddress) {
        NODE_LOG_WARNING("[BodyOctreeSceneNode] RayQueryLighting: RT function pointers "
                          "failed to resolve despite CapabilityGraph selection -- using DDA twin");
        return;
    }

    RtQueryBuildCommands commands{*this, device->device, device->graphicsQueueIndex};
    const bool shapesCurrent = rtQueryTlasBuilt_ &&
        rtQueryTlasBuiltForOctreeCount_   == concatenated_.count &&
        rtQueryTlasBuiltForGeometryEpoch_ == rtQueryGeometryEpoch_;
    const bool shapesChanged = !shapesCurrent && RefreshRtQueryBlas(device, commands);
    std::vector<VkAccelerationStructureInstanceKHR> records = CollectRtQueryInstances();
    const bool sameRecords = !rtQueryTlasSlots_.empty() && [&] {
        const auto& built = rtQueryTlasSlots_[rtQueryTlasCurrent_].instances;
        return built.size() == records.size() &&
            (records.empty() || std::memcmp(built.data(), records.data(),
                                            records.size() * sizeof(records[0])) == 0);
    }();
    if (shapesChanged || !sameRecords) BuildRtQueryTlas(device, commands, std::move(records));

    rtQueryTlasBuilt_ = true;
    rtQueryTlasBuiltForInstanceCount_ = instanceCount_;
    rtQueryTlasBuiltForOctreeCount_   = concatenated_.count;
    rtQueryTlasBuiltForGeometryEpoch_ = rtQueryGeometryEpoch_;
    rtQueryTlasBuiltForInstanceEpoch_ = rtQueryInstanceEpoch_;
        },
        [&] {
            if (rtLightingMode == RtLightingMode::Force) {
                throw std::runtime_error(
                    "render_path_settings.rt_lighting=force requested, but CapabilityGraph has no RayQueryLighting capability");
            }
            static bool warnedOnce = false;
            if (!warnedOnce) {
                warnedOnce = true;
                NODE_LOG_WARNING("[BodyOctreeSceneNode] RayQueryLighting unavailable -- "
                                  "using the permanent composed-DDA shadow twin");
            }
        });
}

bool BodyOctreeSceneNode::RefreshRtQueryBlas(VulkanDevice* device, RtQueryBuildCommands& commands) {
    const auto buildBlas = [&](RtQueryBlas& blas, const char* label) {
        const VkDeviceSize boxBytes = blas.boxes.size() * sizeof(VkAabbPositionsKHR);
        CreateDeviceAddressBuffer(device, boxBytes,
            VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR,
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
            blas.aabbAllocation, label);
        void* mapped = device->MapBuffer(blas.aabbAllocation);
        if (!mapped) throw std::runtime_error("[BodyOctreeSceneNode] failed to map tracked RT AABBs");
        std::memcpy(mapped, blas.boxes.data(), boxBytes);
        device->UnmapBuffer(blas.aabbAllocation);

        VkAccelerationStructureGeometryAabbsDataKHR aabbsData{};
        aabbsData.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_AABBS_DATA_KHR;
        aabbsData.data.deviceAddress = blas.aabbAllocation.deviceAddress != 0
            ? blas.aabbAllocation.deviceAddress
            : GetBufferDeviceAddress(device, blas.aabbAllocation.buffer);
        aabbsData.stride = sizeof(VkAabbPositionsKHR);
        VkAccelerationStructureGeometryKHR geometry{};
        geometry.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR;
        geometry.geometryType = VK_GEOMETRY_TYPE_AABBS_KHR;
        geometry.flags = VK_GEOMETRY_OPAQUE_BIT_KHR;
        geometry.geometry.aabbs = aabbsData;
        VkAccelerationStructureBuildGeometryInfoKHR buildInfo{};
        buildInfo.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR;
        buildInfo.type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR;
        buildInfo.flags = VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR;
        buildInfo.mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR;
        buildInfo.geometryCount = 1;
        buildInfo.pGeometries = &geometry;
        const uint32_t primitiveCount = static_cast<uint32_t>(blas.boxes.size());
        VkAccelerationStructureBuildSizesInfoKHR sizeInfo{};
        sizeInfo.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR;
        device->fpGetAccelerationStructureBuildSizes(device->device,
            VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR, &buildInfo, &primitiveCount, &sizeInfo);
        CreateDeviceAddressBuffer(device, sizeInfo.accelerationStructureSize,
            VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR,
            VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, blas.asAllocation, label);
        ResourceManagement::BufferAllocation scratchAllocation;
        CreateDeviceAddressBuffer(device, sizeInfo.buildScratchSize,
            VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
            scratchAllocation, "RTAccelStructures BLAS scratch");
        VkAccelerationStructureCreateInfoKHR createInfo{};
        createInfo.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR;
        createInfo.buffer = blas.asAllocation.buffer;
        createInfo.size = sizeInfo.accelerationStructureSize;
        createInfo.type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR;
        VK_CHECK_THROW(device->fpCreateAccelerationStructure(device->device, &createInfo, nullptr, &blas.handle),
            "[BodyOctreeSceneNode] vkCreateAccelerationStructureKHR (BLAS) failed");
        buildInfo.dstAccelerationStructure = blas.handle;
        buildInfo.scratchData.deviceAddress = scratchAllocation.deviceAddress != 0
            ? scratchAllocation.deviceAddress
            : GetBufferDeviceAddress(device, scratchAllocation.buffer);
        VkAccelerationStructureBuildRangeInfoKHR rangeInfo{};
        rangeInfo.primitiveCount = primitiveCount;
        const VkAccelerationStructureBuildRangeInfoKHR* pRangeInfo = &rangeInfo;
        VkCommandBuffer cmd = commands.Begin();
        device->fpCmdBuildAccelerationStructures(cmd, 1, &buildInfo, &pRangeInfo);
        commands.Submit(cmd, [device, scratchAllocation]() mutable { device->FreeBuffer(scratchAllocation); });
        ++rtQueryBuildCounts_.blas;
        VkAccelerationStructureDeviceAddressInfoKHR addrInfo{};
        addrInfo.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_DEVICE_ADDRESS_INFO_KHR;
        addrInfo.accelerationStructure = blas.handle;
        blas.deviceAddress = device->fpGetAccelerationStructureDeviceAddress(device->device, &addrInfo);
    };

    // Replaced structures stay alive until the frames that could read them have completed.
    RetiredBufferGeneration retired;
    retired.lastUse = LastSceneUse();
    retired.lastReader = lastBoundSlot_;
    bool changed = false;
    const auto retire = [&](RtQueryBlas& blas) {
        if (blas.handle == VK_NULL_HANDLE) return;
        retired.accelStructures.push_back(blas.handle);
        retired.allocations.push_back(blas.asAllocation);
        retired.allocations.push_back(blas.aabbAllocation);
        blas = {};
        changed = true;
    };
    // The proxy base is per-instance metadata: a shape that only moved in the flat list is kept.
    const auto refresh = [&](RtQueryBlas& blas, std::vector<VkAabbPositionsKHR> boxes,
                             uint32_t proxyBase, const char* label) {
        const bool same = blas.handle != VK_NULL_HANDLE && blas.boxes.size() == boxes.size() &&
            std::memcmp(blas.boxes.data(), boxes.data(), boxes.size() * sizeof(VkAabbPositionsKHR)) == 0;
        if (!same) {
            retire(blas);
            blas.boxes = std::move(boxes);
            if (!blas.boxes.empty()) {
                buildBlas(blas, label);
                changed = true;
            }
        }
        blas.proxyBase = proxyBase;
        blas.proxyCount = static_cast<uint32_t>(blas.boxes.size());
    };
    const auto toBox = [](const float (&minLocal)[3], const float (&maxLocal)[3]) {
        return VkAabbPositionsKHR{minLocal[0], minLocal[1], minLocal[2],
                                  maxLocal[0], maxLocal[1], maxLocal[2]};
    };

    // --- Per-octree BLAS: the compact shell proxy AABBs, in octree-local [0,1]^3 space ---
    // Primitive order is deliberately the shell slot order emitted by ShellDerive. The
    // shader uses the primitive index to address the same compact ChannelPool slot.
    for (size_t oi = concatenated_.count; oi < rtQueryBlas_.size(); ++oi) retire(rtQueryBlas_[oi]);
    rtQueryBlas_.resize(concatenated_.count);
    uint32_t proxyBase = 0u;
    for (uint32_t oi = 0; oi < concatenated_.count; ++oi) {
        std::vector<VkAabbPositionsKHR> boxes;  // stays empty for an octree without a shell proxy set
        if (oi < shellCache_.perOctree.size()) {
            const auto& proxies = shellCache_.perOctree[oi].proxyAabbs;
            boxes.reserve(proxies.size());
            for (const auto& proxy : proxies) boxes.push_back(toBox(proxy.minLocal, proxy.maxLocal));
        }
        refresh(rtQueryBlas_[oi], std::move(boxes), proxyBase, "RTAccelStructures BLAS");
        proxyBase += rtQueryBlas_[oi].proxyCount;
    }

    if (!retired.accelStructures.empty()) {
        pendingRetire_.push_back(std::move(retired));
        ++retiredBufferGenerationCount_;
    }

    return changed;
}

// One record per drawable body instance. The instance owns the parent localToWorld affine; the
// octree config contributes the child localToWorld. Compose parent x child exactly once.
std::vector<VkAccelerationStructureInstanceKHR> BodyOctreeSceneNode::CollectRtQueryInstances() const {
    std::vector<VkAccelerationStructureInstanceKHR> records;
    records.reserve(instances_.size());
    for (uint32_t ii = 0; ii < static_cast<uint32_t>(instances_.size()); ++ii) {
        const Vixen::SVO::BodyInstanceGpu& inst = instances_[ii];
        const RtQueryBlas* sourceBlas = nullptr;
        Vixen::SVO::Affine3x4Gpu localToWorld{};
        if (inst.material.providerKind == 0u) {
            const uint32_t oi = inst.material.octreeIndex;
            if (oi >= rtQueryBlas_.size() || rtQueryBlas_[oi].handle == VK_NULL_HANDLE) {
                continue;  // no brick occupied this octree (or index out of range)
            }
            sourceBlas = &rtQueryBlas_[oi];
            localToWorld = Vixen::SVO::ComposeAffine(
                inst.transform.localToWorld,
                Vixen::SVO::ToAffine3x4(concatenated_.configs[oi].localToWorld));
        } else {
            continue;
        }

        VkAccelerationStructureInstanceKHR vkInst{};
        // Keep the explicit parent x child affine and copy its 3x4 rows as-is.
        vkInst.transform = ToVkTransformMatrix(localToWorld);
        // A ray-query shader reads two 24-bit numbers per instance, so both records are found
        // without a second metadata buffer: the custom index is the body-instance index, and the
        // binding-table offset is the shape's first proxy box. No trace-rays pipeline uses this
        // TLAS, so the offset never selects a hit shader. RayQueryTraversal.glsl reads both.
        constexpr uint32_t kMaxInstanceMetadata = 0xFFFFFFu;
        if (ii > kMaxInstanceMetadata || sourceBlas->proxyBase > kMaxInstanceMetadata) {
            throw std::runtime_error(
                "[BodyOctreeSceneNode] RTAccelStructures instance or proxy index exceeds the 24 bits of VkAccelerationStructureInstanceKHR");
        }
        vkInst.instanceCustomIndex = ii;
        vkInst.mask = 0xFF;
        vkInst.instanceShaderBindingTableRecordOffset = sourceBlas->proxyBase;
        vkInst.flags = VK_GEOMETRY_INSTANCE_TRIANGLE_FACING_CULL_DISABLE_BIT_KHR;
        vkInst.accelerationStructureReference = sourceBlas->deviceAddress;
        records.push_back(vkInst);
    }
    return records;
}

void BodyOctreeSceneNode::BuildRtQueryTlas(
    VulkanDevice* device, RtQueryBuildCommands& commands,
    std::vector<VkAccelerationStructureInstanceKHR> instances) {
    // Keep the published handle intact until a replacement is built.
    size_t slotIndex = 0;
    while (slotIndex < rtQueryTlasSlots_.size() &&
           ((rtQueryTlasBuilt_ && slotIndex == rtQueryTlasCurrent_) ||
            rtQueryTlasSlots_[slotIndex].lastReader ||
            !ReadersDone(rtQueryTlasSlots_[slotIndex].lastUse))) {
        ++slotIndex;
    }
    if (slotIndex == rtQueryTlasSlots_.size()) rtQueryTlasSlots_.emplace_back();
    RtQueryTlas& slot = rtQueryTlasSlots_[slotIndex];

    // No Stored-SDF instance (an empty or all-procedural scene) still gets a TLAS:
    // rtQueryTlas is statically used by the ray-query shaders, and a null handle is an
    // invalid descriptor without nullDescriptor. Zero primitives means no ray-query hits.
    const uint32_t instanceCount = static_cast<uint32_t>(instances.size());
    const bool grow = slot.handle == VK_NULL_HANDLE || slot.capacity < instanceCount;
    const uint32_t capacity = grow ? std::bit_ceil(std::max(instanceCount, 1u)) : slot.capacity;
    if (grow) {
        RetiredBufferGeneration outgrown;
        outgrown.accelStructures.push_back(slot.handle);
        outgrown.allocations = {slot.asAllocation, slot.scratchAllocation, slot.instanceAllocation};
        DestroyRetired(device, outgrown);
        slot = {};
        CreateDeviceAddressBuffer(device,
            static_cast<VkDeviceSize>(capacity) * sizeof(VkAccelerationStructureInstanceKHR),
            VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR,
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
            slot.instanceAllocation, "RTAccelStructures TLAS instances");
    }
    void* mapped = device->MapBuffer(slot.instanceAllocation);
    if (!mapped) throw std::runtime_error("[BodyOctreeSceneNode] failed to map tracked TLAS instances");
    if (!instances.empty()) std::memcpy(mapped, instances.data(), instances.size() * sizeof(instances[0]));
    device->UnmapBuffer(slot.instanceAllocation);

    VkAccelerationStructureGeometryInstancesDataKHR instancesData{};
    instancesData.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_INSTANCES_DATA_KHR;
    instancesData.data.deviceAddress = slot.instanceAllocation.deviceAddress != 0
        ? slot.instanceAllocation.deviceAddress
        : GetBufferDeviceAddress(device, slot.instanceAllocation.buffer);
    VkAccelerationStructureGeometryKHR geometry{};
    geometry.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR;
    geometry.geometryType = VK_GEOMETRY_TYPE_INSTANCES_KHR;
    geometry.geometry.instances = instancesData;
    VkAccelerationStructureBuildGeometryInfoKHR buildInfo{};
    buildInfo.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR;
    buildInfo.type = VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR;
    buildInfo.flags = VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR;
    buildInfo.mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR;
    buildInfo.geometryCount = 1;
    buildInfo.pGeometries = &geometry;

    if (grow) {
        VkAccelerationStructureBuildSizesInfoKHR sizeInfo{};
        sizeInfo.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR;
        device->fpGetAccelerationStructureBuildSizes(device->device,
            VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR, &buildInfo, &capacity, &sizeInfo);
        CreateDeviceAddressBuffer(device, sizeInfo.accelerationStructureSize,
            VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR,
            VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, slot.asAllocation, "RTAccelStructures TLAS");
        CreateDeviceAddressBuffer(device, sizeInfo.buildScratchSize,
            VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
            slot.scratchAllocation, "RTAccelStructures TLAS scratch");
        VkAccelerationStructureCreateInfoKHR createInfo{};
        createInfo.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR;
        createInfo.buffer = slot.asAllocation.buffer;
        createInfo.size = sizeInfo.accelerationStructureSize;
        createInfo.type = VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR;
        VK_CHECK_THROW(device->fpCreateAccelerationStructure(device->device, &createInfo, nullptr, &slot.handle),
            "[BodyOctreeSceneNode] vkCreateAccelerationStructureKHR (TLAS) failed");
        slot.capacity = capacity;
    }
    buildInfo.dstAccelerationStructure = slot.handle;
    buildInfo.scratchData.deviceAddress = slot.scratchAllocation.deviceAddress != 0
        ? slot.scratchAllocation.deviceAddress
        : GetBufferDeviceAddress(device, slot.scratchAllocation.buffer);
    VkAccelerationStructureBuildRangeInfoKHR rangeInfo{};
    rangeInfo.primitiveCount = instanceCount;
    const VkAccelerationStructureBuildRangeInfoKHR* pRangeInfo = &rangeInfo;

    VkCommandBuffer cmd = commands.Begin();
    // The BLAS builds were earlier submissions on this queue: make their writes visible to the
    // TLAS build, then the TLAS visible to every later reader (the host no longer waits between).
    VkMemoryBarrier blasBuilt{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    blasBuilt.srcAccessMask = VK_ACCESS_ACCELERATION_STRUCTURE_WRITE_BIT_KHR;
    blasBuilt.dstAccessMask = VK_ACCESS_ACCELERATION_STRUCTURE_READ_BIT_KHR;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR,
                         VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR, 0, 1, &blasBuilt,
                         0, nullptr, 0, nullptr);
    device->fpCmdBuildAccelerationStructures(cmd, 1, &buildInfo, &pRangeInfo);
    ++rtQueryBuildCounts_.tlas;
    VkMemoryBarrier tlasBuilt{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    tlasBuilt.srcAccessMask = VK_ACCESS_ACCELERATION_STRUCTURE_WRITE_BIT_KHR;
    tlasBuilt.dstAccessMask = VK_ACCESS_ACCELERATION_STRUCTURE_READ_BIT_KHR | VK_ACCESS_SHADER_READ_BIT;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR,
                         VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &tlasBuilt, 0, nullptr, 0, nullptr);
    commands.SubmitLast(cmd);

    slot.instances = std::move(instances);
    slot.lastUse = LastSceneUse();
    rtQueryTlasCurrent_ = slotIndex;
}

VkAccelerationStructureKHR BodyOctreeSceneNode::CurrentRtQueryTlas() const {
    return rtQueryTlasBuilt_ ? rtQueryTlasSlots_[rtQueryTlasCurrent_].handle : VK_NULL_HANDLE;
}

// Teardown only: the device is idle.
void BodyOctreeSceneNode::DestroyRtQueryTlas() {
    RetiredBufferGeneration all;
    const auto take = [&all](const RtQueryBlas& blas) {
        all.accelStructures.push_back(blas.handle);
        all.allocations.push_back(blas.asAllocation);
        all.allocations.push_back(blas.aabbAllocation);
    };
    for (const RtQueryBlas& blas : rtQueryBlas_) take(blas);
    for (const RtQueryTlas& slot : rtQueryTlasSlots_) {
        all.accelStructures.push_back(slot.handle);
        all.allocations.insert(all.allocations.end(),
                               {slot.asAllocation, slot.scratchAllocation, slot.instanceAllocation});
    }
    if (GetDevice()) DestroyRetired(GetDevice(), all);
    rtQueryBlas_.clear();
    rtQueryTlasSlots_.clear();
    rtQueryTlasCurrent_ = 0;
    rtQueryTlasBuilt_ = false;
}

void BodyOctreeSceneNode::DestroyBuffers() {
    // The graph has drained or lost the device. The queue semaphore
    // itself may already have been released.
    for (auto& retired : pendingRetire_) {
        if (GetDevice()) DestroyRetired(GetDevice(), retired);
        ++reclaimedBufferGenerationCount_;
    }
    pendingRetire_.clear();
    lastBoundSlot_.reset();

    DestroyOctreeBuffers();
    DestroyRtQueryTlas();  // W-RTQUERY Slice A: no-op when never built (flag off / no capability)

    // Destroy both instance rings via PerFrameResources (mirrors DynamicInstanceBufferNode).
    transformPerFrame_.Cleanup();
    materialPerFrame_.Cleanup();
    motionPerFrame_.Cleanup();
    distanceFrames_.Cleanup();
    distanceVersions_.clear();
    preparedLayout_.reset();
    distanceLayout_ = {};
    lastReportedBands_.clear();
    materialDirty_.clear();
    materialDirtyRows_.clear();
    transformDirtyRows_.clear();

    NODE_LOG_INFO("[BodyOctreeSceneNode] All buffers destroyed");
}

} // namespace Vixen::RenderGraph

// Self-registration (M3): registrar kept in this TU; RenderGraphNodes is whole-archived so it is not stripped.
// Required after the M4 app-TU split dropped VulkanGraphApplication::RegisterNodeTypes (which used to
// hand-register this node); BuildRenderGraph now AddNode<BodyOctreeSceneNodeType>s it, so it must be in
// the RegisterAllNodes manifest like every other node.
VIXEN_REGISTER_NODE(Vixen::RenderGraph::BodyOctreeSceneNodeType);
