#pragma once
#include <span>
#include "FrameBuilder.h"
#include <utility>

#include "Core/TypedNodeInstance.h"
#include "Core/NodeType.h"
#include "Core/PerFrameResources.h"
#include "Data/Nodes/BodyOctreeSceneNodeConfig.h"

#include "ShellOctree.h"      // Vixen::SVO::ShellOctree, BuildShellOctree
#include "ShellOctreeGpu.h"   // Vixen::SVO::{Concatenate, ConcatenatedOctrees, BodyInstanceGpu}
#include "ShellDerive.h"      // Vixen::SVO::{DeriveShell, RevalidateShellBricks, ShellDeriveResult}
#include "BrickConfigUpload.h" // generation-keyed brick/config dirty ranges
#include "Recipe/SdfInstruction.h"  // Vixen::SVO::Recipe::SdfInstruction
#include "Recipe/RecipeGpuTables.h"   // R864.1 operand/metadata/occupancy tables
#include "Recipe/RecipeServices.h" // material-capable procedural operand tape ABI
#include "Recipe/generated/GlyphOutlineInstance.g.hpp"
#include "InstanceSort.h"     // Vixen::SVO::SortInstancesFrontToBack (Inc1 M4b)
#include "RecipeEmitterTable.h" // R502.2: Vixen::SVO::{EmitterTable, RecipeEmitterShapes}
#include "Generated/InstanceBound.g.h"
#include "Generated/RecipeLodBand.g.h"
#include "Nodes/RecipeLodBandTable.h"
#include "Nodes/InstanceBoundDerivation.h"
#include "Nodes/DistanceBricks.h"
#include "WholesaleAvailability.h"
#include "Memory/BatchedUploader.h"  // ResourceManagement::UploadHandle/InvalidUploadHandle (Inc1 M4c)
#include "Memory/IMemoryAllocator.h" // tracked RTAccelStructures allocations
#include "KernelDispatch/TaskExecutor.h"

#include <glm/glm.hpp>
#include <array>
#include <cstdint>
#include <cstring>
#include <functional>
#include <future>
#include <memory>
#include <optional>
#include <map>
#include <utility>   // std::pair (OOC R1 retired-buffer ledger)
#include <vector>
#include <vulkan/vulkan.h>

// Forward declarations
namespace Vixen::Vulkan::Resources {
    class VulkanDevice;
}

namespace Vixen::RenderGraph {
namespace RecipeJit {struct Observer;}

constexpr uint32_t kWholePayloadLevel = UINT32_MAX;

/** Copy the canonical row-major affine bytes into Vulkan's 3x4 RT matrix. */
inline VkTransformMatrixKHR ToVkTransformMatrix(const Vixen::SVO::Affine3x4Gpu& affine) {
    static_assert(sizeof(VkTransformMatrixKHR) == sizeof(affine.rows));
    VkTransformMatrixKHR result{};
    std::memcpy(result.matrix, affine.rows, sizeof(affine.rows));
    return result;
}

struct UploadLedgerEntry {
    uint32_t bodyIndex = UINT32_MAX;
    uint32_t level = kWholePayloadLevel;
    uint64_t uploadBytes = 0;
    uint32_t uploadEvents = 0;
    bool wholePayload = true;
};

/**
 * @brief Node type for BodyOctreeSceneNode (SP2 Task 5b).
 */
class BodyOctreeSceneNode;

class BodyOctreeSceneNodeType : public TypedNodeType<BodyOctreeSceneNodeConfig, BodyOctreeSceneNode> {
public:
    BodyOctreeSceneNodeType(const std::string& typeName = "BodyOctreeScene")
        : TypedNodeType<BodyOctreeSceneNodeConfig, BodyOctreeSceneNode>(typeName) {}
    virtual ~BodyOctreeSceneNodeType() = default;

};

/**
 * @brief Uploads the (<=3) per-kind sparse SHELL octrees + a per-body instance SSBO
 *        for the SP2 LOD body renderer (instanced multi-octree ray march).
 *
 * On Compile the node:
 *   1. builds the <=3 per-kind ShellOctrees once (cached as members; they OWN their
 *      world + registry + octree, so they stay alive for the node's lifetime),
 *   2. serializes + concatenates them via Vixen::SVO::Concatenate (cached bytes),
 *   3. creates 4 GPU octree buffers (nodes / bricks / materials SSBOs + config UBO),
 *      host-visible/host-coherent, filled at create time,
 *   4. allocates a RING of kRingSize (= MAX_FRAMES_IN_FLIGHT) instance SSBOs (once,
 *      persistent across recompile; Execute grows the slot it is about to write),
 *   5. publishes the four octree slots plus INSTANCE_BUFFER (ring[0] as a compile-time
 *      placeholder) + INSTANCE_COUNT.
 *
 * Instance seam: the host calls SetInstances(...) which ONLY stashes the vector and
 * sets a dirty flag — it NO LONGER triggers recompile. ExecuteImpl uploads the current
 * instances into ring[frameIndex % kRingSize] every frame and re-emits that buffer on
 * INSTANCE_BUFFER so the descriptor binds the freshly-written, not-in-flight slot.
 *
 * Lifecycle (CRITICAL — see the WSL/Dozen recompile-frees-in-flight VM-panic trap):
 *   - Octree buffers: created once, persist across recompile, destroyed at FinalTeardown.
 *   - Instance ring: allocated once, persists across recompile; destroyed at FinalTeardown.
 *     A slot too small for the staged list is replaced in Execute, after that slot's fence completed.
 *   - No GPU resource that a frame in flight may still read is ever freed.
 *
 * Mirrors DynamicInstanceBufferNode's FR-7 ring pattern exactly.
 */
class BodyOctreeSceneNode : public TypedNode<BodyOctreeSceneNodeConfig> {
public:
    using Base = TypedNode<BodyOctreeSceneNodeConfig>;

    BodyOctreeSceneNode(const std::string& instanceName, NodeType* nodeType);
    ~BodyOctreeSceneNode() override = default;

    /**
     * @brief Push the current per-body instance list (host -> node seam).
     *
     * Stashes the vector and marks a dirty flag. Does NOT trigger recompile.
     * ExecuteImpl uploads the current data into the current frame's ring buffer
     * on every frame — the per-tick recompile cascade is gone entirely.
     */
    void SetLightSource(const LookResolver& look) { look_ = &look; }
    DistanceBricks::Atlas PrepareDistances(const Vixen::SVO::RecipeRegistry& registry,
                                           const RecipeBoundSpheres& bounds) const {
        return DistanceBricks::Bake(registry, bounds, distanceAtlas_);
    }
    void StreamRecipe(uint32_t id,double pixels) {
        if(pixels>0) predictions_[id]=pixels;
        else predictions_.erase(id);
    }
    struct RecipeRuntime;
    VkPipeline SelectRecipePipeline(VkPipeline pipeline, VkPipelineLayout layout, uint32_t frame);
    size_t QueryCount() const { return distanceLayout_->parts.size(); }
    VkBuffer DistanceFrame(uint32_t frame, const DistanceBricks::View& view);
    // Rows hold ranges in the submitted list. The return value counts rows using
    // fallback values or waiting for a recipe. Only a rendered frame reports them.
    uint32_t SetInstances(std::vector<Vixen::SVO::BodyInstanceGpu> instances, std::span<const float> values = {});
    bool UpdateValues(uint32_t first, std::span<const float> values);
    uint32_t FaultyBodies() const { return recipeValues_.FaultyBodies(); }
    std::span<const float> GetRecipeValues() const { return recipeValues_.Values(); }
    std::span<const float> GetHostRecipeValues() const { return recipeValues_.HostValues(); }
    std::span<const float> InstanceInputs(uint32_t row) const {
        const auto& material = instanceMaterials_.at(row);
        if (material.providerKind != Vixen::SVO::PROVIDER_PROCEDURAL ||
            material.recipeId == Vixen::SVO::kUnknownRecipe) return {};
        return recipeValues_.Inputs(material.recipeId, material.parameterStart - occupancyGrid_.size());
    }

    /**
     * Row delta (R864.4 / RE5): overwrite the listed rows of the staged list. Touches only those rows in the transform/material/motion streams, marks
     * only that material row range dirty per ring slot, and bumps the RT-query TLAS epoch
     * only when a row's transform, provider kind, octree index or recipe id changed.
     * Returns false (nothing changed) if a row does not fit the current list; the
     * caller then falls back to SetInstances.
     */
    bool UpdateInstanceRows(std::span<const Vixen::SVO::BodyInstanceRowDelta> rows);

    // TLAS rebuild requests so far (diagnostic; the bench reads the delta around an edit).
    uint64_t GetInstanceEpoch() const { return rtQueryInstanceEpoch_; }
    // Ray-query structures built so far, and how often this node waited for the whole device.
    struct RtQueryBuildCounts {
        uint64_t blas = 0;
        uint64_t tlas = 0;
        uint64_t deviceWaits = 0;
    };
    const RtQueryBuildCounts& GetRtQueryBuildCounts() const { return rtQueryBuildCounts_; }
    void SetMotionGuidesEnabled(bool enabled) { motionGuidesEnabled_ = enabled; RefreshInstanceStreams(); }

    /// Instances the host asked for (the size of the last SetInstances list).
    int32_t RequestedInstanceCount() const { return instanceCount_; }
    int32_t MarchedInstanceCount() const {
        const auto* count = GetOutput(BodyOctreeSceneNodeConfig::INSTANCE_COUNT.index);
        return count ? count->GetHandle<int32_t>() : 0;
    }

    /**
     * @brief Reorder the current instance list front-to-back by distance from
     *        `cameraPos` (Sparse-Mip ESVO LOD Inc1 M4b).
     *
     * The shader's per-ray occlusion reject (BodyInstanceRayMarch.comp's
     * `gridT.x > bestT` check against the running nearest-hit) only saves
     * traversal work if closer instances are visited before farther ones in the
     * instance loop — i.e. the array itself must already be near-to-far ordered,
     * not sorted per-ray (that would defeat the point of a cheap, once-per-frame
     * CPU sort). Call after SetInstances (or whenever the camera moves enough to
     * change ordering) and before the next Execute uploads the ring slot.
     */
    void SortInstancesFrontToBack(const glm::vec3& cameraPos);

    /**
     * @brief Read back the current per-body instance list (Sparse-Mip ESVO LOD Inc1 M4c).
     *
     * Lets a host-side residency trigger (VulkanGraphApplication::UpdateBodySceneResidency)
     * evaluate distance/frustum/resolvability per instance without the host needing to
     * separately track whatever it last passed to SetInstances.
     */
    const std::vector<Vixen::SVO::BodyInstanceGpu>& GetInstances() const { return instances_; }

    /**
     * @brief Recipe-Live-App-Bucketed-Dispatch Inc4 M3: read the per-body instance ring
     * material stream's VkBuffer handle for a given ring slot (defaults to slot 0), for a caller
     * OUTSIDE the render graph's own per-frame Execute cycle (e.g. PreTick's specialized-
     * pipeline descriptor-set wiring, which runs before FrameSyncNode advances the live
     * frame index this frame). Same underlying accessor ExecuteImpl itself uses
     * (materialPerFrame_.GetUniformBuffer(frameIndex)) — this is a read-only convenience, not a
     * new upload/write path; the ring slot's CONTENT is still written only by ExecuteImpl.
     */
    VkBuffer GetInstanceBufferHandle(uint32_t ringSlot = 0) const {
        return materialPerFrame_.GetUniformBuffer(ringSlot % kRingSize);
    }
    VkBuffer GetInstanceMaterialBufferHandle(uint32_t ringSlot = 0) const {
        return materialPerFrame_.GetUniformBuffer(ringSlot % kRingSize);
    }
    VkBuffer GetInstanceTransformBufferHandle(uint32_t ringSlot = 0) const {
        return transformPerFrame_.GetUniformBuffer(ringSlot % kRingSize);
    }
    // The transform rows a ring slot holds now (host-visible); null before the ring exists.
    const Vixen::SVO::BodyInstanceTransformGpu* GetInstanceTransformRows(uint32_t ringSlot) const {
        return static_cast<const Vixen::SVO::BodyInstanceTransformGpu*>(
            transformPerFrame_.GetUniformBufferMapped(ringSlot % kRingSize));
    }
    VkBuffer GetGlyphOutlineBufferHandle() const { return glyphOutlineBuffer_; }
    VkBuffer GetGlyphOutlineFlatBufferHandle() const { return glyphOutlineFlatBuffer_; }

    /**
     * @brief Inject an SdfInstruction recipe for octree 0's bake.
     *
     * When non-empty and VIXEN_STORED_SDF_DEMO is set, octree 0 is baked via
     * BakeRecipeInstructionsToSdfWorld instead of the hardcoded analytic path.
     * Octrees 1/2 remain on the analytic path. Empty (default) = no change.
     * // ponytail: guard keeps analytic path byte-identical when recipe is absent
     */
    void SetBakeRecipe(std::vector<Vixen::SVO::Recipe::SdfInstruction> prog);

    /**
     * @brief Consume a pre-baked recipe pool (I4.1).
     *
     * When set, EnsureOctreesBuilt bypasses the hardcoded shell/SDF archetypes
     * and uses this pool directly.  Parallels SetBakeRecipe/Rematerialize:
     *   - called pre-Compile  → pool is used on next Compile;
     *   - called post-Compile → sets recipeDirty_ so ExecuteImpl re-materializes.
     */
    void SetRecipePool(Vixen::SVO::ConcatenatedOctrees pool);
    void SetRecipePoolProducer(std::function<Vixen::SVO::ConcatenatedOctrees()> producer);

    // Runtime material-table seam: replaces only the persistent slot-indexed MaterialBuffer.
    // The setter is safe before or after Compile; a post-Compile change is refreshed at the next
    // Execute safe point and never marks a shader pipeline dirty.
    void SetMaterialTable(std::vector<std::uint8_t> tableBytes);

    // Frame-boundary publication after all readers of the previous version finish.
    static Vixen::SVO::RecipeValues BuiltinValues();
    struct RecipeTables {
        Vixen::SVO::RecipeValues values = BuiltinValues();
        DistanceBricks::Atlas atlas;
        std::shared_ptr<DistanceBricks::Layout> layout;
        std::vector<Yeroket::Sdf::Kernels::GlyphOutlineInstance> glyphs;
        std::vector<uint32_t> bake;
        Vixen::SVO::RecipeEmitterShapes emitters;
        RecipeBoundSpheres bounds;
        RecipeLodBandTable bands;
    };

    using Bodies=std::vector<Vixen::SVO::BodyInstanceGpu>;
    using View=DistanceBricks::View;
    using Layout=DistanceBricks::Layout;
    struct Product {
        Vixen::SVO::Recipe::CompiledRecipes code;
        std::shared_ptr<Vixen::SVO::RecipeRegistry> registry;
        RecipeTables tables;
    };
    static RecipeTables PrepareTables(const Vixen::SVO::RecipeRegistry& registry,
        const Vixen::SVO::Recipe::CompiledRecipes& code, float tolerance,
        const DistanceBricks::Atlas& previous);
    static Layout Assemble(DistanceBricks::Key key,const Bodies& bodies,
        const RecipeBoundSpheres& bounds,const RecipeLodBandTable& bands,
        const DistanceBricks::Atlas& atlas,std::shared_ptr<const Layout> previous,
        std::span<const float> hostValues = {});
    auto AtlasSnapshot() const { return distanceAtlas_; }
    auto Sources() const { return distanceLayout_; }
    auto CurrentKey() const {
        auto key = distanceLayout_ ? distanceLayout_->key : DistanceBricks::Key{};
        key.instances = rtQueryInstanceEpoch_;
        key.recipe = distanceSerial_;
        // Re-evaluate the authored direction if the next publication
        // removes or replaces the current distant emitter.
        key.sun=DistanceBricks::KeyDirection(look_);
        return key;
    }
    void Adopt(Layout layout);
    // Parameters live with the fenced slot. Activation may fail, so no
    // live scene state or mapped bytes change until it returns successfully.
    void PublishRecipes(Vixen::SVO::Recipe::RecipePublication& programs, uint64_t serial,
                        RecipeTables tables, const std::function<void()>& activate,
                        const std::function<void(std::string_view)>& checkpoint = {});

    // Pre-compile input for stored scenes and standalone LOD overrides.
    void SetOccupancyGrid(std::vector<float> concatenatedGrid);
    void SetRecipeLodBands(RecipeLodBandTable table);

    /**
     * @brief R502.2 — recipe + sparse emitter CDFs and EmitterTotals for the CURRENT instance
     * list and octree pool. Rebuilt lazily when instances, shapes or the mip stream change.
     */
    [[nodiscard]] const Vixen::SVO::EmitterTable& GetEmitterTable();

    /**
     * @brief Surface-Shell ESVO cache — brick-layer dilation of the SURFACE set.
     *
     * Clamped to [1,3]; default 1 (minimal sound 26-neighbour invariant). Sizes
     * the derived reachable-shell cache, NOT SdfBake's bandVoxels. On a live node,
     * requests an asynchronous replacement generation while the current one remains
     * published until Execute reaches its safe point.
     */
    void SetShellThickness(uint32_t dilation);

    /**
     * @brief Surface-Shell producer — value-edit one source brick's SDF lane.
     *
     * Applies the edit to the CPU source snapshot and requests a complete asynchronous
     * shell generation. The current published generation stays immutable and renderable
     * until Execute observes the producer future at its safe point and swaps in the new
     * buffers. Fresh buffers are used for the replacement, so no host write can overlap
     * an in-flight frame. Membership-changing edits are handled by the same full derive.
     *
     * @return false (nothing written, nothing marked) if the pool/brick/SDF channel is
     *         invalid or sdf512 holds fewer than kVoxelsPerBrick values.
     */
    bool EditSourceBrickSdf(uint32_t brickId, const std::vector<float>& sdf512);

    /// Accessors for verification/tests (no GPU needed). ShellCache returns octree
    /// 0's derivation; ShellPool returns the complete published compact pool.
    [[nodiscard]] const Vixen::SVO::ShellDeriveResult& ShellCache() const {
        static const Vixen::SVO::ShellDeriveResult kEmpty{};
        const auto& po = shellCache_.perOctree;
        return po.empty() ? kEmpty : po[0];
    }
    [[nodiscard]] const Vixen::SVO::ShellPool& ShellPool() const { return shellCache_; }
    [[nodiscard]] uint32_t ShellDilation() const { return shellDilation_; }
    [[nodiscard]] uint64_t ShellFullDeriveCount() const { return shellFullDeriveCount_; }
    [[nodiscard]] bool HasPublishedShellGeneration() const { return published_.has_value(); }
    [[nodiscard]] uint64_t PublishedShellGeneration() const { return published_.value_or(0u); }
    [[nodiscard]] uint64_t ShellRevalidateCount() const { return shellRevalidateCount_; }
    [[nodiscard]] uint64_t ProxyAabbUploadCount() const { return proxyAabbUploadCount_; }

    /// Lazy-Procedural-Delta-Baseline Inc0 M2 Task 4: current residency state (CPU-observable,
    /// no GPU needed) — reflects the capability-derived default once EnsureOctreesBuilt has run,
    /// or whatever RequestBrickResidency last explicitly set.
    [[nodiscard]] bool IsResidencyRequested() const { return residencyRequested_; }

    /// Lazy-Procedural-Delta-Baseline Inc1 M4 Task 6b: cumulative bytes pushed into GPU
    /// buffers via UploadBrickPool/PollBrickUploadCompletion, split boot (first residency
    /// grant) vs steady-state (any later re-upload, e.g. a residency toggle). Feeds the
    /// perf-CSV writer's byte-uploaded columns; CPU-observable, no GPU readback needed.
    [[nodiscard]] uint64_t BootBytesUploaded() const { return bootBytesUploaded_; }
    [[nodiscard]] uint64_t SteadyStateBytesUploaded() const { return steadyStateBytesUploaded_; }
    [[nodiscard]] uint64_t ChannelPoolBytes() const { return concatenated_.channelPool.size(); }
    [[nodiscard]] uint64_t BrickPoolBytes() const { return concatenated_.bricks.size(); }
    [[nodiscard]] uint64_t OctreeConfigBytes() const {
        return concatenated_.configs.size() * sizeof(Vixen::SVO::OctreeConfig);
    }
    [[nodiscard]] uint64_t BrickLookupBytes() const { return concatenated_.brickGridLookup.size(); }
    [[nodiscard]] uint64_t MipPoolBytes() const { return concatenated_.mipPool.size(); }
    [[nodiscard]] uint64_t TierRefBytes() const { return concatenated_.tierRefTable.size() * sizeof(Vixen::SVO::TierRef); }
    [[nodiscard]] uint64_t OccupancyGridBytes() const { return occupancyGrid_.size() * sizeof(float); }
    [[nodiscard]] uint64_t GlyphOutlineBytes() const { return glyphOutlineInstances_.size() * sizeof(Yeroket::Sdf::Kernels::GlyphOutlineInstance); }
    // Sum the byte capacities of every persistent payload buffer, including
    // descriptor-valid 1-byte placeholders and the published shell generation.
    // This is allocation capacity, deliberately independent of readiness.
    [[nodiscard]] uint64_t AllocatedCapacityBytes() const {
        const auto padded = [](size_t bytes) -> uint64_t {
            return static_cast<uint64_t>(bytes == 0 ? 1 : bytes);
        };
        uint64_t total = padded(concatenated_.nodes.size()) + padded(concatenated_.bricks.size()) +
            padded(concatenated_.materials.size()) +
            padded(concatenated_.configs.size() * sizeof(Vixen::SVO::OctreeConfig)) +
            padded((wholesaleAdmissionEnabled_ && !shellCache_.compact.channelPool.empty() &&
                    !shellCache_.compact.brickGridLookup.empty()) ? 0u : concatenated_.channelPool.size()) +
            padded((wholesaleAdmissionEnabled_ && !shellCache_.compact.channelPool.empty() &&
                    !shellCache_.compact.brickGridLookup.empty()) ? 0u : concatenated_.brickGridLookup.size()) +
            padded(concatenated_.mipPool.size()) +
            padded(concatenated_.tierRefTable.size() * sizeof(Vixen::SVO::TierRef)) +
            padded(occupancyGrid_.size() * sizeof(float)) +
            padded(glyphOutlineInstances_.size() * sizeof(Yeroket::Sdf::Kernels::GlyphOutlineInstance));
        total += static_cast<uint64_t>(shellDataCapacity_ + shellLookupCapacity_ +
                                       proxyAabbCapacity_);
        return total;
    }
    [[nodiscard]] const Vixen::SVO::ResidencyState& WholesaleState() const { return wholesaleAvailability_; }
    [[nodiscard]] uint64_t WholesalePairTransferCount() const { return wholesalePairTransferCount_; }
    [[nodiscard]] uint64_t LastWholesaleReusableBytes() const { return lastWholesaleReusableBytes_; }
    [[nodiscard]] const std::vector<UploadLedgerEntry>& UploadLedgerSnapshot() const {
        return uploadLedger_;
    }

    /// True once PollBrickUploadCompletion has observed the GPU-side brick copy actually
    /// complete (BodyOctreeSceneNode.cpp:991) -- NOT the same moment as BootBytesUploaded()
    /// going non-zero, which reflects only that the upload was QUEUED (UploadBrickPool,
    /// same file ~967-968), not that it finished. A caller polling for "is the resident
    /// brick data actually visible to the shader yet" must check THIS, not BootBytesUploaded
    /// (root-caused 2026-07-12: a test that polled BootBytesUploaded() alone stopped
    /// polling the instant the upload was queued, before the GPU copy had landed, then
    /// rendered against still-stale brick data with no error).
    [[nodiscard]] bool IsBrickPoolUploaded() const { return brickPoolUploaded_; }

    /**
     * @brief Request (or release) brick-pool residency (Sparse-Mip ESVO LOD Inc1 M2).
     *
     * Per §0 scope this is per-tree binary: bricksBuffer_ is always allocated at full
     * capacity (CreateOctreeBuffers), but its contents are only populated once residency
     * is requested. Stashes the request and marks dirty — mirrors SetBakeRecipe/
     * SetRecipePool: ExecuteImpl performs the actual BatchedUploader call next frame,
     * never synchronously inside this setter.
     */
    void RequestBrickResidency(bool resident);

    /**
     * @brief Octree level at which this node's brick tier sits (Sparse-Mip ESVO LOD Inc1 M4c).
     *
     * Lets a host-side residency trigger compare minResolvableLevel(...) against the
     * actual brick depth without duplicating kShellDepth's value as a magic number at
     * the call site.
     */
    static constexpr int GetBrickTierLevel() { return kShellDepth; }

protected:
    void TypedSetupImpl(TypedSetupContext& ctx) override;
    void TypedCompileImpl(TypedCompileContext& ctx) override;
    void TypedExecuteImpl(TypedExecuteContext& ctx) override;
    void TypedDeviceReleaseImpl(TypedCleanupContext& ctx) override;

private:
    friend struct RecipeSceneProbe;
    // --- Octree build / serialization (octrees + concatenated bytes cached) ---
    void EnsureOctreesBuilt();                                        // build + concatenate once
    void CreateOctreeBuffers(Vixen::Vulkan::Resources::VulkanDevice* device,
                             bool publishingShellGeneration = false);  // complete pool generation
    void RefreshMaterialTableBuffer();                                 // replace the runtime material table only
    static bool EnsureStorageSlot(PerFrameResources& ring, Vixen::Vulkan::Resources::VulkanDevice* device,
                                  uint32_t slot, VkDeviceSize bytes);
    void EnsureInstanceSlot(Vixen::Vulkan::Resources::VulkanDevice* device, uint32_t slot);
    void ReportLodBands();
    void RefreshInstanceStreams();
    void ReportValueFaults();
    void ReportValueError(const std::string& text);
    static Vixen::SVO::BodyInstanceMaterialGpu BoundMaterial(
        Vixen::SVO::RecipeValues& values, const Vixen::SVO::BodyInstanceGpu& body, uint32_t row, size_t prefix);
    void DestroyBuffers();
    void DestroyOctreeBuffers();   // P2.3: destroy ONLY the 6 octree/channel buffers (ring untouched)
    struct ShellGenerationMetrics;
    void Rematerialize(uint64_t executeFrame,
                       Vixen::SVO::ConcatenatedOctrees pool,
                       Vixen::SVO::ShellPool shell,
                       std::vector<float> emitterRootPowers,
                       const ShellGenerationMetrics& metrics);  // publish a completed producer generation
                                                // (unload(g)+load(g+1); old buffers retire by frame age)
    // OOC R1 (out-of-core residency, design §4.3 rules 1-3): the anti-stutter retire/reclaim
    // path that dissolves Rematerialize's vkDeviceWaitIdle. RetireOctreeBuffers moves the
    // current octree/shell/proxy buffer handles (and the RT AS) into pendingRetire_ stamped
    // with the frame that last bound them, WITHOUT destroying them or waiting; the members are
    // nulled so CreateOctreeBuffers builds a fresh back generation into them. ReclaimRetiredBuffers
    // destroys a retired generation only once kRingSize frames have elapsed since retirement — the
    // conservative "all frames-in-flight that could reference it have completed" bound the instance
    // ring already relies on (no fence needed; mirrors WholesaleCapacityArena::Retire/Reclaim).
    void RetireOctreeBuffers(uint64_t retiredAtFrame);
    void ReclaimRetiredBuffers(uint64_t executeFrame);
    bool UploadBrickPool();        // T-042: ordered brick+config population (ExecuteImpl-only)
    void PollBrickUploadCompletion();  // Inc1 M4c: non-blocking completion check (replaces WaitAllUploads)
    void PublishWholesaleReuse();
    void DeriveResidencyDefaultIfUnset();  // Lazy-Procedural-Delta-Baseline Inc0 M2 Task 4
    void RecordWholeBufferUpload(uint64_t bytes);
    void RecordBrickPoolUpload(uint64_t bytes);

    // --- W-RTQUERY Slice A: per-brick-AABB TLAS for the ray_query traversal backend ---
    // Built (RayQueryLighting capability + policy) once octree buffers AND the demo's
    // per-octree instance list are both known. Hand-rolled (not via
    // CashSystem::AccelerationStructureCacher — that cacher is single-instance/single-AABB-
    // blob shaped; this needs one BLAS per octree's per-brick AABBs plus one TLAS instance
    // per BodyOctreeSceneNode instance with its own local-to-world transform and
    // proxy-base metadata). A changed instance list builds only the instance level (TLAS); a
    // changed shape builds only that shape (BLAS). Neither waits for the device: a replaced
    // structure is freed or reused once the frames that could read it have completed.
    void EnsureRtQueryTlasBuilt(Vixen::Vulkan::Resources::VulkanDevice* device);
    struct RtQueryBuildCommands;
    // Builds the shapes whose boxes changed and retires the replaced ones; true if any was built or removed.
    bool RefreshRtQueryBlas(Vixen::Vulkan::Resources::VulkanDevice* device, RtQueryBuildCommands& commands);
    std::vector<VkAccelerationStructureInstanceKHR> CollectRtQueryInstances() const;
    void BuildRtQueryTlas(Vixen::Vulkan::Resources::VulkanDevice* device, RtQueryBuildCommands& commands,
                          std::vector<VkAccelerationStructureInstanceKHR> instances);
    VkAccelerationStructureKHR CurrentRtQueryTlas() const;
    void DestroyRtQueryTlas();

    // --- Surface-Shell ESVO cache ---
    struct ShellGenerationMetrics {
        uint64_t bricks = 0;
        uint64_t shellBricks = 0;
        uint64_t bytes = 0;
        uint32_t workers = 0;
        double deriveMs = 0.0;
        double producerMs = 0.0;
    };
    struct ShellGenerationPayload {
        Vixen::SVO::ConcatenatedOctrees pool;
        Vixen::SVO::ShellPool shell;
        std::vector<float> emitterRootPowers;
        ShellGenerationMetrics metrics;
    };
    static ShellGenerationPayload BuildShellGenerationPayload(
        Vixen::SVO::ConcatenatedOctrees pool,
        uint32_t shellDilation,
        bool bakeNormals,
        uint32_t workerCount);
    struct ShellGenerationJob {
        std::future<Vixen::KernelDispatch::AsyncRunResult> completion;
        std::shared_ptr<ShellGenerationPayload> payload;
        uint64_t requestId = 0;
    };
    void ScheduleShellGeneration();
    bool PollShellGeneration(uint64_t executeFrame);
    static Vixen::SVO::ShellPool DeriveShellCache(
        const Vixen::SVO::ConcatenatedOctrees& source,
        uint32_t shellDilation,
        bool bakeNormals,
        uint32_t workerCount);
    // Create/refresh the GPU buffers for the complete published shell generation.
    void CreateShellBuffers(Vixen::Vulkan::Resources::VulkanDevice* device);

    // Build constants (one shell per kind; depth/material chosen here).
    static constexpr int      kShellDepth = 6;   // 2^6 = 64 cells/axis
    static constexpr uint32_t kKindCount  = 3;

    // Ring size = frames-in-flight (same as DynamicInstanceBufferNode).
    // Defined in .cpp from FrameSyncNodeConfig::MAX_FRAMES_IN_FLIGHT.
    static const uint32_t kRingSize;

    // Per-kind owning shell octrees (built once, kept alive for the node's lifetime).
    std::vector<Vixen::SVO::ShellOctree>   shellOctrees_;
    Vixen::SVO::ConcatenatedOctrees        concatenated_;
    bool                                   octreesBuilt_ = false;
    bool                                   recipeDirty_  = false;  // P2.3: set by SetBakeRecipe post-Compile; re-materialize on next Execute

    // Sparse-Mip ESVO LOD Inc1 M2: per-tree binary brick residency (§0 scope — not
    // per-brick). bricksBuffer_ is always allocated at full capacity in CreateOctreeBuffers;
    // residencyRequested_ gates whether its contents have actually been populated.
    // brickResidencyDirty_ mirrors recipeDirty_'s pattern: RequestBrickResidency only stashes
    // the request; ExecuteImpl performs the BatchedUploader call next frame.
    //
    // Default TRUE (Inc1 M3 fix — was FALSE at M2 landing, which silently regressed every
    // caller that never calls RequestBrickResidency: no production call site does, so
    // brick population was skipped entirely for the app's default scene and any binary/
    // Procedural/Stored body until M3's shader change made the gap observable
    // (RenderMultiKindBodiesProvesStrideFix failing pre-M3-fix proved this against the real
    // shader). Mip-only ("streaming") behavior is now opt-in via RequestBrickResidency(false),
    // not the silent default — matches pre-Inc1 behavior for every existing caller.
    bool                                    residencyRequested_  = true;
    bool                                    brickPoolUploaded_   = false;
    bool                                    brickResidencyDirty_ = false;
    Vixen::SVO::ResidencyState              wholesaleAvailability_;
    bool                                    wholesaleAdmissionEnabled_ = false;
    uint64_t                                wholesalePairTransferCount_ = 0;
    uint64_t                                lastWholesaleReusableBytes_ = 0;

    // Lazy-Procedural-Delta-Baseline Inc0 M2 Task 4: latch marking that residencyRequested_
    // was set EXPLICITLY (a real RequestBrickResidency call), as opposed to still holding its
    // constructor default. Set by RequestBrickResidency; cleared by SetRecipePool/SetBakeRecipe
    // (a genuinely new pool is staged — any previous explicit grant no longer applies to it).
    // DeriveResidencyDefaultIfUnset (called once, on the node's first-ever CompileImpl) skips
    // the capability derivation entirely whenever this is set, so a pre-Compile
    // RequestBrickResidency(false)/(true) call (VIXEN_TIER_CROSSING_NONRESIDENT,
    // VIXEN_TIER_ZOOM_DEMO, VIXEN_TIER_CROSSING_DEMO's eager pin) always wins. Deliberately
    // NOT re-evaluated on Rematerialize (SetBakeRecipe/SetRecipePool post-Compile) — Rematerialize
    // never touches residencyRequested_ itself, so a live grant from the app's per-frame
    // residency trigger (UpdateBodySceneResidency) survives an editor-toggle rebuild with the
    // camera unmoved, instead of being silently reset to lazy.
    bool                                    residencyExplicitlyRequested_ = false;

    // Inc1 M4c/T-042: async completion-tracking for the ordered brick-plus-config upload.
    // UploadBrickPool stages brick ranges first and resident-config ranges second in one
    // BatchedUploader submission, then ExecuteImpl polls the single completion handle without
    // blocking. Queue order therefore makes brickResident=1 visible only after brick bytes.
    ResourceManagement::UploadHandle       pendingBrickUploadHandle_  = ResourceManagement::InvalidUploadHandle;
    Vixen::SVO::BrickConfigGenerationState brickConfigUploadState_;
    uint64_t                                brickConfigGeneration_ = 0;

    // Inc1 M4 Task 6b: cumulative brick-pool bytes uploaded, split by whether the FIRST
    // (boot) upload has completed yet. bootBytesUploaded_ latches the size of that first
    // UploadBrickPool call; every subsequent one (a later residency toggle) accumulates
    // into steadyStateBytesUploaded_ instead.
    uint64_t                                bootBytesUploaded_        = 0;
    uint64_t                                steadyStateBytesUploaded_ = 0;
    bool                                    bootUploadRecorded_       = false;
    std::vector<UploadLedgerEntry>          uploadLedger_;

    // Optional recipe for octree 0 (P2.1 materialization). Empty = analytic path.
    std::vector<Vixen::SVO::Recipe::SdfInstruction> bakeRecipe_;

    // I4.1: pre-baked pool from BakeRegistryToPool. When set, EnsureOctreesBuilt
    // skips the hardcoded shell/SDF archetypes and uses this pool directly.
    std::shared_ptr<Vixen::SVO::ConcatenatedOctrees> providedPool_;
    bool                             poolProvided_ = false;
    std::function<Vixen::SVO::ConcatenatedOctrees()> requestedPoolProducer_;
    std::optional<ShellGenerationJob> shellGenerationJob_;
    bool materializationRequested_ = false;
    uint64_t materializationRequestId_ = 0;
    uint64_t nextPublishedGeneration_ = 1;
    std::optional<uint64_t> published_;

    // Lazy-Procedural-Delta-Baseline Inc0 M6 Task 13: concatenated per-recipe occupancy
    // grid, set by SetOccupancyGrid. CPU source of truth for CreateOctreeBuffers' upload —
    // mirrors providedPool_'s "stashed here, consumed at (re)Compile" shape.
    std::vector<float> occupancyGrid_;
    std::vector<Yeroket::Sdf::Kernels::GlyphOutlineInstance> glyphOutlineInstances_;
    std::vector<std::uint32_t> glyphOutlineFlatWords_;
    std::vector<std::uint8_t> materialTableBytes_;
    bool materialTableBufferDirty_ = false;

    // R502.2 emitter table (CPU only in S0). Rebuilt by GetEmitterTable() when dirty or when
    // the concatenated mip stream it read the sparse power lanes from has been replaced.
    Vixen::SVO::RecipeEmitterShapes emitterShapes_;
    RecipeBoundSpheres              recipeBoundSpheres_;  // GB1 InstanceBound source
    RecipeLodBandTable              recipeLodBands_;      // RL0 band table rows + recipe slots
    VkDeviceSize                    occupancyGridCapacity_ = 0;  // bytes of the occupancy grid SSBO
    uint64_t                        recipeLodBandGeneration_ = 1;
    Vixen::SVO::EmitterTable        emitterTable_;
    std::vector<float>              publishedEmitterRootPowers_;
    bool                            emitterTableDirty_ = true;
    const uint8_t*                  emitterTableMipData_ = nullptr;
    size_t                          emitterTableMipSize_ = 0;

    // Current instance list (set by SetInstances; uploaded in ExecuteImpl).
    std::vector<Vixen::SVO::BodyInstanceGpu> instances_;
    Vixen::SVO::RecipeValues recipeValues_ = BuiltinValues();
    std::vector<Vixen::SVO::RecipeValueFault> reportedFaults_;
    bool valueFaultsChanged_ = false;
    std::vector<Vixen::Gpu::BodyInstanceMotion> instanceMotions_;
    bool motionGuidesEnabled_ = false;
    std::vector<Vixen::SVO::BodyInstanceTransformGpu> instanceTransforms_;
    std::vector<Vixen::SVO::BodyInstanceMaterialGpu> instanceMaterials_;
    // int32_t (not uint32_t) to match the shader's reflected `int instanceCount` push-constant field
    // (BodyInstanceRayMarch.comp). The INSTANCE_COUNT slot, this member, and the shader field are all
    // int32_t so the gatherer's reflection-driven any_cast<int32_t> at Execute succeeds.
    int32_t                                  instanceCount_ = 0;

    // --- GPU resources (persistent across recompile; freed only at FinalTeardown) ---
    VkBuffer       nodesBuffer_          = VK_NULL_HANDLE;
    VkDeviceMemory nodesMemory_          = VK_NULL_HANDLE;
    VkBuffer       bricksBuffer_         = VK_NULL_HANDLE;
    VkDeviceMemory bricksMemory_         = VK_NULL_HANDLE;
    VkBuffer       materialsBuffer_      = VK_NULL_HANDLE;
    VkDeviceMemory materialsMemory_      = VK_NULL_HANDLE;
    VkBuffer       configBuffer_         = VK_NULL_HANDLE;
    VkDeviceMemory configMemory_         = VK_NULL_HANDLE;
    // Inc3 M2: generic channel pool buffer (shader binding 11) + brick-grid lookup (shader binding 12).
    // Created with a 1-byte placeholder when concatenated_.channelPool is empty
    // (binary/Procedural path — non-regression invariant: descriptor set always valid).
    VkBuffer       sdfBuffer_            = VK_NULL_HANDLE;
    VkDeviceMemory sdfMemory_            = VK_NULL_HANDLE;
    VkBuffer       brickLookupBuffer_    = VK_NULL_HANDLE;
    VkDeviceMemory brickLookupMemory_    = VK_NULL_HANDLE;
    // Sparse-Mip ESVO LOD Inc1 M3: mip sample pool buffer (shader binding 13).
    // Created with a 1-byte placeholder when concatenated_.mipPool is empty
    // (a tree that was never mip-baked — ConcatenateSdf's plain, non-mip sibling).
    VkBuffer       mipPoolBuffer_        = VK_NULL_HANDLE;
    VkDeviceMemory mipPoolMemory_        = VK_NULL_HANDLE;
    // Tiered-ESVO Inc2 M3: tier-crossing reference table buffer (shader binding 15).
    // Created with a 1-byte placeholder when concatenated_.tierRefTable is empty
    // (the common case — no tree in the scene has any tier-crossing leaves).
    VkBuffer       tierRefTableBuffer_   = VK_NULL_HANDLE;
    VkDeviceMemory tierRefTableMemory_   = VK_NULL_HANDLE;
    // Lazy-Procedural-Delta-Baseline Inc0 M6 Task 13: occupancy grid buffer (shader binding
    // 16). Created with a 1-byte placeholder when occupancyGrid_ is empty (no procedural
    // recipe with a derivable grid registered — the common case for a scene with no
    // recipes, or one with only non-whitelisted-opcode recipes).
    VkBuffer       occupancyGridBuffer_  = VK_NULL_HANDLE;
    VkDeviceMemory occupancyGridMemory_  = VK_NULL_HANDLE;
    // R631: flattened GlyphOutlineInstance SSBO (binding 51 in the shared recipe shaders).
    VkBuffer       glyphOutlineBuffer_   = VK_NULL_HANDLE;
    VkDeviceMemory glyphOutlineMemory_   = VK_NULL_HANDLE;
    VkBuffer       glyphOutlineFlatBuffer_ = VK_NULL_HANDLE;
    VkDeviceMemory glyphOutlineFlatMemory_ = VK_NULL_HANDLE;

    // OOC R1: a MONOTONIC per-node Execute counter — the retire/reclaim clock. It is NOT
    // CURRENT_FRAME_INDEX: FrameSyncNode's index is already reduced mod MAX_FRAMES_IN_FLIGHT
    // (it cycles 0,1,0,1…), so it cannot measure elapsed frames. This counter increments once
    // per ExecuteImpl and never wraps in any realistic session (uint64), so
    // "executeFrame - retiredAtExecuteFrame >= kRingSize" is an exact "every frame-in-flight
    // that could still bind the retired buffers has completed" bound.
    uint64_t executeFrameCounter_ = 0;

    // OOC R1: retired-buffer ledger for the off-tick Rematerialize (design §4.3). When a
    // recipe edit re-materializes the octree, the OLD generation's buffers are moved here
    // stamped with the executeFrameCounter_ value that last bound them instead of being freed
    // behind a vkDeviceWaitIdle; ReclaimRetiredBuffers destroys them once kRingSize Execute
    // frames have elapsed (all in-flight frames that could reference them are done). A retired
    // generation carries both plain VkBuffer/VkDeviceMemory pairs (octree/shell/proxy pools)
    // and the RT acceleration-structure handles + their tracked BufferAllocations.
    struct RetiredBufferGeneration {
        uint64_t retiredAtFrame = 0;   // executeFrameCounter_ value at retirement (monotonic)
        std::vector<std::pair<VkBuffer, VkDeviceMemory>> buffers;
        std::vector<VkAccelerationStructureKHR> accelStructures;
        std::vector<ResourceManagement::BufferAllocation> allocations;
    };
    std::vector<RetiredBufferGeneration> pendingRetire_;
    void DestroyRetired(Vixen::Vulkan::Resources::VulkanDevice* device, RetiredBufferGeneration& gen);
    uint64_t retiredBufferGenerationCount_ = 0;   // diagnostic: generations ever retired
    uint64_t reclaimedBufferGenerationCount_ = 0;  // diagnostic: generations ever reclaimed

    // One immutable GPU image belongs to each published generation. A replacement
    // receives fresh buffers; the old generation's handles live in pendingRetire_
    // until every frame that could bind them has completed.
    VkBuffer       shellDataBuffer_   = VK_NULL_HANDLE;
    VkDeviceMemory shellDataMemory_    = VK_NULL_HANDLE;
    VkBuffer       shellLookupBuffer_ = VK_NULL_HANDLE;
    VkDeviceMemory shellLookupMemory_  = VK_NULL_HANDLE;
    VkDeviceSize   shellDataCapacity_   = 0;
    VkDeviceSize   shellLookupCapacity_ = 0;

    // Raster-proxy artifact (hybrid slice A): per-shell-brick template-local AABBs
    // (ShellProxyAabb, 32B), flattened across octree templates in this generation.
    VkBuffer       proxyAabbBuffer_   = VK_NULL_HANDLE;
    VkDeviceMemory proxyAabbMemory_   = VK_NULL_HANDLE;
    VkDeviceSize   proxyAabbCapacity_ = 0;
    uint32_t       proxyAabbCount_    = 0;
    uint64_t       proxyAabbUploadCount_ = 0;

    // CPU snapshot paired with the published shell buffers. A generation replaces
    // the full pool and matching config tuple at one Execute safe point.
    Vixen::SVO::ShellPool         shellCache_;
    uint32_t                      shellDilation_ = 1u;   // [1,3]; sound 26-neighbour default
    uint64_t                      shellFullDeriveCount_ = 0;
    // Retained as a diagnostic counter for callers migrating from the old partial
    // revalidation path; full generations now handle value edits as well.
    uint64_t                      shellRevalidateCount_ = 0;

    // Hot transforms upload each frame; cold materials upload once per changed ring slot.
    PerFrameResources transformPerFrame_;
    PerFrameResources materialPerFrame_;
    PerFrameResources motionPerFrame_;
    std::vector<Vixen::Codegen::Gpu::InstanceBound> cameraBounds_;
    std::vector<uint32_t> lastReportedBands_;
    uint64_t lodBandReportFrame_ = 0;
    std::vector<bool> materialDirty_;
    // Per ring slot: material rows [first, second) still to upload when the slot is not
    // wholly dirty. Empty when first >= second.
    std::vector<std::pair<uint32_t, uint32_t>> materialDirtyRows_;
    // The same for the transform stream, which has no whole-slot flag: a new slot starts with every row.
    std::vector<std::pair<uint32_t, uint32_t>> transformDirtyRows_;

    // --- W-RTQUERY Slice A: per-brick-AABB TLAS (VIXEN_RTQUERY_TRAVERSAL) ---
    // One BLAS per octree (the compact ShellProxyAabb records in octree-local [0,1]^3
    // space) + one shared TLAS with one instance per BodyOctreeSceneNode instance.
    // A geometry epoch change compares the boxes of each shape; an instance epoch change compares
    // the instance records. Only what differs is built.
    struct RtQueryBlas {
        VkAccelerationStructureKHR handle = VK_NULL_HANDLE;
        ResourceManagement::BufferAllocation asAllocation{};
        ResourceManagement::BufferAllocation aabbAllocation{};
        VkDeviceAddress deviceAddress = 0;
        std::vector<VkAabbPositionsKHR> boxes;  // what the structure was built from
        uint32_t proxyBase = 0;
        uint32_t proxyCount = 0;
    };
    std::vector<RtQueryBlas>    rtQueryBlas_;           // one per octree (concatenated_.count)
    // The instance level is a small set of reusable slots. A build takes a slot that no frame in
    // flight can read, so a list that changes every frame cycles through them without allocating.
    struct RtQueryTlas {
        VkAccelerationStructureKHR handle = VK_NULL_HANDLE;
        ResourceManagement::BufferAllocation asAllocation{};
        ResourceManagement::BufferAllocation scratchAllocation{};
        ResourceManagement::BufferAllocation instanceAllocation{};
        uint32_t capacity = 0;         // instances the three buffers are sized for
        uint64_t lastBoundFrame = 0;   // executeFrameCounter_ value of the last frame that bound it
        std::vector<VkAccelerationStructureInstanceKHR> instances;  // what it was built from
    };
    std::vector<RtQueryTlas>     rtQueryTlasSlots_;
    size_t                       rtQueryTlasCurrent_ = 0;
    bool                         rtQueryTlasBuilt_    = false;
    int32_t                      rtQueryTlasBuiltForInstanceCount_ = -1;
    uint32_t                     rtQueryTlasBuiltForOctreeCount_   = 0;
    uint64_t                     rtQueryGeometryEpoch_ = 1;
    uint64_t                     rtQueryInstanceEpoch_ = 1;
    uint64_t                     rtQueryTlasBuiltForGeometryEpoch_ = 0;
    uint64_t                     rtQueryTlasBuiltForInstanceEpoch_ = 0;
    RtQueryBuildCounts           rtQueryBuildCounts_{};

    const LookResolver* look_ = nullptr;
    DistanceBricks::Atlas distanceAtlas_;
    PerFrameResources distanceFrames_;
    std::shared_ptr<Layout> distanceLayout_;
    std::vector<DistanceBricks::Slot> distanceVersions_;
    uint64_t distanceSerial_ = 0;
public:
    std::shared_ptr<RecipeRuntime> runtime_;
    std::shared_ptr<RecipeJit::Observer> observer_;
    std::map<uint32_t,double> predictions_;

    class ShaderLibraryNode* recipeSource=nullptr;
    RecipeJit::FrameBuilder<Product> changes;
    RecipeJit::FrameBuilder<int> pipelines;
    // ShaderLibrary builder callbacks already take both version arguments.
    // Bind their source to the job on this thread for the duration of Build.
    inline static thread_local const Vixen::SVO::Recipe::CompiledRecipes* recipeInput=nullptr;
    bool QuiesceRecipeCompiler();
    std::unique_ptr<Product> staged;
};

} // namespace Vixen::RenderGraph
