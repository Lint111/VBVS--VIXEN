#include "VulkanGraphApplication.h"
#include "FrameTrace.h"
#include "MainCacher.h"
#include "Recipe/RecipeServices.h"            // R841: kernel-owned recipe analysis/GPU services
#include "Recipe/RecipeChunkBounds.h"
#include "RecipeContentCacher.h"
#include "Nodes/BodyOctreeSceneNode.h"
#include "Nodes/CameraNode.h"
#include "Nodes/DeviceNode.h"
#include "Nodes/StorageBufferNode.h"
#include "Nodes/HitAccumParamsConfigNode.h"
#include "Nodes/PhotonCellParamsConfigNode.h"
#include "Nodes/PhotonCellTableNode.h"
#include "Nodes/FrameSyncNode.h"
#include "Nodes/ReservoirConfigNode.h"
#include "Nodes/LightTreeBufferNode.h"
#include "Generated/ReservoirRecord.g.h"
#include "LightTree.h"
#include "Nodes/ShaderLibraryNode.h"
#include "Nodes/ComputePipelineNode.h"
#include "Nodes/CommandPoolNode.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <typeindex>




namespace {

// Mirrors this file's own kResidencyBoundingRadius (anonymous namespace further down); an
// authored-bound-free procedural recipe gets the same "reasonable default sphere" the Stored
// path uses. If that constant changes, update this one to match.
constexpr float kDefaultProceduralBoundRadius = 24.0f;

bool HasRuntimeParameters(const Vixen::SVO::RecipeRegistry::RecipeEntry& entry) {
    return std::any_of(entry.bytecode.begin(), entry.bytecode.end(), [](const auto& instruction) {
        const auto op = static_cast<Vixen::SVO::Recipe::SdfOpCode>(instruction.opCode);
        return op == Vixen::SVO::Recipe::SdfOpCode::ReadParam ||
               op == Vixen::SVO::Recipe::SdfOpCode::ReadParamFloat3;
    });
}

// A bound the kernel analysis derives replaces the authored one (R892.3: on by default, no
// switch). Runtime-parameter recipes remain on their authored/default bound because a
// zero-parameter derivation is not valid over their parameter range, and never receive an
// occupancy grid: the grid samples one parameter value, so its cells could incorrectly cull a
// changed field.
Vixen::SVO::Recipe::RecipeRegistrationOptions RegistrationOptionsFor(
    const Vixen::SVO::RecipeRegistry::RecipeEntry& entry) {
    const bool hasRuntimeParameters = HasRuntimeParameters(entry);
    Vixen::SVO::Recipe::RecipeRegistrationOptions options;
    options.preferDerivedBound = entry.boundRadius > 0.0f && !hasRuntimeParameters;
    options.occupancy = !hasRuntimeParameters;
    return options;
}

// M6 Task 13: the kernel recipe analysis service finalizes the bound (authored, derived or engine
// default) and derives the coarse occupancy grid from that bound. A program the service cannot
// prove leaves occupancyGridDim==0 (the splice emits a gridDim=0u case; the shader skips the
// occupancy fast-path for it).
Vixen::SVO::Recipe::RecipeRegistrationAnalysis AnalyzeEntry(Vixen::SVO::RecipeRegistry::RecipeEntry& entry) {
    return Vixen::SVO::Recipe::AnalyzeRecipeRegistration(
        entry, kDefaultProceduralBoundRadius, /*defaultStepRelaxation=*/0.9f, 64u, 16u,
        RegistrationOptionsFor(entry));
}

}  // namespace

void VulkanGraphApplication::RegisterRecipeContent(
    uint32_t recipeId, const Vixen::SVO::RecipeRegistry::RecipeEntry& entry) {
    // Recipe Pipeline Cache Inc1 Task 4: RecipeRegistry (SVO) must not link CashSystem, so this is
    // the lowest layer that can populate the content-hash cache.
    auto& mainCacher = renderGraph->GetMainCacher();
    const auto cacherType = std::type_index(typeid(CashSystem::RecipeFamilyRecord));
    if (!mainCacher.IsRegistered(cacherType)) {
        mainCacher.RegisterCacher<
            CashSystem::RecipeContentCacher,
            CashSystem::RecipeFamilyRecord,
            CashSystem::RecipeContentCacheCreateInfo
        >(cacherType, "RecipeContent", /*isDeviceDependent=*/false);
    }
    auto* recipeCacher = mainCacher.GetCacher<
        CashSystem::RecipeContentCacher,
        CashSystem::RecipeFamilyRecord,
        CashSystem::RecipeContentCacheCreateInfo
    >(cacherType);
    if (recipeCacher) {
        recipeCacher->RegisterRecipe(recipeId, entry.bytecode, entry.pathInstances);
    } else if (mainLogger) {
        VIXEN_LOG_WARNING(mainLogger, "[VulkanGraphApplication::RegisterRecipeContent] recipeId=" +
                            std::to_string(recipeId) + " failed to get RecipeContentCacher — cache not populated");
    }
}

Vixen::SVO::RecipeRegistry::RegisterResult VulkanGraphApplication::SubmitRecipeMutation(
    uint32_t recipeId, Vixen::SVO::RecipeRegistry::RecipeEntry entry, bool replace) {
    // Provisional entry: the previous analysis fields carry over (a replaced recipe keeps its old,
    // conservative bound and grid until the new analysis is published; a new id gets the engine
    // default bound and no grid). The shader sources are not rebuilt before the publish.
    Vixen::SVO::RecipeRegistry::RecipeEntry provisional = entry;
    const Vixen::SVO::RecipeRegistry::RecipeEntry* previous = proceduralRecipes_.Get(recipeId);
    if (previous != nullptr) {
        provisional.boundCenter = previous->boundCenter;
        provisional.boundRadius = previous->boundRadius;
        provisional.stepRelaxation = previous->stepRelaxation;
        provisional.occupancyGridValues = previous->occupancyGridValues;
        provisional.occupancyGridDim = previous->occupancyGridDim;
        provisional.occupancyGridAabbMin = previous->occupancyGridAabbMin;
        provisional.occupancyGridCellSize = previous->occupancyGridCellSize;
    } else {
        provisional.boundCenter = glm::vec3(0.0f);
        provisional.boundRadius = kDefaultProceduralBoundRadius;
        provisional.stepRelaxation = 0.9f;
        provisional.occupancyGridValues.clear();
        provisional.occupancyGridDim = 0u;
    }
    const auto result = replace ? proceduralRecipes_.Replace(recipeId, provisional)
                                : proceduralRecipes_.Register(recipeId, provisional);
    if (result != Vixen::SVO::RecipeRegistry::RegisterResult::Ok) return result;
    RegisterRecipeContent(recipeId, provisional);

    PendingRecipeAnalysis pending;
    pending.generation = ++recipeAnalysisGeneration_;
    pending.analysed = std::async(std::launch::async, [job = std::move(entry)]() mutable {
        VIXEN_FRAME_TRACE_SCOPE("recipe-edit", "analysis-worker");
        (void)AnalyzeEntry(job);
        return job;
    });
    // A newer edit of the same id supersedes the older analysis (its future still joins on destruction).
    pendingRecipeAnalyses_[recipeId] = std::move(pending);
    return result;
}

void VulkanGraphApplication::PublishReadyRecipeAnalyses(bool wait) {
    for (auto it = pendingRecipeAnalyses_.begin(); it != pendingRecipeAnalyses_.end();) {
        auto& pending = it->second;
        if (!wait && pending.analysed.wait_for(std::chrono::seconds(0)) != std::future_status::ready) {
            ++it;
            continue;
        }
        Vixen::SVO::RecipeRegistry::RecipeEntry analysed = pending.analysed.get();
        const uint32_t recipeId = it->first;
        const auto result = proceduralRecipes_.Replace(recipeId, analysed);
        if (result != Vixen::SVO::RecipeRegistry::RegisterResult::Ok && mainLogger) {
            VIXEN_LOG_WARNING(mainLogger, "[VulkanGraphApplication::PublishReadyRecipeAnalyses] recipeId=" +
                                std::to_string(recipeId) + " analysed entry rejected; provisional entry kept");
        } else if (mainLogger && mainLogger->IsEnabled()) {
            VIXEN_LOG_INFO(mainLogger, "[VulkanGraphApplication::PublishReadyRecipeAnalyses] recipeId=" +
                             std::to_string(recipeId) + " boundRadius=" + std::to_string(analysed.boundRadius) +
                             " occupancyGrid=" + std::to_string(analysed.occupancyGridDim) + "^3");
        }
        it = pendingRecipeAnalyses_.erase(it);
    }
}

Vixen::SVO::RecipeRegistry::RegisterResult VulkanGraphApplication::RegisterProceduralRecipe(
    uint32_t recipeId, Vixen::SVO::RecipeRegistry::RecipeEntry entry) {
    // Before the graph compiles, the first Compile() reads the registry: derive in place.
    if (graphCompiled) {
        const auto result = SubmitRecipeMutation(recipeId, std::move(entry), /*replace=*/false);
        if (result == Vixen::SVO::RecipeRegistry::RegisterResult::Ok) AdvanceRecipeEditSerial();
        return result;
    }

    const auto analysis = AnalyzeEntry(entry);
    if (mainLogger && mainLogger->IsEnabled()) {
        auto sourceName = [](Vixen::SVO::Recipe::RecipeRegistrationAnalysis::BoundSource s) {
            switch (s) {
                case Vixen::SVO::Recipe::RecipeRegistrationAnalysis::BoundSource::Authored: return "authored";
                case Vixen::SVO::Recipe::RecipeRegistrationAnalysis::BoundSource::Derived: return "derived";
                case Vixen::SVO::Recipe::RecipeRegistrationAnalysis::BoundSource::EngineDefault: return "engine-default";
            }
            return "?";
        };
        VIXEN_LOG_INFO(mainLogger, "[VulkanGraphApplication::RegisterProceduralRecipe] recipeId=" +
                         std::to_string(recipeId) + " boundRadius=" + std::to_string(entry.boundRadius) +
                         " (" + sourceName(analysis.boundSource) + ") stepRelaxation=" +
                         std::to_string(entry.stepRelaxation) + " (service-analysis)" +
                         (HasRuntimeParameters(entry) ? " runtimeParameters=range-bound-required" : ""));
        VIXEN_LOG_INFO(mainLogger, "[VulkanGraphApplication::RegisterProceduralRecipe] recipeId=" +
                         std::to_string(recipeId) + " occupancyGrid=" +
                         (analysis.occupancyAvailable ? (std::to_string(entry.occupancyGridDim) + "^3") :
                          std::string("none (unavailable from the kernel analysis service)")));
    }
    // A glyph or path leaf that the generated field cannot guard is walked at every field sample.
    // That is a cost the author can remove (intersect the leaf with a box that bounds it), so it is
    // reported with the recipe and the instruction, never silently paid.
    const auto rowLeaves = Vixen::SVO::Recipe::RecipeGpuRowWalkingLeaves(entry.bytecode, entry.pathInstances);
    if (rowLeaves.count != 0u && mainLogger && mainLogger->IsEnabled()) {
        mainLogger->Info("[VulkanGraphApplication::RegisterProceduralRecipe] recipeId=" +
                         std::to_string(recipeId) + " rowWalkingLeaves=" + std::to_string(rowLeaves.count) +
                         " exactSkip=" + std::to_string(rowLeaves.guarded));
        for (const std::uint32_t instruction : rowLeaves.unguardedInstructions)
            mainLogger->Warning("[VulkanGraphApplication::RegisterProceduralRecipe] recipeId=" +
                                std::to_string(recipeId) + " instruction " + std::to_string(instruction) +
                                ": this glyph/path leaf is evaluated at every field sample; intersect it with a " +
                                "bounding box and merge it with Subtract or Union so the field can skip it exactly");
    }
    const auto result = proceduralRecipes_.Register(recipeId, entry);
    if (result == Vixen::SVO::RecipeRegistry::RegisterResult::Ok) {
        RegisterRecipeContent(recipeId, entry);
        AdvanceRecipeEditSerial();
    }
    return result;
}

Vixen::SVO::RecipeRegistry::RegisterResult VulkanGraphApplication::ReplaceProceduralRecipe(
    uint32_t recipeId, Vixen::SVO::RecipeRegistry::RecipeEntry entry) {
    if (graphCompiled) {
        const auto result = SubmitRecipeMutation(recipeId, std::move(entry), /*replace=*/true);
        if (result == Vixen::SVO::RecipeRegistry::RegisterResult::Ok) AdvanceRecipeEditSerial();
        return result;
    }

    (void)AnalyzeEntry(entry);
    const auto result = proceduralRecipes_.Replace(recipeId, entry);
    if (result == Vixen::SVO::RecipeRegistry::RegisterResult::Ok) {
        RegisterRecipeContent(recipeId, entry);
        AdvanceRecipeEditSerial();
    }
    return result;
}


void VulkanGraphApplication::StartProceduralPrecompile() {
    // Compile off the frame thread: the builders run here (they read the live recipe table), their
    // Build() runs on workers and fills the shader cache; the swap happens in PollProceduralShaderSwap.
    VIXEN_FRAME_TRACE_SCOPE("update", "procedural-precompile-begin");
    // R864.4: the precompile workers also create every downstream compute pipeline through its
    // cacher key, so the swap's RecompileDirtyNodes finds them instead of compiling on the frame thread.
    const auto pipelineNodes = renderGraph->GetInstancesOfType<Vixen::RenderGraph::ComputePipelineNodeType>();
    for (const auto handle : proceduralShaderLibNodes_) {
        auto* lib = dynamic_cast<ShaderLibraryNode*>(renderGraph->GetInstance(handle));
        if (!lib) continue;
        std::vector<ShaderLibraryNode::PipelineWarmer> warmers;
        for (auto* node : pipelineNodes) {
            if (!node->DependsOn(lib)) continue;
            if (auto* pipelineNode = dynamic_cast<Vixen::RenderGraph::ComputePipelineNode*>(node)) {
                if (auto warm = pipelineNode->MakePipelineWarmer()) warmers.push_back(std::move(warm));
            }
        }
        lib->BeginPrecompile(std::move(warmers));
    }
    proceduralSwapPending_ = true;
}

void VulkanGraphApplication::RecompileProceduralShader() {
    if (!graphCompiled) {
        // Nothing to mark dirty yet -- the first Compile() will read proceduralRecipes_'s
        // current contents when the shader builder lambda runs (BuildRenderGraph.cpp).
        return;
    }
    if (!computeShaderLibNode_.IsValid()) {
        if (mainLogger) VIXEN_LOG_WARNING(mainLogger, "[VulkanGraphApplication::RecompileProceduralShader] computeShaderLibNode_ not found — cannot re-apply");
        recipeCompilePendingSerial_ = recipeEditSerial_;
        PublishRecipeCompileFailure();
        return;
    }
    // The editor's failure witness must exercise the same serial/failure contract without
    // launching the expensive worker precompile first.  A real compiler exception is reported
    // through this same publication path; the hook only selects that outcome deterministically.
    if (const char* forcedFailure = std::getenv("VIXEN_EDITOR_FORCE_RECIPE_COMPILE_FAILURE");
        forcedFailure && std::strcmp(forcedFailure, "1") == 0) {
        recipeCompilePendingSerial_ = recipeEditSerial_;
        recipeCompileFailureForced_ = true;
        if (mainLogger) {
            VIXEN_LOG_ERROR(mainLogger, "[VulkanGraphApplication::RecompileProceduralShader] forced recipe preview compile failure");
        }
        return;
    }
    if (!pendingRecipeAnalyses_.empty()) {
        if (!lockstepProceduralRecompile_) {
            // Analyses still run on workers: the precompile starts when the last one is published.
            recompileAfterAnalysis_ = true;
            proceduralSwapPending_ = true;
            return;
        }
        PublishReadyRecipeAnalyses(/*wait=*/true);
    }
    StartProceduralPrecompile();
    if (lockstepProceduralRecompile_) {
        for (const auto handle : proceduralShaderLibNodes_) {
            if (auto* lib = dynamic_cast<ShaderLibraryNode*>(renderGraph->GetInstance(handle))) lib->WaitPrecompile();
        }
        proceduralSwapPending_ = false;
        MarkProceduralShaderLibsDirty();  // recompiles at the next update tick, like the synchronous path did
        return;
    }
    if (mainLogger && mainLogger->IsEnabled()) {
        VIXEN_LOG_INFO(mainLogger, "[VulkanGraphApplication::RecompileProceduralShader] compiling " +
            std::to_string(proceduralShaderLibNodes_.size()) + " recipe source families off the frame thread");
    }
}

void VulkanGraphApplication::PollProceduralShaderSwap() {
    if (!renderGraph) return;
    if (!pendingRecipeAnalyses_.empty()) {
        PublishReadyRecipeAnalyses(/*wait=*/false);
        if (!pendingRecipeAnalyses_.empty()) return;
    }
    if (recompileAfterAnalysis_) {
        recompileAfterAnalysis_ = false;
        StartProceduralPrecompile();
    }
    if (!proceduralSwapPending_) return;
    for (const auto handle : proceduralShaderLibNodes_) {
        auto* lib = dynamic_cast<ShaderLibraryNode*>(renderGraph->GetInstance(handle));
        if (lib && !lib->IsPrecompileReady()) return;
    }
    proceduralSwapPending_ = false;
    MarkProceduralShaderLibsDirty();
}

void VulkanGraphApplication::FlushProceduralShaderSwap() {
    if (!renderGraph) return;
    PublishReadyRecipeAnalyses(/*wait=*/true);
    if (recompileAfterAnalysis_) {
        recompileAfterAnalysis_ = false;
        StartProceduralPrecompile();
    }
    if (!proceduralSwapPending_) return;
    for (const auto handle : proceduralShaderLibNodes_) {
        if (auto* lib = dynamic_cast<ShaderLibraryNode*>(renderGraph->GetInstance(handle))) lib->WaitPrecompile();
    }
    proceduralSwapPending_ = false;
    MarkProceduralShaderLibsDirty();
    renderGraph->RecompileDirtyNodes();
}

void VulkanGraphApplication::MarkProceduralShaderLibsDirty() {
    VIXEN_FRAME_TRACE_SCOPE("update", "procedural-swap-mark");
    recipeCompilePendingSerial_ = recipeEditSerial_;
    // Replacing editor rule layers rebuilds the shader library and every dependent pipeline.
    // Drain prior frame submissions first: those pipelines may still be referenced by GPU work
    // even though the graph's ordinary recompile path does not wait device-wide.
    if (auto* deviceInst = static_cast<DeviceNode*>(renderGraph->GetInstanceByName("main_device"))) {
        if (auto* device = deviceInst->GetVulkanDevice()) {
            VIXEN_FRAME_TRACE_SCOPE("recipe-edit", "swap-device-wait-idle");
            const VkResult waitResult = vkDeviceWaitIdle(device->device);
            if (waitResult == VK_ERROR_DEVICE_LOST) {
                renderGraph->NotifyDeviceLost(
                    "VulkanGraphApplication::MarkProceduralShaderLibsDirty vkDeviceWaitIdle");
                return;
            }
        }
    }
    for (const auto handle : proceduralShaderLibNodes_)
        renderGraph->MarkNodeNeedsRecompile(handle);
    if (mainLogger && mainLogger->IsEnabled()) {
        VIXEN_LOG_INFO(mainLogger, "[VulkanGraphApplication::MarkProceduralShaderLibsDirty] marked " +
            std::to_string(proceduralShaderLibNodes_.size()) + " recipe source families dirty");
    }
}
