#include "error/VulkanError.h"

#include "Nodes/BodyOctreeSceneNode.h"
#include "Settings/RenderSettings.h"
#include "Core/NodeRegistration.h"  // M3: VIXEN_REGISTER_NODE self-registration
#include "Core/RenderGraph.h"
#include "Core/NodeLogging.h"
#include "Data/Nodes/FrameSyncNodeConfig.h"
#include "VulkanDevice.h"
#include "ConfiguredOptionalPath.h"
#include "Memory/BatchedUploader.h"  // Inc1 M2: ResourceManagement::InvalidUploadHandle
#include "MipBake.h"  // Lazy-Procedural-Delta-Baseline Inc0 M1: ConcatenateSdfWithMips
#include "EmitterPower.h"  // R502.2: EmitterRootPowers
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

    if (vkAllocateMemory(vkDevice, &allocInfo, nullptr, &outMemory) != VK_SUCCESS) {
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

void BodyOctreeSceneNode::SetInstances(std::vector<Vixen::SVO::BodyInstanceGpu> instances) {
    // Stash the new list. ExecuteImpl uploads it each frame into the current ring slot.
    // Do NOT call MarkNeedsRecompile for a steady same-size update — the per-tick recompile
    // cascade was the race root cause. Growth is the ONE case that NEEDS it: the ring is sized
    // by CompileImpl's EnsureRingAllocated, so a list that no longer fits the current ring must
    // force a recompile or the per-frame upload silently truncates (see ExecuteImpl's clamp).
    const int32_t previousInstanceCount = instanceCount_;
    instances_     = std::move(instances);
    instanceCount_ = static_cast<int32_t>(instances_.size());
    RefreshInstanceStreams();
    ++rtQueryInstanceEpoch_;
    const VkDeviceSize neededTransformBytes = static_cast<VkDeviceSize>(
        instanceTransforms_.size() * sizeof(Vixen::SVO::BodyInstanceTransformGpu));
    const VkDeviceSize neededMaterialBytes = static_cast<VkDeviceSize>(
        instanceMaterials_.size() * sizeof(Vixen::SVO::BodyInstanceMaterialGpu));
    if (neededTransformBytes > transformRingCapacity_ || neededMaterialBytes > materialRingCapacity_ ||
        (motionGuidesEnabled_ && instanceMotions_.size() * sizeof(Vixen::Gpu::BodyInstanceMotion) > motionRingCapacity_)) {
        NODE_LOG_INFO("[BodyOctreeSceneNode] SetInstances: stream capacities exceeded (transforms=" +
                      std::to_string(neededTransformBytes) + "/" + std::to_string(transformRingCapacity_) +
                      "B, materials=" + std::to_string(neededMaterialBytes) + "/" +
                      std::to_string(materialRingCapacity_) + "B) — requesting recompile to grow rings");
        MarkNeedsRecompile();
    }
    // Callers re-submit every frame; build the log string only when the count changes.
    if (instanceCount_ != previousInstanceCount) {
        NODE_LOG_INFO("[BodyOctreeSceneNode] SetInstances: " +
                      std::to_string(instanceCount_) + " instances staged for next Execute");
    }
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
    uint32_t lo = ~0u;
    uint32_t hi = 0;
    for (const Vixen::SVO::BodyInstanceRowDelta& delta : rows) {
        const uint32_t row = delta.row;
        const Vixen::SVO::BodyInstanceGpu& next = delta.instance;
        const Vixen::SVO::BodyInstanceGpu& cur = instances_[row];
        const bool transformChanged = std::memcmp(&next.transform, &cur.transform, sizeof(next.transform)) != 0;
        const bool materialRowChanged = std::memcmp(&next.material, &cur.material, sizeof(next.material)) != 0;
        if (!transformChanged && !materialRowChanged) continue;
        geometryChanged |= transformChanged ||
            next.material.providerKind != cur.material.providerKind ||
            next.material.octreeIndex != cur.material.octreeIndex ||
            next.material.recipeId != cur.material.recipeId;
        instanceTransforms_[row] = next.transform;
        if (motionGuidesEnabled_ && row < instanceMotions_.size()) instanceMotions_[row] = next.motion;
        if (materialRowChanged) {
            instanceMaterials_[row] = next.material;
            materialChanged = true;
            lo = std::min(lo, row);
            hi = std::max(hi, row + 1u);
        }
        instances_[row] = next;
    }
    if (materialChanged) {
        if (materialDirtyRows_.size() < kRingSize) materialDirtyRows_.resize(kRingSize, {0u, 0u});
        for (auto& range : materialDirtyRows_) {
            range = range.first >= range.second ? std::pair<uint32_t, uint32_t>{lo, hi}
                                                : std::pair<uint32_t, uint32_t>{std::min(range.first, lo),
                                                                                std::max(range.second, hi)};
        }
    }
    if (materialChanged || geometryChanged) emitterTableDirty_ = true;
    if (geometryChanged) ++rtQueryInstanceEpoch_;
    return true;
}

int32_t BodyOctreeSceneNode::MarchedInstanceCount() const {
    // Same paired-stream clamp RefreshInstanceStreams applies to the emitted INSTANCE_COUNT.
    int32_t capacity = std::min(
        static_cast<int32_t>(transformRingCapacity_ / sizeof(Vixen::SVO::BodyInstanceTransformGpu)),
        static_cast<int32_t>(materialRingCapacity_ / sizeof(Vixen::SVO::BodyInstanceMaterialGpu)));
    if (motionGuidesEnabled_) capacity = std::min(capacity,
        static_cast<int32_t>(motionRingCapacity_ / sizeof(Vixen::Gpu::BodyInstanceMotion)));
    return std::max(0, std::min(instanceCount_, capacity));
}

void BodyOctreeSceneNode::RefreshInstanceStreams() {
    instanceTransforms_.clear();
    instanceTransforms_.reserve(instances_.size());
    instanceMotions_.clear();
    if (motionGuidesEnabled_) instanceMotions_.reserve(instances_.size());
    std::vector<Vixen::SVO::BodyInstanceMaterialGpu> nextMaterials;
    nextMaterials.reserve(instances_.size());
    for (const Vixen::SVO::BodyInstanceGpu& instance : instances_) {
        instanceTransforms_.push_back(instance.transform);
        if (motionGuidesEnabled_) instanceMotions_.push_back(instance.motion);
        nextMaterials.push_back(instance.material);
    }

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

void BodyOctreeSceneNode::SetOccupancyGrid(std::vector<float> concatenatedGrid) {
    // Lazy-Procedural-Delta-Baseline Inc0 M6 Task 13: stash the blob; CreateOctreeBuffers
    // uploads it on the next (re)Compile. Does NOT set recipeDirty_ itself — the shader
    // splice that produces this blob already forces a shader recompile through the normal
    // registration-changed path (BuildRenderGraph.cpp's RegisterShaderBuilder re-runs), and
    // a bare buffer swap with no shader change would leave the OLD spliced getRecipeOccupancyGrid
    // switch's baked gridOffset literals pointing at the wrong blob layout — this setter is
    // only ever called from that same shader-build callback, never independently.
    occupancyGrid_ = std::move(concatenatedGrid);
    NODE_LOG_INFO("[BodyOctreeSceneNode] SetOccupancyGrid: " +
                  std::to_string(occupancyGrid_.size()) + " floats staged");
}

void BodyOctreeSceneNode::PublishOccupancyGrid() {
    VulkanDevice* device = GetDevice();
    if (!device || occupancyGridBuffer_ == VK_NULL_HANDLE) return;  // the next compile uploads it
    const VkDeviceSize size = std::max<VkDeviceSize>(occupancyGrid_.size() * sizeof(float), 1);
    const VkDeviceSize capacity = occupancyGridCapacity_;
    if (occupancyGridMemory_ != VK_NULL_HANDLE && size <= capacity) {
        void* mapped = nullptr;
        if (vkMapMemory(device->device, occupancyGridMemory_, 0, capacity, 0, &mapped) != VK_SUCCESS)
            throw std::runtime_error("[BodyOctreeSceneNode] occupancy grid map failed");
        std::memset(mapped, 0, static_cast<size_t>(capacity));
        if (!occupancyGrid_.empty()) std::memcpy(mapped, occupancyGrid_.data(), occupancyGrid_.size() * sizeof(float));
        vkUnmapMemory(device->device, occupancyGridMemory_);
        RecordWholeBufferUpload(static_cast<uint64_t>(size));
        return;
    }
    VkBuffer replacement = VK_NULL_HANDLE;
    VkDeviceMemory replacementMemory = VK_NULL_HANDLE;
    CreateHostBuffer(device, size, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
        occupancyGrid_.empty() ? nullptr : occupancyGrid_.data(),
        replacement, replacementMemory, "occupancy grid SSBO refresh");
    RetiredBufferGeneration retired;
    retired.retiredAtFrame = executeFrameCounter_;
    retired.buffers.emplace_back(occupancyGridBuffer_, occupancyGridMemory_);
    pendingRetire_.push_back(std::move(retired));
    occupancyGridBuffer_ = replacement;
    occupancyGridMemory_ = replacementMemory;
    occupancyGridCapacity_ = size;
    if (Resource* output = GetOutput(BodyOctreeSceneNodeConfig::OCTREE_OCCUPANCYGRID_BUFFER.index, 0))
        output->SetHandle<VkBuffer>(VkBuffer(occupancyGridBuffer_));
    RecordWholeBufferUpload(static_cast<uint64_t>(size));
}

void BodyOctreeSceneNode::SetRecipeChunkBoxes(
    std::vector<Vixen::SVO::Recipe::RecipeChunkAabb> boxes) {
    recipeChunkBoxes_ = std::move(boxes);
    recipeChunkCount_ = static_cast<uint32_t>(recipeChunkBoxes_.size());
    // The recipe BLAS is derived from this payload. Invalidate the cached TLAS
    // whenever the shader-build callback publishes a new chunk set, including a
    // transition to an empty set after the opt-in flag is cleared.
    ++rtQueryGeometryEpoch_;
    // Shader-library builders run after this node's CompileImpl. Replace the
    // descriptor-backed payload here, just like the glyph blob, so the first
    // opt-in compile cannot leave a one-byte placeholder bound to the shader.
    if (GetDevice() != nullptr) {
        RefreshRecipeChunkBuffer();
        // The shader builder follows BodyOctreeSceneNode::CompileImpl, so the
        // initial TLAS may already have been built from the previous payload.
        // The geometry epoch above makes this a safe one-time rebuild here.
        EnsureRtQueryTlasBuilt(GetDevice());
    }
    NODE_LOG_INFO("[BodyOctreeSceneNode] SetRecipeChunkBoxes: " +
                  std::to_string(recipeChunkBoxes_.size()) + " chunks staged");
}

void BodyOctreeSceneNode::RefreshRecipeChunkBuffer() {
    VulkanDevice* device = GetDevice();
    if (!device) return;

    const VkDeviceSize size = std::max<VkDeviceSize>(
        recipeChunkBoxes_.size() * sizeof(Vixen::SVO::Recipe::RecipeChunkAabb), 1);
    VkBuffer replacement = VK_NULL_HANDLE;
    VkDeviceMemory replacementMemory = VK_NULL_HANDLE;
    CreateHostBuffer(device, size, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
        recipeChunkBoxes_.empty() ? nullptr : recipeChunkBoxes_.data(),
        replacement, replacementMemory, "recipe chunk AABB SSBO refresh");

    if (recipeChunkBuffer_ != VK_NULL_HANDLE || recipeChunkMemory_ != VK_NULL_HANDLE) {
        RetiredBufferGeneration retired;
        retired.retiredAtFrame = executeFrameCounter_;
        retired.buffers.emplace_back(recipeChunkBuffer_, recipeChunkMemory_);
        pendingRetire_.push_back(std::move(retired));
    }
    recipeChunkBuffer_ = replacement;
    recipeChunkMemory_ = replacementMemory;
    recipeChunkCapacity_ = size;
    if (Resource* output = GetOutput(BodyOctreeSceneNodeConfig::RECIPE_CHUNK_BUFFER.index, 0)) {
        output->SetHandle<VkBuffer>(VkBuffer(recipeChunkBuffer_));
    }
    RecordWholeBufferUpload(static_cast<uint64_t>(size));
    NODE_LOG_INFO("[BodyOctreeSceneNode] Refreshed recipe chunk buffer (" +
                  std::to_string(static_cast<uint64_t>(size)) + "B)");
}

void BodyOctreeSceneNode::SetRecipeTape(std::vector<YkRecipeGpuTapeInstruction> tape) {
    recipeTape_ = std::move(tape);
    if (GetDevice() != nullptr) RefreshRecipeTapeBuffer();
    NODE_LOG_INFO("[BodyOctreeSceneNode] SetRecipeTape: " +
                  std::to_string(recipeTape_.size()) + " instructions staged");
}

void BodyOctreeSceneNode::StageRecipeTape(std::vector<YkRecipeGpuTapeInstruction> tape) {
    Vixen::SVO::Recipe::RecipeGpuTables tables;
    static_assert(sizeof(Vixen::SVO::Recipe::SdfInstruction) == sizeof(YkRecipeGpuTapeInstruction),
                  "recipe table operands and the GLSL tape must share one record ABI");
    tables.operands.resize(tape.size());
    if (!tape.empty()) {
        std::memcpy(tables.operands.data(), tape.data(),
                    tape.size() * sizeof(YkRecipeGpuTapeInstruction));
    }
    tables.meta = recipeMeta_;
    tables.occupancy = occupancyGrid_;
    StageRecipeGpuTables(std::move(tables));
}

void BodyOctreeSceneNode::CommitStagedRecipeTape() {
    CommitStagedRecipeGpuTables();
}

void BodyOctreeSceneNode::SetRecipeGpuTables(Vixen::SVO::Recipe::RecipeGpuTables tables) {
    if (!editorRecipeTapeRoute_) return;  // R894: no GPU tape/meta tables outside the editor preview
    static_assert(sizeof(Vixen::SVO::Recipe::SdfInstruction) == sizeof(YkRecipeGpuTapeInstruction),
                  "recipe table operands and the GLSL tape must share one record ABI");
    recipeTape_.resize(tables.operands.size());
    if (!tables.operands.empty()) {
        std::memcpy(recipeTape_.data(), tables.operands.data(),
                    tables.operands.size() * sizeof(Vixen::SVO::Recipe::SdfInstruction));
    }
    recipeMeta_ = std::move(tables.meta);
    occupancyGrid_ = std::move(tables.occupancy);
    if (GetDevice() != nullptr && nodesBuffer_ != VK_NULL_HANDLE) {
        RefreshRecipeTapeBuffer();
        RefreshRecipeMetaAndOccupancyBuffers();
        recipeTablesDirty_ = false;
    } else {
        // The shader builder can run before the node owns a device. CreateOctreeBuffers consumes
        // these staged vectors during the first Compile and publishes the same generation.
        recipeTablesDirty_ = true;
    }
}

void BodyOctreeSceneNode::StageRecipeGpuTables(Vixen::SVO::Recipe::RecipeGpuTables tables) {
    stagedRecipeGpuTables_ = std::move(tables);
    NODE_LOG_INFO("[BodyOctreeSceneNode] staged recipe GPU generation (" +
                  std::to_string(stagedRecipeGpuTables_->operands.size()) + " tape instructions, " +
                  std::to_string(stagedRecipeGpuTables_->meta.size()) + " metadata rows)");
}

void BodyOctreeSceneNode::CommitStagedRecipeGpuTables() {
    if (!stagedRecipeGpuTables_) return;
    auto tables = std::move(*stagedRecipeGpuTables_);
    stagedRecipeGpuTables_.reset();
    SetRecipeGpuTables(std::move(tables));
    NODE_LOG_INFO("[BodyOctreeSceneNode] committed recipe GPU generation at shader swap");
}

void BodyOctreeSceneNode::RefreshRecipeMetaAndOccupancyBuffers() {
    VulkanDevice* device = GetDevice();
    if (!device) return;
    const VkDeviceSize metaSize = std::max<VkDeviceSize>(
        recipeMeta_.size() * sizeof(Vixen::SVO::Recipe::RecipeMetaRowGpu), 1);
    const VkDeviceSize occupancySize = std::max<VkDeviceSize>(occupancyGrid_.size() * sizeof(float), 1);
    VkBuffer meta = VK_NULL_HANDLE;
    VkDeviceMemory metaMemory = VK_NULL_HANDLE;
    VkBuffer occupancy = VK_NULL_HANDLE;
    VkDeviceMemory occupancyMemory = VK_NULL_HANDLE;
    CreateHostBuffer(device, metaSize, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
        recipeMeta_.empty() ? nullptr : recipeMeta_.data(), meta, metaMemory, "recipe metadata SSBO refresh");
    CreateHostBuffer(device, occupancySize, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
        occupancyGrid_.empty() ? nullptr : occupancyGrid_.data(), occupancy, occupancyMemory,
        "occupancy grid SSBO refresh");

    RetiredBufferGeneration retired;
    retired.retiredAtFrame = executeFrameCounter_;
    retired.buffers.emplace_back(recipeMetaBuffer_, recipeMetaMemory_);
    retired.buffers.emplace_back(occupancyGridBuffer_, occupancyGridMemory_);
    pendingRetire_.push_back(std::move(retired));
    recipeMetaBuffer_ = meta;
    recipeMetaMemory_ = metaMemory;
    occupancyGridBuffer_ = occupancy;
    occupancyGridMemory_ = occupancyMemory;
    if (Resource* output = GetOutput(BodyOctreeSceneNodeConfig::RECIPE_META_BUFFER.index, 0))
        output->SetHandle<VkBuffer>(VkBuffer(recipeMetaBuffer_));
    if (Resource* output = GetOutput(BodyOctreeSceneNodeConfig::OCTREE_OCCUPANCYGRID_BUFFER.index, 0))
        output->SetHandle<VkBuffer>(VkBuffer(occupancyGridBuffer_));
    RecordWholeBufferUpload(static_cast<uint64_t>(metaSize));
    RecordWholeBufferUpload(static_cast<uint64_t>(occupancySize));
    ++recipeTablesPublished_;
    NODE_LOG_INFO("[BodyOctreeSceneNode] Published recipe metadata/occupancy tables (" +
                  std::to_string(recipeMeta_.size()) + " slots, " +
                  std::to_string(occupancyGrid_.size()) + " occupancy floats)");
}

void BodyOctreeSceneNode::RefreshRecipeTapeBuffer() {
    VulkanDevice* device = GetDevice();
    if (!device) return;
    const VkDeviceSize size = std::max<VkDeviceSize>(
        recipeTape_.size() * sizeof(YkRecipeGpuTapeInstruction), 1);

    // The recipe tape is connected to the live descriptor set during graph compile. Replacing
    // its VkBuffer here changes the Resource handle but does not rebuild that descriptor set, so
    // a data-only material edit would leave the march reading a retired buffer (the body vanished
    // on the first material edit). Keep the descriptor identity stable whenever the existing
    // allocation fits and publish the new operand bytes in place.
    if (recipeTapeBuffer_ != VK_NULL_HANDLE && recipeTapeMemory_ != VK_NULL_HANDLE &&
        size <= recipeTapeCapacity_) {
        if (vkQueueWaitIdle(device->queue) != VK_SUCCESS) {
            throw std::runtime_error("[BodyOctreeSceneNode] recipe operand tape queue wait failed");
        }
        void* mapped = nullptr;
        if (vkMapMemory(device->device, recipeTapeMemory_, 0, recipeTapeCapacity_, 0, &mapped) != VK_SUCCESS) {
            throw std::runtime_error("[BodyOctreeSceneNode] recipe operand tape map failed");
        }
        std::memset(mapped, 0, static_cast<size_t>(recipeTapeCapacity_));
        if (!recipeTape_.empty()) {
            std::memcpy(mapped, recipeTape_.data(), static_cast<size_t>(size));
        }
        vkUnmapMemory(device->device, recipeTapeMemory_);
        RecordWholeBufferUpload(static_cast<uint64_t>(size));
        NODE_LOG_INFO("[BodyOctreeSceneNode] Refreshed recipe operand tape in place (" +
                      std::to_string(static_cast<uint64_t>(size)) + "B)");
        return;
    }

    VkBuffer replacement = VK_NULL_HANDLE;
    VkDeviceMemory replacementMemory = VK_NULL_HANDLE;
    CreateHostBuffer(device, size,
        VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
        recipeTape_.empty() ? nullptr : recipeTape_.data(),
        replacement, replacementMemory, "recipe operand tape SSBO refresh");
    if (recipeTapeBuffer_ != VK_NULL_HANDLE || recipeTapeMemory_ != VK_NULL_HANDLE) {
        RetiredBufferGeneration retired;
        retired.retiredAtFrame = executeFrameCounter_;
        retired.buffers.emplace_back(recipeTapeBuffer_, recipeTapeMemory_);
        pendingRetire_.push_back(std::move(retired));
    }
    recipeTapeBuffer_ = replacement;
    recipeTapeMemory_ = replacementMemory;
    recipeTapeCapacity_ = size;
    if (Resource* output = GetOutput(BodyOctreeSceneNodeConfig::RECIPE_TAPE_BUFFER.index, 0)) {
        output->SetHandle<VkBuffer>(VkBuffer(recipeTapeBuffer_));
    }
    RecordWholeBufferUpload(static_cast<uint64_t>(size));
    NODE_LOG_INFO("[BodyOctreeSceneNode] Refreshed recipe operand tape buffer (" +
                  std::to_string(static_cast<uint64_t>(size)) + "B)");
}

void BodyOctreeSceneNode::SetGlyphOutlineInstances(
    std::vector<Yeroket::Sdf::Kernels::GlyphOutlineInstance> glyphInstances,
    std::vector<std::uint32_t> glyphBakeStream) {
    // R631: this payload is produced by the same shader-build callback as the spliced recipe
    // source. The registry owns one content-deduplicated blob and the emitted operands carry
    // its global indices, so the SSBO and generated shader are always one generation pair.
    glyphOutlineInstances_ = std::move(glyphInstances);
    // R892.14: the packed buffer holds the baked rows the registry packed
    // (Recipe/GlyphBakeStream.h); the walk reads nothing else. An empty payload is one zero
    // word, a row count of zero.
    glyphOutlineFlatWords_ = std::move(glyphBakeStream);
    if (glyphOutlineFlatWords_.empty()) glyphOutlineFlatWords_.push_back(0u);

    // The shader builder runs after this node's CompileImpl. Persistent octree buffers therefore
    // already exist by the time the registry's glyph blob is known; replacing only this buffer
    // keeps the runtime payload synchronized without rebuilding unrelated octree data.
    if (GetDevice() != nullptr) {
        RefreshGlyphOutlineBuffer();
        glyphOutlineBufferDirty_ = false;
    } else {
        // The shader builder can run before this node's CompileImpl has received the device.
        // Keep the staged payload marked until Execute reaches the first safe device-owned point.
        glyphOutlineBufferDirty_ = true;
    }
    NODE_LOG_INFO("[BodyOctreeSceneNode] SetGlyphOutlineInstances: " +
                  std::to_string(glyphOutlineInstances_.size()) + " rows staged");
}

void BodyOctreeSceneNode::RefreshGlyphOutlineBuffer() {
    VulkanDevice* device = GetDevice();
    if (!device) return;

    const VkDeviceSize size = std::max<VkDeviceSize>(
        glyphOutlineInstances_.size() * sizeof(Yeroket::Sdf::Kernels::GlyphOutlineInstance), 1);
    VkBuffer replacement = VK_NULL_HANDLE;
    VkDeviceMemory replacementMemory = VK_NULL_HANDLE;
    CreateHostBuffer(device, size,
        VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
        glyphOutlineInstances_.empty() ? nullptr : glyphOutlineInstances_.data(),
        replacement, replacementMemory, "glyph outline SSBO refresh");

    const VkDeviceSize flatSize = std::max<VkDeviceSize>(
        glyphOutlineFlatWords_.size() * sizeof(std::uint32_t), 1);
    VkBuffer flatReplacement = VK_NULL_HANDLE;
    VkDeviceMemory flatReplacementMemory = VK_NULL_HANDLE;
    CreateHostBuffer(device, flatSize,
        VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
        glyphOutlineFlatWords_.empty() ? nullptr : glyphOutlineFlatWords_.data(),
        flatReplacement, flatReplacementMemory, "packed glyph outline SSBO refresh");

    if (glyphOutlineBuffer_ != VK_NULL_HANDLE || glyphOutlineMemory_ != VK_NULL_HANDLE ||
        glyphOutlineFlatBuffer_ != VK_NULL_HANDLE || glyphOutlineFlatMemory_ != VK_NULL_HANDLE) {
        RetiredBufferGeneration retired;
        retired.retiredAtFrame = executeFrameCounter_;
        retired.buffers.emplace_back(glyphOutlineBuffer_, glyphOutlineMemory_);
        retired.buffers.emplace_back(glyphOutlineFlatBuffer_, glyphOutlineFlatMemory_);
        pendingRetire_.push_back(std::move(retired));
    }
    glyphOutlineBuffer_ = replacement;
    glyphOutlineMemory_ = replacementMemory;
    glyphOutlineFlatBuffer_ = flatReplacement;
    glyphOutlineFlatMemory_ = flatReplacementMemory;
    if (Resource* output = GetOutput(BodyOctreeSceneNodeConfig::GLYPH_OUTLINE_BUFFER.index, 0)) {
        // The shader builder can run after TypedCompileImpl, so update the same Resource object
        // that the descriptor gatherer already references; Execute re-emits it as well for the
        // normal per-frame refresh path.
        output->SetHandle<VkBuffer>(VkBuffer(glyphOutlineBuffer_));
    }
    if (Resource* output = GetOutput(BodyOctreeSceneNodeConfig::GLYPH_OUTLINE_FLAT_BUFFER.index, 0)) {
        output->SetHandle<VkBuffer>(VkBuffer(glyphOutlineFlatBuffer_));
    }
    RecordWholeBufferUpload(static_cast<uint64_t>(size));
    RecordWholeBufferUpload(static_cast<uint64_t>(flatSize));
    NODE_LOG_INFO("[BodyOctreeSceneNode] Refreshed glyph outline buffer (" +
                  std::to_string(static_cast<uint64_t>(size)) + "B)");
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
        retired.retiredAtFrame = executeFrameCounter_;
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

void BodyOctreeSceneNode::SetRecipeEmitterShapes(Vixen::SVO::RecipeEmitterShapes shapes) {
    emitterShapes_ = std::move(shapes);
    emitterTableDirty_ = true;
}

void BodyOctreeSceneNode::SetRecipeBoundSpheres(RecipeBoundSpheres spheres) {
    recipeBoundSpheres_ = std::move(spheres);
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
        CreateOctreeBuffers(devicePtr, /*publishingShellGeneration=*/true);
        published_ = nextPublishedGeneration_++;
        ++shellFullDeriveCount_;
        materializationRequested_ = false;
    } else {
        NODE_LOG_INFO("[BodyOctreeSceneNode] Reusing persistent octree buffers across recompile");
    }

    // 3b) Hot transform and cold material rings — allocate once, persistent across recompile.
    // A placeholder capacity of at least 1 record keeps both descriptors valid for an empty scene.
    {
        const VkDeviceSize transformBytes = static_cast<VkDeviceSize>(
            instanceTransforms_.size() * sizeof(Vixen::SVO::BodyInstanceTransformGpu));
        const VkDeviceSize materialBytes = static_cast<VkDeviceSize>(
            instanceMaterials_.size() * sizeof(Vixen::SVO::BodyInstanceMaterialGpu));
        EnsureRingAllocated(devicePtr,
            std::max<VkDeviceSize>(transformBytes, sizeof(Vixen::SVO::BodyInstanceTransformGpu)),
            std::max<VkDeviceSize>(materialBytes, sizeof(Vixen::SVO::BodyInstanceMaterialGpu)));
        EnsureBoundsAllocated(devicePtr,
            std::max<VkDeviceSize>(instanceCount_ * sizeof(Vixen::Codegen::Gpu::InstanceBound),
                                   sizeof(Vixen::Codegen::Gpu::InstanceBound)));
        EnsureLodBandTableAllocated(devicePtr, std::max<VkDeviceSize>(
            recipeLodBands_.rows.size() * sizeof(Vixen::Codegen::Gpu::RecipeLodBand),
            kLodBandsPerRecipe * sizeof(Vixen::Codegen::Gpu::RecipeLodBand)));
    }

    // 4) Publish outputs. Both stream handles start at ring slot 0;
    //    ExecuteImpl overwrites it each frame with the current ring slot.
    ctx.Out(BodyOctreeSceneNodeConfig::OCTREE_NODES_BUFFER,         nodesBuffer_);
    ctx.Out(BodyOctreeSceneNodeConfig::OCTREE_BRICKS_BUFFER,        bricksBuffer_);
    ctx.Out(BodyOctreeSceneNodeConfig::OCTREE_MATERIALS_BUFFER,     materialsBuffer_);
    ctx.Out(BodyOctreeSceneNodeConfig::OCTREE_CONFIG_BUFFER,        configBuffer_);
    ctx.Out(BodyOctreeSceneNodeConfig::INSTANCE_BUFFER,    materialPerFrame_.GetUniformBuffer(0));
    ctx.Out(BodyOctreeSceneNodeConfig::INSTANCE_TRANSFORM_BUFFER,   transformPerFrame_.GetUniformBuffer(0));
    ctx.Out(BodyOctreeSceneNodeConfig::INSTANCE_BOUND_BUFFER, boundPerFrame_.GetUniformBuffer(0));
    ctx.Out(BodyOctreeSceneNodeConfig::INSTANCE_RECIPE_BUFFER, recipePerFrame_.GetUniformBuffer(0));
    ctx.Out(BodyOctreeSceneNodeConfig::RECIPE_LOD_BAND_BUFFER, lodBandTablePerFrame_.GetUniformBuffer(0));
    ctx.Out(BodyOctreeSceneNodeConfig::INSTANCE_BAND_BUFFER, bandPerFrame_.GetUniformBuffer(0));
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
    ctx.Out(BodyOctreeSceneNodeConfig::RECIPE_CHUNK_BUFFER,       recipeChunkBuffer_);
    ctx.Out(BodyOctreeSceneNodeConfig::RECIPE_TAPE_BUFFER,        recipeTapeBuffer_);
    ctx.Out(BodyOctreeSceneNodeConfig::RECIPE_META_BUFFER,        recipeMetaBuffer_);
    // R631: runtime glyph-outline SSBO (GlyphOutlineBuffer), always emitted with a descriptor-valid
    // one-byte placeholder when the active recipe set contains no glyph data.
    ctx.Out(BodyOctreeSceneNodeConfig::GLYPH_OUTLINE_BUFFER, glyphOutlineBuffer_);
    ctx.Out(BodyOctreeSceneNodeConfig::GLYPH_OUTLINE_FLAT_BUFFER, glyphOutlineFlatBuffer_);
    // Surface-Shell ESVO cache — publish descriptor-valid placeholders until the
    // first complete generation is produced and re-emitted by ExecuteImpl.
    ctx.Out(BodyOctreeSceneNodeConfig::SHELL_DATA_BUFFER,           shellDataBuffer_);
    ctx.Out(BodyOctreeSceneNodeConfig::SHELL_LOOKUP_BUFFER,         shellLookupBuffer_);
    // W-RTQUERY Slice A: consumers write this handle into their descriptor sets as
    // Compile returns, like the shell handles above, so build it here from the staged
    // instances. A null handle is an invalid descriptor (no nullDescriptor feature),
    // so a scene with nothing to instance gets an empty TLAS. ExecuteImpl rebuilds on change.
    EnsureRtQueryTlasBuilt(devicePtr);
    ctx.Out(BodyOctreeSceneNodeConfig::RTQUERY_TLAS,                rtQueryTlas_);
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
    // OOC R1: a MONOTONIC per-node Execute counter is the clock for the off-tick retire/reclaim
    // ledger (Rematerialize + ReclaimRetiredBuffers). It is deliberately NOT CURRENT_FRAME_INDEX,
    // which FrameSyncNode already reduces mod MAX_FRAMES_IN_FLIGHT (it cycles 0,1,0,1…) and so
    // cannot measure elapsed frames. Incremented once here, at the top of every Execute.
    const uint64_t executeFrame = ++executeFrameCounter_;

    // OOC R1: destroy any retired octree generation whose frames-in-flight have all completed.
    // Runs every Execute (cheap scan when empty); never a device-wide wait.
    ReclaimRetiredBuffers(executeFrame);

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

    // Per-frame ring index from FrameSyncNode (clamp via modulo for safety).
    // Per-frame ring index from FrameSyncNode — the WRAPPED CURRENT_FRAME_INDEX (0,1,0,1…),
    // distinct from executeFrame above (the monotonic retire clock). Used for ring/read-slot math.
    const uint32_t rawFrame   = ctx.In(BodyOctreeSceneNodeConfig::CURRENT_FRAME_INDEX);
    const uint32_t frameIndex = rawFrame % kRingSize;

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
        ctx.Out(BodyOctreeSceneNodeConfig::SHELL_LOOKUP_BUFFER, shellLookupBuffer_);
        ctx.Out(BodyOctreeSceneNodeConfig::PROXY_AABB_BUFFER, proxyAabbBuffer_);
        ctx.Out(BodyOctreeSceneNodeConfig::PROXY_AABB_COUNT, proxyAabbCount_);
    }

    // Each transform stream is one contiguous span copied once per frame. The fence for
    // frameIndex has already completed, so the corresponding in-flight slot is writable.
    Vixen::SVO::BodyInstanceTransformGpu emptyTransform{};
    const auto* transformSource = instanceTransforms_.empty() ? &emptyTransform : instanceTransforms_.data();
    const size_t transformSourceBytes = instanceTransforms_.empty()
        ? sizeof(emptyTransform)
        : instanceTransforms_.size() * sizeof(Vixen::SVO::BodyInstanceTransformGpu);
    void* transformMapped = transformPerFrame_.GetUniformBufferMapped(frameIndex);
    if (transformMapped && transformSourceBytes != 0) {
        std::memcpy(transformMapped, transformSource,
                    std::min(static_cast<size_t>(transformRingCapacity_), transformSourceBytes));
        VIXEN_LEDGER_WRITTEN(transformMapped, std::min(static_cast<size_t>(transformRingCapacity_), transformSourceBytes));
    }

    if (motionGuidesEnabled_) {
        const Vixen::Gpu::BodyInstanceMotion emptyMotion{};
        const auto* motions = instanceMotions_.empty() ? &emptyMotion : instanceMotions_.data();
        const size_t bytes = instanceMotions_.empty() ? sizeof(emptyMotion) : instanceMotions_.size() * sizeof(emptyMotion);
        if (auto* mappedMotion = motionPerFrame_.GetUniformBufferMapped(frameIndex)) {
            const auto copied = std::min(size_t(motionRingCapacity_), bytes);
            std::memcpy(mappedMotion, motions, copied);
            VIXEN_LEDGER_WRITTEN(mappedMotion, copied);
            if (octreeRepublished) {
                auto* records = static_cast<Vixen::Gpu::BodyInstanceMotion*>(mappedMotion);
                for (size_t i = 0; i < copied / sizeof(emptyMotion); ++i) records[i].valid = 0u;
            }
        }
        ctx.Out(BodyOctreeSceneNodeConfig::INSTANCE_MOTION_BUFFER, motionPerFrame_.GetUniformBuffer(frameIndex));
    }

    // Cold material bytes are uploaded only for slots dirtied by an instance change.
    if (frameIndex >= materialDirty_.size()) materialDirty_.resize(kRingSize, true);
    if (materialDirty_[frameIndex]) {
        Vixen::SVO::BodyInstanceMaterialGpu emptyMaterial{};
        const auto* materialSource = instanceMaterials_.empty() ? &emptyMaterial : instanceMaterials_.data();
        const size_t materialSourceBytes = instanceMaterials_.empty()
            ? sizeof(emptyMaterial)
            : instanceMaterials_.size() * sizeof(Vixen::SVO::BodyInstanceMaterialGpu);
        void* materialMapped = materialPerFrame_.GetUniformBufferMapped(frameIndex);
        if (materialMapped && materialSourceBytes != 0) {
            std::memcpy(materialMapped, materialSource,
                        std::min(static_cast<size_t>(materialRingCapacity_), materialSourceBytes));
            VIXEN_LEDGER_WRITTEN(materialMapped, std::min(static_cast<size_t>(materialRingCapacity_), materialSourceBytes));
            materialDirty_[frameIndex] = false;
            if (frameIndex < materialDirtyRows_.size()) materialDirtyRows_[frameIndex] = {0u, 0u};
        }
    } else if (frameIndex < materialDirtyRows_.size() &&
               materialDirtyRows_[frameIndex].first < materialDirtyRows_[frameIndex].second) {
        auto& range = materialDirtyRows_[frameIndex];
        constexpr size_t kRow = sizeof(Vixen::SVO::BodyInstanceMaterialGpu);
        void* materialMapped = materialPerFrame_.GetUniformBufferMapped(frameIndex);
        const size_t end = std::min(static_cast<size_t>(range.second),
                                    static_cast<size_t>(materialRingCapacity_ / kRow));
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

    auto* boundMapped = static_cast<Vixen::Codegen::Gpu::InstanceBound*>(
        boundPerFrame_.GetUniformBufferMapped(frameIndex));
    if (boundMapped != nullptr) {
        for (size_t i = 0; i < instances_.size() &&
             i * sizeof(Vixen::Codegen::Gpu::InstanceBound) < boundRingCapacity_; ++i) {
            boundMapped[i] = DeriveInstanceBound(instances_[i], recipeBoundSpheres_);
        }
        VIXEN_LEDGER_WRITTEN(boundMapped, std::min<size_t>(instances_.size() * sizeof(*boundMapped), boundRingCapacity_));
    }
    ctx.Out(BodyOctreeSceneNodeConfig::INSTANCE_BOUND_BUFFER,
            boundPerFrame_.GetUniformBuffer(frameIndex));

    // R860 RL0: the base recipe id and its ladder slot beside each bound, and the band table the
    // binning pass indexes by the slot (slot 0, the one-band ladder, for every recipe without one).
    static const bool reportLodBands = Vixen::Core::Env::Enabled("VIXEN_LOD_BAND_STATS");
    if (reportLodBands) ReportLodBands(frameIndex);
    if (recipeLodBands_.rows.empty()) AppendRecipeLodBandRows(recipeLodBands_.rows, {});
    if (auto* recipeMapped = static_cast<Vixen::Codegen::Gpu::InstanceRecipe*>(
            recipePerFrame_.GetUniformBufferMapped(frameIndex))) {
        const size_t rows = std::min<size_t>(instances_.size(),
            boundRingCapacity_ / sizeof(Vixen::Codegen::Gpu::InstanceBound));
        const bool anyLadder = !recipeLodBands_.slotByRecipe.empty();
        for (size_t i = 0; i < rows; ++i) {
            const uint32_t recipeId = instances_[i].material.recipeId;
            recipeMapped[i].recipeId = recipeId;
            recipeMapped[i].lodSlot = anyLadder ? recipeLodBands_.SlotOf(recipeId) : 0u;
            // The camera sphere is for the base field. Preserve visits for variant
            // ladders, stored-provider diagnostics and noncanonical transforms.
            const auto& m = instances_[i].transform.localToWorld.rows;
            const bool uniform = m[0][0] > 0.f && m[0][0] == m[1][1] && m[0][0] == m[2][2] &&
                m[0][1] == 0.f && m[0][2] == 0.f && m[1][0] == 0.f &&
                m[1][2] == 0.f && m[2][0] == 0.f && m[2][1] == 0.f;
            recipeMapped[i].shadowCullable = uniform && instances_[i].material.providerKind == 1u &&
                recipeMapped[i].lodSlot == 0u ? 1u : 0u;
        }
        VIXEN_LEDGER_WRITTEN(recipeMapped, rows * sizeof(*recipeMapped));
    }
    const VkDeviceSize tableBytes = recipeLodBands_.rows.size() * sizeof(Vixen::Codegen::Gpu::RecipeLodBand);
    if (tableBytes > lodBandTableCapacity_)
        EnsureLodBandTableAllocated(GetDevice(), tableBytes);
    if (frameIndex < lodBandTableSlotGeneration_.size() &&
        lodBandTableSlotGeneration_[frameIndex] != recipeLodBandGeneration_) {
        if (void* tableMapped = lodBandTablePerFrame_.GetUniformBufferMapped(frameIndex)) {
            std::memcpy(tableMapped, recipeLodBands_.rows.data(), static_cast<size_t>(tableBytes));
            VIXEN_LEDGER_WRITTEN(tableMapped, static_cast<size_t>(tableBytes));
            lodBandTableSlotGeneration_[frameIndex] = recipeLodBandGeneration_;
        }
    }
    ctx.Out(BodyOctreeSceneNodeConfig::INSTANCE_RECIPE_BUFFER, recipePerFrame_.GetUniformBuffer(frameIndex));
    ctx.Out(BodyOctreeSceneNodeConfig::RECIPE_LOD_BAND_BUFFER,
            lodBandTablePerFrame_.GetUniformBuffer(frameIndex));
    ctx.Out(BodyOctreeSceneNodeConfig::INSTANCE_BAND_BUFFER, bandPerFrame_.GetUniformBuffer(frameIndex));

    // Clamp to the smaller stream capacity so no consumer can read a partial record.
    const int32_t transformCount = static_cast<int32_t>(
        transformRingCapacity_ / sizeof(Vixen::SVO::BodyInstanceTransformGpu));
    const int32_t materialCount = static_cast<int32_t>(
        materialRingCapacity_ / sizeof(Vixen::SVO::BodyInstanceMaterialGpu));
    int32_t ringCapacityCount = std::min(transformCount, materialCount);
    if (motionGuidesEnabled_) ringCapacityCount = std::min(ringCapacityCount,
        static_cast<int32_t>(motionRingCapacity_ / sizeof(Vixen::Gpu::BodyInstanceMotion)));
    const int32_t emittedCount = std::min(instanceCount_, ringCapacityCount);
    if (emittedCount < instanceCount_) {
        static bool warnedOnce = false;
        if (!warnedOnce) {
            warnedOnce = true;
            NODE_LOG_WARNING("[BodyOctreeSceneNode] instanceCount_ (" + std::to_string(instanceCount_) +
                              ") exceeds paired stream capacity (" + std::to_string(ringCapacityCount) +
                              ") — clamping emitted INSTANCE_COUNT until recompile grows both rings");
        }
    }
    // Re-emit the count (it may change each frame if SetInstances was called).
    ctx.Out(BodyOctreeSceneNodeConfig::INSTANCE_COUNT, emittedCount);

    // SetGlyphOutlineInstances runs from the shader builder after CompileImpl, so publish its
    // freshly-created handle through the Execute-role output before descriptor consumers run.
    if (glyphOutlineBufferDirty_ && GetDevice() != nullptr) {
        RefreshGlyphOutlineBuffer();
        glyphOutlineBufferDirty_ = false;
    }
    if (recipeTablesDirty_ && GetDevice() != nullptr) {
        RefreshRecipeTapeBuffer();
        RefreshRecipeMetaAndOccupancyBuffers();
        recipeTablesDirty_ = false;
    }
    ctx.Out(BodyOctreeSceneNodeConfig::GLYPH_OUTLINE_BUFFER, glyphOutlineBuffer_);
    ctx.Out(BodyOctreeSceneNodeConfig::GLYPH_OUTLINE_FLAT_BUFFER, glyphOutlineFlatBuffer_);
    ctx.Out(BodyOctreeSceneNodeConfig::RECIPE_TAPE_BUFFER, recipeTapeBuffer_);
    ctx.Out(BodyOctreeSceneNodeConfig::RECIPE_META_BUFFER, recipeMetaBuffer_);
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
        ctx.Out(BodyOctreeSceneNodeConfig::OCTREE_OCCUPANCYGRID_BUFFER, occupancyGridBuffer_);
        ctx.Out(BodyOctreeSceneNodeConfig::RECIPE_CHUNK_BUFFER,       recipeChunkBuffer_);
        ctx.Out(BodyOctreeSceneNodeConfig::RECIPE_TAPE_BUFFER,        recipeTapeBuffer_);
        ctx.Out(BodyOctreeSceneNodeConfig::RECIPE_META_BUFFER,        recipeMetaBuffer_);
        ctx.Out(BodyOctreeSceneNodeConfig::GLYPH_OUTLINE_BUFFER, glyphOutlineBuffer_);
        ctx.Out(BodyOctreeSceneNodeConfig::GLYPH_OUTLINE_FLAT_BUFFER, glyphOutlineFlatBuffer_);
        // Publish shell handles with the config created from the same complete pool.
        ctx.Out(BodyOctreeSceneNodeConfig::SHELL_DATA_BUFFER, shellDataBuffer_);
        ctx.Out(BodyOctreeSceneNodeConfig::SHELL_LOOKUP_BUFFER, shellLookupBuffer_);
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
        ctx.Out(BodyOctreeSceneNodeConfig::RTQUERY_TLAS, rtQueryTlas_);
    }
}

void BodyOctreeSceneNode::TypedDeviceReleaseImpl(TypedCleanupContext& ctx) {
    // Device-scoped: kept across recompiles (CleanupImpl does not touch it); released on device
    // loss and shutdown.
    // CRITICAL: these buffers must never be freed by a recompile (in-flight GPU objects; the
    // WSL/Dozen VM-panic trap), which is why they live here and not in TypedCleanupImpl.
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
                                               bool publishingShellGeneration) {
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
    const bool finePayloadReady = publishingShellGeneration || concatenated_.channelPool.empty();
    const bool populateBricks = residencyRequested_ && finePayloadReady &&
        !concatenated_.bricks.empty();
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
    Vixen::SVO::RetainWholesalePayload(wholesaleAvailability_, Vixen::SVO::WholesalePayloadMask(),
        concatenated_.channelPool.size(), concatenated_.brickGridLookup.size(),
        Fnv1a64(concatenated_.channelPool), Fnv1a64(concatenated_.brickGridLookup));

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

    const VkDeviceSize recipeChunkSize = std::max<VkDeviceSize>(
        recipeChunkBoxes_.size() * sizeof(Vixen::SVO::Recipe::RecipeChunkAabb), 1);
    recipeChunkCount_ = static_cast<uint32_t>(recipeChunkBoxes_.size());
    recipeChunkCapacity_ = recipeChunkSize;
    CreateHostBuffer(device, recipeChunkSize,
        VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
        recipeChunkBoxes_.empty() ? nullptr : recipeChunkBoxes_.data(),
        recipeChunkBuffer_, recipeChunkMemory_, "recipe chunk AABB SSBO");

    const VkDeviceSize recipeTapeSize = editorRecipeTapeRoute_ ? std::max<VkDeviceSize>(
        recipeTape_.size() * sizeof(YkRecipeGpuTapeInstruction), 1) : 0;
    if (editorRecipeTapeRoute_) CreateHostBuffer(device, recipeTapeSize,
        VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
        recipeTape_.empty() ? nullptr : recipeTape_.data(),
        recipeTapeBuffer_, recipeTapeMemory_, "recipe operand tape SSBO");
    recipeTapeCapacity_ = recipeTapeSize;

    const VkDeviceSize recipeMetaSize = editorRecipeTapeRoute_ ? std::max<VkDeviceSize>(
        recipeMeta_.size() * sizeof(Vixen::SVO::Recipe::RecipeMetaRowGpu), 1) : 0;
    if (editorRecipeTapeRoute_) CreateHostBuffer(device, recipeMetaSize,
        VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
        recipeMeta_.empty() ? nullptr : recipeMeta_.data(),
        recipeMetaBuffer_, recipeMetaMemory_, "recipe metadata SSBO");
    recipeTablesDirty_ = false;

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
    RecordWholeBufferUpload(static_cast<uint64_t>(recipeChunkSize));
    if (editorRecipeTapeRoute_) {
        RecordWholeBufferUpload(static_cast<uint64_t>(recipeTapeSize));
        RecordWholeBufferUpload(static_cast<uint64_t>(recipeMetaSize));
    }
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
                  std::to_string(static_cast<uint64_t>(glyphOutlineSize)) + "B, recipeChunks=" +
                  std::to_string(static_cast<uint64_t>(recipeChunkSize)) + "B, recipeTape=" +
                  std::to_string(static_cast<uint64_t>(recipeTapeSize)) + "B, recipeMeta=" +
                  std::to_string(static_cast<uint64_t>(recipeMetaSize)) + "B)");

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
        const uint64_t poolHash   = Fnv1a64(concatenated_.channelPool);
        const uint64_t lookupHash = Fnv1a64(concatenated_.brickGridLookup);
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

void BodyOctreeSceneNode::EnsureRingAllocated(VulkanDevice* device,
                                               VkDeviceSize transformCapacity,
                                               VkDeviceSize materialCapacity) {
    const VkDeviceSize motionCapacity = motionGuidesEnabled_
        ? std::max<VkDeviceSize>(sizeof(Vixen::Gpu::BodyInstanceMotion), instanceMotions_.size() * sizeof(Vixen::Gpu::BodyInstanceMotion)) : 0;
    if (transformPerFrame_.IsInitialized() && materialPerFrame_.IsInitialized() &&
        transformCapacity <= transformRingCapacity_ && materialCapacity <= materialRingCapacity_ &&
        (!motionGuidesEnabled_ || (motionPerFrame_.IsInitialized() && motionCapacity <= motionRingCapacity_))) {
        NODE_LOG_INFO("[BodyOctreeSceneNode] Reusing persistent instance rings (transforms=" +
                      std::to_string(static_cast<uint64_t>(transformRingCapacity_)) +
                      "B, materials=" + std::to_string(static_cast<uint64_t>(materialRingCapacity_)) + "B)");
        return;
    }

    // Grow path: we must wait for all in-flight frames before destroying and recreating
    // the ring. This is a RARE path (capacity overflow), not the per-frame path.
    if (transformPerFrame_.IsInitialized() || materialPerFrame_.IsInitialized()) {
        NODE_LOG_INFO("[BodyOctreeSceneNode] Growing instance rings — vkDeviceWaitIdle");
        vkDeviceWaitIdle(device->device);
        transformPerFrame_.Cleanup();
        materialPerFrame_.Cleanup();
        motionPerFrame_.Cleanup();
        motionRingCapacity_ = 0;
        transformRingCapacity_ = 0;
        materialRingCapacity_ = 0;
    }

    // Allocate fresh, separately sized rings of kRingSize storage buffers.
    transformPerFrame_.Initialize(device, kRingSize);
    materialPerFrame_.Initialize(device, kRingSize);
    if (motionGuidesEnabled_) motionPerFrame_.Initialize(device, kRingSize);
    for (uint32_t i = 0; i < kRingSize; ++i) {
        transformPerFrame_.CreateStorageBuffer(i, transformCapacity);
        materialPerFrame_.CreateStorageBuffer(i, materialCapacity);
        if (motionGuidesEnabled_) motionPerFrame_.CreateStorageBuffer(i, motionCapacity);
    }
    transformRingCapacity_ = transformCapacity;
    materialRingCapacity_ = materialCapacity;
    motionRingCapacity_ = motionCapacity;
    materialDirty_.assign(kRingSize, true);
    materialDirtyRows_.assign(kRingSize, {0u, 0u});

    NODE_LOG_INFO("[BodyOctreeSceneNode] Allocated instance rings: " +
                  std::to_string(kRingSize) + " x " +
                  std::to_string(static_cast<uint64_t>(transformCapacity)) +
                  "B transforms and " + std::to_string(static_cast<uint64_t>(materialCapacity)) + "B materials");
}

void BodyOctreeSceneNode::EnsureBoundsAllocated(VulkanDevice* device, VkDeviceSize capacity) {
    if (boundPerFrame_.IsInitialized() && capacity <= boundRingCapacity_) return;
    if (boundPerFrame_.IsInitialized()) {
        vkDeviceWaitIdle(device->device);
        boundPerFrame_.Cleanup();
        boundRingCapacity_ = 0;
    }
    boundPerFrame_.Initialize(device, kRingSize);
    // R860 RL0: InstanceRecipe and InstanceBand rows per instance at the bound ring's capacity.
    const VkDeviceSize instanceRows = capacity / sizeof(Vixen::Codegen::Gpu::InstanceBound);
    recipePerFrame_.Cleanup();
    bandPerFrame_.Cleanup();
    recipePerFrame_.Initialize(device, kRingSize);
    bandPerFrame_.Initialize(device, kRingSize);
    for (uint32_t i = 0; i < kRingSize; ++i) {
        boundPerFrame_.CreateStorageBuffer(i, capacity);
        recipePerFrame_.CreateStorageBuffer(i, instanceRows * sizeof(Vixen::Codegen::Gpu::InstanceRecipe));
        bandPerFrame_.CreateStorageBuffer(i, instanceRows * sizeof(Vixen::Codegen::Gpu::InstanceBand));
    }
    boundRingCapacity_ = capacity;
    lastReportedBands_.clear();
}

void BodyOctreeSceneNode::EnsureLodBandTableAllocated(VulkanDevice* device, VkDeviceSize capacity) {
    if (lodBandTablePerFrame_.IsInitialized() && capacity <= lodBandTableCapacity_) return;
    if (lodBandTablePerFrame_.IsInitialized()) {
        vkDeviceWaitIdle(device->device);
        lodBandTablePerFrame_.Cleanup();
    }
    lodBandTablePerFrame_.Initialize(device, kRingSize);
    for (uint32_t i = 0; i < kRingSize; ++i) lodBandTablePerFrame_.CreateStorageBuffer(i, capacity);
    lodBandTableCapacity_ = capacity;
    lodBandTableSlotGeneration_.assign(kRingSize, 0u);
}

void BodyOctreeSceneNode::ReportLodBands(uint32_t frameIndex) {
    // The slot's previous frame has completed (the ring is writable), so its bands are final.
    const auto* bands = static_cast<const Vixen::Codegen::Gpu::InstanceBand*>(
        bandPerFrame_.GetUniformBufferMapped(frameIndex));
    const size_t rows = std::min<size_t>(instances_.size(),
        boundRingCapacity_ / sizeof(Vixen::Codegen::Gpu::InstanceBound));
    ++lodBandReportFrame_;
    if (bands == nullptr || lodBandReportFrame_ <= kRingSize) {
        lastReportedBands_.assign(rows, ~0u);
        return;
    }
    uint32_t histogram[kLodBandsPerRecipe] = {};
    uint32_t changed = 0;
    uint32_t firstChanged = ~0u;
    lastReportedBands_.resize(rows, ~0u);
    for (size_t i = 0; i < rows; ++i) {
        const uint32_t band = std::min(bands[i].band, kLodBandsPerRecipe - 1u);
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
    RetireOctreeBuffers(executeFrame);
    concatenated_ = std::move(pool);
    shellCache_ = std::move(shell);
    publishedEmitterRootPowers_ = std::move(emitterRootPowers);
    emitterTableDirty_ = true;
    octreesBuilt_ = true;

    // CreateOctreeBuffers allocates fresh handles and a config buffer for this exact
    // compact pool. Retired handles stay alive for kRingSize executes, so an in-flight
    // frame can keep using the old generation while the new one becomes visible.
    CreateOctreeBuffers(device, /*publishingShellGeneration=*/true);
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
    const double producerMs = std::chrono::duration<double, std::milli>(finished - workerStart).count();
    payload.metrics = {bricks, shellBricks, bytes, workerCount, deriveMs, producerMs};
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
void BodyOctreeSceneNode::RetireOctreeBuffers(uint64_t retiredAtFrame) {
    RetiredBufferGeneration gen;
    gen.retiredAtFrame = retiredAtFrame;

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
    retire(recipeChunkBuffer_,   recipeChunkMemory_);
    retire(recipeTapeBuffer_,    recipeTapeMemory_);
    retire(recipeMetaBuffer_,    recipeMetaMemory_);
    recipeChunkCapacity_ = 0;
    recipeChunkCount_ = 0;
    retire(glyphOutlineBuffer_,  glyphOutlineMemory_);
    retire(glyphOutlineFlatBuffer_, glyphOutlineFlatMemory_);

    // The RT acceleration structure references the shell/proxy source about to be replaced.
    // Its AS handles and tracked buffer allocations are retired on the SAME clock so a still
    // in-flight shadow wave cannot dereference a freed TLAS (the exact hazard the old
    // vkDeviceWaitIdle-before-DestroyRtQueryTlas guarded).
    for (RtQueryBlas& blas : rtQueryBlas_) {
        if (blas.handle != VK_NULL_HANDLE) gen.accelStructures.push_back(blas.handle);
        gen.allocations.push_back(blas.asAllocation);
        gen.allocations.push_back(blas.aabbAllocation);
    }
    rtQueryBlas_.clear();
    for (RtQueryBlas& blas : rtQueryRecipeBlas_) {
        if (blas.handle != VK_NULL_HANDLE) gen.accelStructures.push_back(blas.handle);
        gen.allocations.push_back(blas.asAllocation);
        gen.allocations.push_back(blas.aabbAllocation);
    }
    rtQueryRecipeBlas_.clear();
    if (rtQueryTlas_ != VK_NULL_HANDLE) gen.accelStructures.push_back(rtQueryTlas_);
    gen.allocations.push_back(rtQueryTlasAllocation_);
    gen.allocations.push_back(rtQueryScratchAllocation_);
    gen.allocations.push_back(rtQueryInstanceAllocation_);
    rtQueryTlas_ = VK_NULL_HANDLE;
    rtQueryTlasAllocation_ = {};
    rtQueryScratchAllocation_ = {};
    rtQueryInstanceAllocation_ = {};
    rtQueryTlasBuilt_ = false;
    rtQueryTlasBuiltForInstanceCount_ = -1;
    rtQueryTlasBuiltForOctreeCount_ = 0;
    rtQueryTlasBuiltForGeometryEpoch_ = 0;
    rtQueryTlasBuiltForInstanceEpoch_ = 0;

    if (!gen.buffers.empty() || !gen.accelStructures.empty() || !gen.allocations.empty()) {
        pendingRetire_.push_back(std::move(gen));
        ++retiredBufferGenerationCount_;
    }
}

// OOC R1: destroy retired generations whose retirement is at least kRingSize Execute frames old —
// every frame-in-flight that could still bind them has completed. Mirrors
// WholesaleCapacityArena::Reclaim(completedFrame). executeFrame is monotonic (never wraps in a
// realistic session), so "executeFrame - retiredAtFrame >= kRingSize" is the completion bound.
void BodyOctreeSceneNode::ReclaimRetiredBuffers(uint64_t executeFrame) {
    VulkanDevice* device = GetDevice();
    if (!device) return;
    VkDevice vkDevice = device->device;
    const auto vkDestroyAS = device->fpDestroyAccelerationStructure;

    for (size_t i = 0; i < pendingRetire_.size();) {
        RetiredBufferGeneration& gen = pendingRetire_[i];
        // Execute frames elapsed since retirement (monotonic; retirement stamp <= executeFrame).
        const uint64_t age = executeFrame - gen.retiredAtFrame;
        if (age < kRingSize) { ++i; continue; }  // some frame that bound it may still be in flight

        for (VkAccelerationStructureKHR as : gen.accelStructures) {
            if (vkDestroyAS && as != VK_NULL_HANDLE) vkDestroyAS(vkDevice, as, nullptr);
        }
        for (ResourceManagement::BufferAllocation& alloc : gen.allocations) {
            device->FreeBuffer(alloc);
        }
        for (auto& [buf, mem] : gen.buffers) {
            if (buf != VK_NULL_HANDLE) vkDestroyBuffer(vkDevice, buf, nullptr);
            if (mem != VK_NULL_HANDLE) vkFreeMemory(vkDevice, mem, nullptr);
        }
        NODE_LOG_INFO("[BodyOctreeSceneNode] ReclaimRetiredBuffers: freed retired generation "
                      "(retiredAtFrame=" + std::to_string(gen.retiredAtFrame) +
                      " executeFrame=" + std::to_string(executeFrame) + ")");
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
    return Vixen::SVO::DeriveShellPool(source, params);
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
    std::cout << "[UploadLedger] body=whole-buffer level=whole-buffer-payload bytes="
              << bytes << " events=1" << std::endl;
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
    recipeChunkCapacity_ = 0;
    recipeChunkCount_ = 0;
    destroy(recipeChunkBuffer_, recipeChunkMemory_);
    destroy(recipeTapeBuffer_,  recipeTapeMemory_);
    destroy(recipeMetaBuffer_,  recipeMetaMemory_);
    destroy(glyphOutlineBuffer_,  glyphOutlineMemory_);  // R631
    destroy(glyphOutlineFlatBuffer_, glyphOutlineFlatMemory_); // R768
}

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
// (same struct fills, same synchronous submit-and-wait -- this runs at most once per
// scene-identity change, not per frame, so synchronous is fine here too).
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

    NODE_LOG_INFO("[BodyOctreeSceneNode] RayQueryLighting: (re)building proxy-AABB "
                   "TLAS (" + std::to_string(concatenated_.count) + " octrees, " +
                   std::to_string(instances_.size()) + " instances)");

    if (rtQueryTlasBuilt_) {
        // FrameSync guards ordinary buffer hazards, while the AS handle is an
        // opaque graph resource. Wait at this rare epoch transition before
        // retiring it, so a previous in-flight shadow wave cannot dereference
        // the old TLAS during destruction.
        vkDeviceWaitIdle(device->device);
    }
    DestroyRtQueryTlas();

    VkDevice   vkDevice = device->device;
    const auto vkCreateAS = device->fpCreateAccelerationStructure;
    const auto vkGetASBuildSizes = device->fpGetAccelerationStructureBuildSizes;
    const auto vkCmdBuildAS = device->fpCmdBuildAccelerationStructures;
    const auto vkGetASDeviceAddress = device->fpGetAccelerationStructureDeviceAddress;
    if (!vkCreateAS || !vkGetASBuildSizes || !vkCmdBuildAS || !vkGetASDeviceAddress) {
        NODE_LOG_WARNING("[BodyOctreeSceneNode] RayQueryLighting: RT function pointers "
                          "failed to resolve despite CapabilityGraph selection -- using DDA twin");
        return;
    }

    // One-time command pool for the build submits below (destroyed by the last build's release).
    VkCommandPoolCreateInfo poolInfo{};
    poolInfo.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    poolInfo.flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT;
    poolInfo.queueFamilyIndex = device->graphicsQueueIndex;
    VkCommandPool buildPool = VK_NULL_HANDLE;
    VK_CHECK_THROW(vkCreateCommandPool(vkDevice, &poolInfo, nullptr, &buildPool), "[BodyOctreeSceneNode] EnsureRtQueryTlasBuilt: vkCreateCommandPool failed");

    // R715: each build rides the graph's submission stream instead of submit plus wait idle. The
    // command buffer (and a BLAS's scratch) is released once the queue timeline reaches it; queue
    // order plus the barriers recorded in the TLAS command order the TLAS after every BLAS and
    // every later frame read after the TLAS.
    auto submitOneShot = [&](VkCommandBuffer cmd, std::function<void()> release) {
        VK_CHECK_THROW(GetOwningGraph()->SubmitOneShot(this, buildPool, cmd, std::move(release)), "[BodyOctreeSceneNode] EnsureRtQueryTlasBuilt: vkQueueSubmit failed");
    };
    // A failure path must not destroy the pool under its still-pending BLAS command buffers.
    auto releasePool = [&] {
        (void)GetOwningGraph()->ReleaseAfterIssued(
            this, [vkDevice, buildPool] { vkDestroyCommandPool(vkDevice, buildPool, nullptr); });
    };
    auto beginOneShot = [&]() {
        VkCommandBufferAllocateInfo allocInfo{};
        allocInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
        allocInfo.commandPool = buildPool;
        allocInfo.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        allocInfo.commandBufferCount = 1;
        VkCommandBuffer cmd = VK_NULL_HANDLE;
        vkAllocateCommandBuffers(vkDevice, &allocInfo, &cmd);
        VkCommandBufferBeginInfo beginInfo{};
        beginInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        beginInfo.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        vkBeginCommandBuffer(cmd, &beginInfo);
        return cmd;
    };

    auto buildAabbBlas = [&](RtQueryBlas& blas,
                             const std::vector<VkAabbPositionsKHR>& aabbs,
                             const char* label) {
        if (aabbs.empty()) return;
        blas.aabbBytes = static_cast<VkDeviceSize>(aabbs.size() * sizeof(VkAabbPositionsKHR));
        CreateDeviceAddressBuffer(device,
            static_cast<VkDeviceSize>(aabbs.size() * sizeof(VkAabbPositionsKHR)),
            VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR,
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
            blas.aabbAllocation, label);
        void* mapped = device->MapBuffer(blas.aabbAllocation);
        if (!mapped) throw std::runtime_error("[BodyOctreeSceneNode] failed to map tracked RT AABBs");
        std::memcpy(mapped, aabbs.data(), aabbs.size() * sizeof(VkAabbPositionsKHR));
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
        uint32_t primitiveCount = static_cast<uint32_t>(aabbs.size());
        VkAccelerationStructureBuildSizesInfoKHR sizeInfo{};
        sizeInfo.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR;
        vkGetASBuildSizes(vkDevice, VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR,
                          &buildInfo, &primitiveCount, &sizeInfo);
        CreateDeviceAddressBuffer(device, sizeInfo.accelerationStructureSize,
            VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR,
            VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, blas.asAllocation, label);
        blas.blasBytes = sizeInfo.accelerationStructureSize;
        ResourceManagement::BufferAllocation scratchAllocation;
        CreateDeviceAddressBuffer(device, sizeInfo.buildScratchSize,
            VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
            scratchAllocation, "RTAccelStructures BLAS scratch");
        VkAccelerationStructureCreateInfoKHR createInfo{};
        createInfo.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR;
        createInfo.buffer = blas.asAllocation.buffer;
        createInfo.size = sizeInfo.accelerationStructureSize;
        createInfo.type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR;
        VK_CHECK_THROW(vkCreateAS(vkDevice, &createInfo, nullptr, &blas.handle), "[BodyOctreeSceneNode] EnsureRtQueryTlasBuilt: vkCreateAccelerationStructureKHR (BLAS) failed");
        buildInfo.dstAccelerationStructure = blas.handle;
        buildInfo.scratchData.deviceAddress = scratchAllocation.deviceAddress != 0
            ? scratchAllocation.deviceAddress
            : GetBufferDeviceAddress(device, scratchAllocation.buffer);
        VkAccelerationStructureBuildRangeInfoKHR rangeInfo{};
        rangeInfo.primitiveCount = primitiveCount;
        const VkAccelerationStructureBuildRangeInfoKHR* pRangeInfo = &rangeInfo;
        VkCommandBuffer cmd = beginOneShot();
        vkCmdBuildAS(cmd, 1, &buildInfo, &pRangeInfo);
        vkEndCommandBuffer(cmd);
        submitOneShot(cmd, [device, scratchAllocation]() mutable { device->FreeBuffer(scratchAllocation); });
        VkAccelerationStructureDeviceAddressInfoKHR addrInfo{};
        addrInfo.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_DEVICE_ADDRESS_INFO_KHR;
        addrInfo.accelerationStructure = blas.handle;
        blas.deviceAddress = vkGetASDeviceAddress(vkDevice, &addrInfo);
    };

    // --- Per-octree BLAS: the compact shell proxy AABBs, in octree-local [0,1]^3 space ---
    // Primitive order is deliberately the shell slot order emitted by ShellDerive. The
    // shader uses the primitive index to address the same compact ChannelPool slot.
    rtQueryBlas_.assign(concatenated_.count, RtQueryBlas{});
    const auto& shellPool = shellCache_;
    uint32_t proxyBase = 0u;

    for (uint32_t oi = 0; oi < concatenated_.count; ++oi) {
        if (oi >= shellPool.perOctree.size()) continue;
        const auto& proxies = shellPool.perOctree[oi].proxyAabbs;
        if (proxies.empty()) continue;  // non-Stored-SDF octrees have no shell proxy set
        RtQueryBlas& blas = rtQueryBlas_[oi];
        blas.proxyBase = proxyBase;
        blas.proxyCount = static_cast<uint32_t>(proxies.size());
        proxyBase += blas.proxyCount;

        std::vector<VkAabbPositionsKHR> aabbs;
        aabbs.reserve(proxies.size());
        for (const auto& proxy : proxies) {
            VkAabbPositionsKHR box{};
            box.minX = proxy.minLocal[0];
            box.minY = proxy.minLocal[1];
            box.minZ = proxy.minLocal[2];
            box.maxX = proxy.maxLocal[0];
            box.maxY = proxy.maxLocal[1];
            box.maxZ = proxy.maxLocal[2];
            aabbs.push_back(box);
        }
        NODE_LOG_INFO("[RtQuery] BLAS proxy source octree=" + std::to_string(oi) +
                      " proxyBase=" + std::to_string(blas.proxyBase) +
                      " proxyCount=" + std::to_string(blas.proxyCount));
        CreateDeviceAddressBuffer(device,
            static_cast<VkDeviceSize>(aabbs.size() * sizeof(VkAabbPositionsKHR)),
            VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR,
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
            blas.aabbAllocation, "RTAccelStructures BLAS proxy AABBs");
        void* mapped = device->MapBuffer(blas.aabbAllocation);
        if (!mapped) throw std::runtime_error("[BodyOctreeSceneNode] failed to map tracked BLAS proxy AABBs");
        std::memcpy(mapped, aabbs.data(), aabbs.size() * sizeof(VkAabbPositionsKHR));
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

        uint32_t primitiveCount = static_cast<uint32_t>(aabbs.size());
        VkAccelerationStructureBuildSizesInfoKHR sizeInfo{};
        sizeInfo.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR;
        vkGetASBuildSizes(vkDevice, VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR,
                           &buildInfo, &primitiveCount, &sizeInfo);

        CreateDeviceAddressBuffer(device, sizeInfo.accelerationStructureSize,
            VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR,
            VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, blas.asAllocation, "RTAccelStructures BLAS");

        ResourceManagement::BufferAllocation scratchAllocation;
        CreateDeviceAddressBuffer(device, sizeInfo.buildScratchSize,
            VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
            scratchAllocation, "RTAccelStructures BLAS scratch");

        VkAccelerationStructureCreateInfoKHR createInfo{};
        createInfo.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR;
        createInfo.buffer = blas.asAllocation.buffer;
        createInfo.size = sizeInfo.accelerationStructureSize;
        createInfo.type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR;
        VK_CHECK_THROW(vkCreateAS(vkDevice, &createInfo, nullptr, &blas.handle), "[BodyOctreeSceneNode] EnsureRtQueryTlasBuilt: vkCreateAccelerationStructureKHR (BLAS) failed");

        buildInfo.dstAccelerationStructure = blas.handle;
        buildInfo.scratchData.deviceAddress = scratchAllocation.deviceAddress != 0
            ? scratchAllocation.deviceAddress
            : GetBufferDeviceAddress(device, scratchAllocation.buffer);

        VkAccelerationStructureBuildRangeInfoKHR rangeInfo{};
        rangeInfo.primitiveCount = primitiveCount;
        const VkAccelerationStructureBuildRangeInfoKHR* pRangeInfo = &rangeInfo;

        VkCommandBuffer cmd = beginOneShot();
        vkCmdBuildAS(cmd, 1, &buildInfo, &pRangeInfo);
        vkEndCommandBuffer(cmd);
        submitOneShot(cmd, [device, scratchAllocation]() mutable { device->FreeBuffer(scratchAllocation); });

        VkAccelerationStructureDeviceAddressInfoKHR addrInfo{};
        addrInfo.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_DEVICE_ADDRESS_INFO_KHR;
        addrInfo.accelerationStructure = blas.handle;
        blas.deviceAddress = vkGetASDeviceAddress(vkDevice, &addrInfo);
    }

    // Procedural recipes use the same compact shell records, but their boxes are
    // already in recipe-local space and therefore do not have an octree config.
    // Keep one BLAS per recipe so TLAS candidates identify both recipe and chunk.
    rtQueryRecipeBlas_.clear();
    for (size_t begin = 0; begin < recipeChunkBoxes_.size();) {
        const uint32_t recipeId = recipeChunkBoxes_[begin].recipeId;
        size_t end = begin + 1;
        while (end < recipeChunkBoxes_.size() && recipeChunkBoxes_[end].recipeId == recipeId) ++end;
        RtQueryBlas blas{};
        blas.procedural = true;
        blas.recipeId = recipeId;
        blas.proxyBase = static_cast<uint32_t>(begin);
        blas.proxyCount = static_cast<uint32_t>(end - begin);
        std::vector<VkAabbPositionsKHR> aabbs;
        aabbs.reserve(end - begin);
        for (size_t i = begin; i < end; ++i) {
            const auto& chunk = recipeChunkBoxes_[i];
            VkAabbPositionsKHR box{};
            box.minX = chunk.minLocal[0]; box.minY = chunk.minLocal[1]; box.minZ = chunk.minLocal[2];
            box.maxX = chunk.maxLocal[0]; box.maxY = chunk.maxLocal[1]; box.maxZ = chunk.maxLocal[2];
            aabbs.push_back(box);
        }
        buildAabbBlas(blas, aabbs, "RTAccelStructures recipe BLAS");
        NODE_LOG_INFO("[RtQuery] BLAS recipe=" + std::to_string(recipeId) +
                      " chunkBase=" + std::to_string(blas.proxyBase) +
                      " chunkCount=" + std::to_string(blas.proxyCount));
        rtQueryRecipeBlas_.push_back(std::move(blas));
        begin = end;
    }
#if UNDERSET_NATIVE_BENCHMARK
    {
        VkDeviceSize sceneAabbBytes = 0;
        VkDeviceSize sceneBlasBytes = 0;
        for (const auto& blas : rtQueryRecipeBlas_) {
            sceneAabbBytes += blas.aabbBytes;
            sceneBlasBytes += blas.blasBytes;
            NODE_LOG_INFO("[RecipeChunkMetrics] recipe=" + std::to_string(blas.recipeId) +
                          " chunks=" + std::to_string(blas.proxyCount) +
                          " aabbBytes=" + std::to_string(blas.aabbBytes) +
                          " blasBytes=" + std::to_string(blas.blasBytes));
            std::printf("[RecipeChunkMetrics] recipe=%u chunks=%u aabbBytes=%llu blasBytes=%llu\n",
                        blas.recipeId, blas.proxyCount,
                        static_cast<unsigned long long>(blas.aabbBytes),
                        static_cast<unsigned long long>(blas.blasBytes));
        }
        NODE_LOG_INFO("[RecipeChunkMetrics] scene recipes=" +
                      std::to_string(rtQueryRecipeBlas_.size()) +
                      " chunks=" + std::to_string(recipeChunkBoxes_.size()) +
                      " aabbBytes=" + std::to_string(sceneAabbBytes) +
                      " blasBytes=" + std::to_string(sceneBlasBytes));
        std::printf("[RecipeChunkMetrics] scene recipes=%zu chunks=%zu aabbBytes=%llu blasBytes=%llu\n",
                    rtQueryRecipeBlas_.size(), recipeChunkBoxes_.size(),
                    static_cast<unsigned long long>(sceneAabbBytes),
                    static_cast<unsigned long long>(sceneBlasBytes));
        std::fflush(stdout);
    }
#endif  // UNDERSET_NATIVE_BENCHMARK

    // --- TLAS: one instance per BodyOctreeSceneNode instance ---
    // The instance owns the parent localToWorld affine; the octree config contributes
    // the child localToWorld. Compose parent × child exactly once for this BLAS instance.
    std::vector<VkAccelerationStructureInstanceKHR> vkInstances;
    vkInstances.reserve(instances_.size());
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
        } else if (inst.material.providerKind == 1u) {
            for (const auto& candidate : rtQueryRecipeBlas_) {
                if (candidate.recipeId == inst.material.recipeId &&
                    candidate.handle != VK_NULL_HANDLE) {
                    sourceBlas = &candidate;
                    break;
                }
            }
            if (!sourceBlas) continue;  // no shell chunks: coarse fallback was not derivable
            // Recipe chunk boxes are emitted in the recipe's local frame, which is
            // the same frame the procedural evaluator receives in TraceWorld.
            localToWorld = inst.transform.localToWorld;
        } else {
            continue;
        }

        VkAccelerationStructureInstanceKHR vkInst{};
        // Keep the explicit parent×child affine and copy its 3x4 rows as-is.
        vkInst.transform = ToVkTransformMatrix(localToWorld);
        // The 24-bit custom index carries the body-instance index in its low byte and
        // the flattened proxy base in the upper 16 bits. This is the only per-instance
        // metadata exposed to a ray-query shader, and recovers both records without a
        // second AS metadata buffer.
        const uint32_t proxyBaseForInstance = sourceBlas->proxyBase;
        if (ii > 0xFFu || proxyBaseForInstance > 0xFFFFu) {
            releasePool();
            throw std::runtime_error(
                "[BodyOctreeSceneNode] RTAccelStructures proxy metadata exceeds VkAccelerationStructureInstanceKHR custom-index capacity");
        }
        vkInst.instanceCustomIndex = (proxyBaseForInstance << 8u) | ii;
        vkInst.mask = 0xFF;
        vkInst.instanceShaderBindingTableRecordOffset = 0;
        vkInst.flags = VK_GEOMETRY_INSTANCE_TRIANGLE_FACING_CULL_DISABLE_BIT_KHR;
        vkInst.accelerationStructureReference = sourceBlas->deviceAddress;
        vkInstances.push_back(vkInst);

    }

    // No Stored-SDF instance (an empty or all-procedural scene) still gets a TLAS:
    // rtQueryTlas is statically used by the ray-query shaders, and a null handle is an
    // invalid descriptor without nullDescriptor. Zero primitives means no ray-query hits.
    CreateDeviceAddressBuffer(device,
        static_cast<VkDeviceSize>(std::max<size_t>(vkInstances.size(), 1u) *
                                  sizeof(VkAccelerationStructureInstanceKHR)),
        VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR,
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
        rtQueryInstanceAllocation_, "RTAccelStructures TLAS instances");
    void* mappedInst = device->MapBuffer(rtQueryInstanceAllocation_);
    if (!mappedInst) throw std::runtime_error("[BodyOctreeSceneNode] failed to map tracked TLAS instances");
    if (!vkInstances.empty())
        std::memcpy(mappedInst, vkInstances.data(), vkInstances.size() * sizeof(VkAccelerationStructureInstanceKHR));
    device->UnmapBuffer(rtQueryInstanceAllocation_);

    VkAccelerationStructureGeometryInstancesDataKHR instancesData{};
    instancesData.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_INSTANCES_DATA_KHR;
    instancesData.data.deviceAddress = rtQueryInstanceAllocation_.deviceAddress != 0
        ? rtQueryInstanceAllocation_.deviceAddress
        : GetBufferDeviceAddress(device, rtQueryInstanceAllocation_.buffer);

    VkAccelerationStructureGeometryKHR tlasGeometry{};
    tlasGeometry.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR;
    tlasGeometry.geometryType = VK_GEOMETRY_TYPE_INSTANCES_KHR;
    tlasGeometry.geometry.instances = instancesData;

    VkAccelerationStructureBuildGeometryInfoKHR tlasBuildInfo{};
    tlasBuildInfo.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR;
    tlasBuildInfo.type = VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR;
    tlasBuildInfo.flags = VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR;
    tlasBuildInfo.mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR;
    tlasBuildInfo.geometryCount = 1;
    tlasBuildInfo.pGeometries = &tlasGeometry;

    uint32_t tlasInstanceCount = static_cast<uint32_t>(vkInstances.size());
    VkAccelerationStructureBuildSizesInfoKHR tlasSizeInfo{};
    tlasSizeInfo.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR;
    vkGetASBuildSizes(vkDevice, VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR,
                       &tlasBuildInfo, &tlasInstanceCount, &tlasSizeInfo);

    CreateDeviceAddressBuffer(device, tlasSizeInfo.accelerationStructureSize,
        VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR,
        VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, rtQueryTlasAllocation_, "RTAccelStructures TLAS");
    CreateDeviceAddressBuffer(device, tlasSizeInfo.buildScratchSize,
        VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
        rtQueryScratchAllocation_, "RTAccelStructures TLAS scratch");

    VkAccelerationStructureCreateInfoKHR tlasCreateInfo{};
    tlasCreateInfo.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR;
    tlasCreateInfo.buffer = rtQueryTlasAllocation_.buffer;
    tlasCreateInfo.size = tlasSizeInfo.accelerationStructureSize;
    tlasCreateInfo.type = VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR;
    if (vkCreateAS(vkDevice, &tlasCreateInfo, nullptr, &rtQueryTlas_) != VK_SUCCESS) {
        releasePool();
        throw std::runtime_error("[BodyOctreeSceneNode] EnsureRtQueryTlasBuilt: vkCreateAccelerationStructureKHR (TLAS) failed");
    }

    tlasBuildInfo.dstAccelerationStructure = rtQueryTlas_;
    tlasBuildInfo.scratchData.deviceAddress = rtQueryScratchAllocation_.deviceAddress != 0
        ? rtQueryScratchAllocation_.deviceAddress
        : GetBufferDeviceAddress(device, rtQueryScratchAllocation_.buffer);

    VkAccelerationStructureBuildRangeInfoKHR tlasRangeInfo{};
    tlasRangeInfo.primitiveCount = tlasInstanceCount;
    const VkAccelerationStructureBuildRangeInfoKHR* pTlasRangeInfo = &tlasRangeInfo;

    VkCommandBuffer tlasCmd = beginOneShot();
    // The BLAS builds were earlier submissions on this queue: make their writes visible to the
    // TLAS build, then the TLAS visible to every later reader (the host no longer waits between).
    VkMemoryBarrier blasBuilt{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    blasBuilt.srcAccessMask = VK_ACCESS_ACCELERATION_STRUCTURE_WRITE_BIT_KHR;
    blasBuilt.dstAccessMask = VK_ACCESS_ACCELERATION_STRUCTURE_READ_BIT_KHR;
    vkCmdPipelineBarrier(tlasCmd, VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR,
                         VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR, 0, 1, &blasBuilt,
                         0, nullptr, 0, nullptr);
    vkCmdBuildAS(tlasCmd, 1, &tlasBuildInfo, &pTlasRangeInfo);
    VkMemoryBarrier tlasBuilt{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    tlasBuilt.srcAccessMask = VK_ACCESS_ACCELERATION_STRUCTURE_WRITE_BIT_KHR;
    tlasBuilt.dstAccessMask = VK_ACCESS_ACCELERATION_STRUCTURE_READ_BIT_KHR | VK_ACCESS_SHADER_READ_BIT;
    vkCmdPipelineBarrier(tlasCmd, VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR,
                         VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &tlasBuilt, 0, nullptr, 0, nullptr);
    vkEndCommandBuffer(tlasCmd);
    submitOneShot(tlasCmd, [vkDevice, buildPool] { vkDestroyCommandPool(vkDevice, buildPool, nullptr); });

    rtQueryTlasBuilt_ = true;
    rtQueryTlasBuiltForInstanceCount_ = instanceCount_;
    rtQueryTlasBuiltForOctreeCount_   = concatenated_.count;
    rtQueryTlasBuiltForGeometryEpoch_ = rtQueryGeometryEpoch_;
    rtQueryTlasBuiltForInstanceEpoch_ = rtQueryInstanceEpoch_;

    NODE_LOG_INFO("[BodyOctreeSceneNode] RayQueryLighting: TLAS built (" +
                   std::to_string(vkInstances.size()) + " instances over " +
                   std::to_string(rtQueryBlas_.size()) + " BLAS)");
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

void BodyOctreeSceneNode::DestroyRtQueryTlas() {
    if (!GetDevice()) {
        rtQueryBlas_.clear();
        rtQueryRecipeBlas_.clear();
        rtQueryTlas_ = VK_NULL_HANDLE;
        rtQueryTlasBuilt_ = false;
        rtQueryTlasBuiltForInstanceCount_ = -1;
        rtQueryTlasBuiltForOctreeCount_ = 0;
        rtQueryTlasBuiltForGeometryEpoch_ = 0;
        rtQueryTlasBuiltForInstanceEpoch_ = 0;
        return;
    }
    VkDevice vkDevice = GetDevice()->device;
    const auto vkDestroyAS = GetDevice()->fpDestroyAccelerationStructure;

    for (RtQueryBlas& blas : rtQueryBlas_) {
        if (vkDestroyAS && blas.handle != VK_NULL_HANDLE) vkDestroyAS(vkDevice, blas.handle, nullptr);
        GetDevice()->FreeBuffer(blas.asAllocation);
        GetDevice()->FreeBuffer(blas.aabbAllocation);
    }
    rtQueryBlas_.clear();

    for (RtQueryBlas& blas : rtQueryRecipeBlas_) {
        if (vkDestroyAS && blas.handle != VK_NULL_HANDLE) vkDestroyAS(vkDevice, blas.handle, nullptr);
        GetDevice()->FreeBuffer(blas.asAllocation);
        GetDevice()->FreeBuffer(blas.aabbAllocation);
    }
    rtQueryRecipeBlas_.clear();

    if (vkDestroyAS && rtQueryTlas_ != VK_NULL_HANDLE) vkDestroyAS(vkDevice, rtQueryTlas_, nullptr);
    rtQueryTlas_ = VK_NULL_HANDLE;
    GetDevice()->FreeBuffer(rtQueryTlasAllocation_);
    GetDevice()->FreeBuffer(rtQueryScratchAllocation_);
    GetDevice()->FreeBuffer(rtQueryInstanceAllocation_);

    rtQueryTlasBuilt_ = false;
    rtQueryTlasBuiltForInstanceCount_ = -1;
    rtQueryTlasBuiltForOctreeCount_ = 0;
    rtQueryTlasBuiltForGeometryEpoch_ = 0;
    rtQueryTlasBuiltForInstanceEpoch_ = 0;
}

void BodyOctreeSceneNode::DestroyBuffers() {
    // OOC R1: final teardown — the device is idle (CleanupImpl(FinalTeardown) is only reached
    // after the app/test drains the queue), so any octree generations still awaiting reclaim can
    // be destroyed unconditionally now. Force the age check to pass by reclaiming against a frame
    // far past every retirement stamp, then free the live buffers as before.
    if (!pendingRetire_.empty()) {
        NODE_LOG_INFO("[BodyOctreeSceneNode] DestroyBuffers: flushing " +
                      std::to_string(pendingRetire_.size()) + " retired octree generation(s)");
        // executeFrame = max stamp + kRingSize guarantees every pending generation is old enough.
        uint64_t drainFrame = 0;
        for (const RetiredBufferGeneration& gen : pendingRetire_) {
            drainFrame = std::max(drainFrame, gen.retiredAtFrame);
        }
        ReclaimRetiredBuffers(drainFrame + kRingSize);
    }

    DestroyOctreeBuffers();
    DestroyRtQueryTlas();  // W-RTQUERY Slice A: no-op when never built (flag off / no capability)

    // Destroy both instance rings via PerFrameResources (mirrors DynamicInstanceBufferNode).
    transformPerFrame_.Cleanup();
    materialPerFrame_.Cleanup();
    motionPerFrame_.Cleanup();
    boundPerFrame_.Cleanup();
    recipePerFrame_.Cleanup();
    bandPerFrame_.Cleanup();
    lodBandTablePerFrame_.Cleanup();
    lodBandTableCapacity_ = 0;
    lodBandTableSlotGeneration_.clear();
    lastReportedBands_.clear();
    motionRingCapacity_ = 0;
    transformRingCapacity_ = 0;
    materialRingCapacity_ = 0;
    boundRingCapacity_ = 0;
    materialDirty_.clear();
    materialDirtyRows_.clear();

    NODE_LOG_INFO("[BodyOctreeSceneNode] All buffers destroyed");
}

} // namespace Vixen::RenderGraph

// Self-registration (M3): registrar kept in this TU; RenderGraphNodes is whole-archived so it is not stripped.
// Required after the M4 app-TU split dropped VulkanGraphApplication::RegisterNodeTypes (which used to
// hand-register this node); BuildRenderGraph now AddNode<BodyOctreeSceneNodeType>s it, so it must be in
// the RegisterAllNodes manifest like every other node.
VIXEN_REGISTER_NODE(Vixen::RenderGraph::BodyOctreeSceneNodeType);
