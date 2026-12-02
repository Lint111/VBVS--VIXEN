#pragma once

// R841 consumer boundary.  These are the only generated recipe-service headers a VIXEN
// consumer is allowed to include; all opcode lowering, analysis and shader emission live in
// the pinned kernel provider targets.
#include "YkRecipeAnalysis.h"
#include "YkRecipeGpuLowering.h"
#include "YkRecipePlan.h"
#include "YkRecipeRuntime.h"

#include "Recipe/RecipeRegistry.h"
#include "Recipe/generated/RecipeGlslLiterals.g.h"
#include "VoxelChannelFormat.h"

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace Vixen::SVO::Recipe {

struct RecipeServiceApis {
    YkRecipeRuntimeApi cpu{};
    YkRecipeGpuApi gpu{};
    YkRecipeAnalysisApi analysis{};
    YkRecipePlanApi plan{};
    bool available = false;
    bool planAvailable = false;
};

[[nodiscard]] inline bool RecipeAnalysisAvailable(const RecipeServiceApis& services) noexcept {
    return services.analysis.analyze != nullptr && services.analysis.bound != nullptr &&
           services.analysis.occupancy != nullptr && services.analysis.variant != nullptr &&
           services.analysis.release != nullptr;
}

[[nodiscard]] inline bool RecipePlanAvailable(const RecipeServiceApis& services) noexcept {
    return services.plan.derive != nullptr && services.plan.deriveForBackend != nullptr &&
           services.plan.evaluateStale != nullptr && services.plan.expandMemoryForTape != nullptr &&
           services.plan.lowerTapeFromMemory != nullptr;
}

// This message is deliberately shared by the row model and startup registration. It tells the
// author what is degraded and how to repair the provider instead of reducing an absent optional
// service to a null dereference or an unexplained empty row.
[[nodiscard]] inline std::string RecipeServiceAvailabilityMessage(
    const RecipeServiceApis& services) {
    const bool analysisMissing = !services.available || !RecipeAnalysisAvailable(services);
    const bool planMissing = !services.planAvailable || !RecipePlanAvailable(services);
    if (!analysisMissing && !planMissing) return {};

    std::string message = "kernel ";
    if (analysisMissing && planMissing) message += "analysis and plan services are unavailable";
    else if (analysisMissing) message += "analysis service is unavailable";
    else message += "plan service is unavailable";
    message += ": ";
    bool hasDegradation = false;
    if (analysisMissing) {
        message += "bounds/occupancy fall back to the conservative hull/default";
        hasDegradation = true;
    }
    if (planMissing) {
        if (hasDegradation) message += "; ";
        message += "set layers show no points and plan-driven preview expansion is disabled";
    }
    message += "; rebuild the pinned kernel provider with these services and restart the editor";
    return message;
}

struct RecipeCpuEvaluation4 {
    std::array<float, 4> distances{};
    std::array<float, 12> declaredPositions{};
    std::uint32_t status = YK_RECIPE_INVALID_ARGUMENT;
    std::string diagnostic;
};

struct RecipeGpuTapeResult {
    std::vector<YkRecipeGpuTapeInstruction> instructions;
    std::uint32_t valueCount = 0u;
    std::uint32_t positionCount = 0u;
    std::uint32_t status = YK_RECIPE_GPU_INVALID_ARGUMENT;
    std::string diagnostic;
};

[[nodiscard]] inline const RecipeServiceApis& GetRecipeServiceApis() noexcept {
    static const RecipeServiceApis apis = [] {
        RecipeServiceApis value;
        const auto cpuStatus = ykRecipeRuntimeGetApi(
            YK_RECIPE_RUNTIME_ABI_VERSION, &value.cpu, sizeof(value.cpu));
        const auto gpuStatus = ykRecipeGpuGetApi(
            YK_RECIPE_GPU_ABI_VERSION, &value.gpu, sizeof(value.gpu));
        const auto analysisStatus = ykRecipeAnalysisGetApi(
            YK_RECIPE_ANALYSIS_ABI_VERSION, &value.analysis, sizeof(value.analysis));
        const auto planStatus = ykRecipePlanGetApi(
            YK_RECIPE_PLAN_ABI_VERSION, &value.plan, sizeof(value.plan));
        value.available = cpuStatus == YK_RECIPE_OK && gpuStatus == YK_RECIPE_GPU_OK &&
                          analysisStatus == YK_RECIPE_ANALYSIS_OK &&
                          RecipeAnalysisAvailable(value);
        value.planAvailable = planStatus == YK_RECIPE_PLAN_OK && RecipePlanAvailable(value);
        return value;
    }();
    return apis;
}

[[nodiscard]] inline const RecipeServiceApis& ResolveRecipeServiceApis(
    const RecipeServiceApis* services) noexcept {
    return services != nullptr ? *services : GetRecipeServiceApis();
}

// Plan derivation is a caller-owned query.  The generated service reports the required
// capacities first; this wrapper keeps the two-pass contract in the consumer seam and never
// exposes generated vector/allocator types to the editor.
struct RecipePlanDerivation {
    YkRecipePlanInfo info{};
    std::vector<YkRecipePlanStep> steps;
    std::vector<YkRecipePlanSet> sets;
    std::vector<YkRecipePlanSlot> slots;
    std::vector<YkRecipePlanDiagnostic> diagnostics;
    std::string diagnostic;
    std::uint32_t status = YK_RECIPE_PLAN_INVALID_ARGUMENT;

    [[nodiscard]] bool valid() const noexcept {
        return status == YK_RECIPE_PLAN_OK && info.valid != 0u;
    }
};

[[nodiscard]] inline RecipePlanDerivation DeriveRecipePlan(
    std::span<const SdfInstruction> instructions,
    std::string_view layerName,
    YkRecipePlanBackendProfile backend = YK_RECIPE_PLAN_BACKEND_STORED,
    const RecipeServiceApis* serviceApis = nullptr) {
    RecipePlanDerivation output;
    const auto& services = ResolveRecipeServiceApis(serviceApis);
    if (!services.planAvailable || !RecipePlanAvailable(services)) {
        output.diagnostic = RecipeServiceAvailabilityMessage(services);
        return output;
    }

    const auto* planInstructions = reinterpret_cast<const YkRecipePlanInstruction*>(instructions.data());
    const auto layer = std::string(layerName);
    YkRecipePlanInfo sizes{};
    YkRecipePlanDiagnostic failure{};
    output.status = services.plan.deriveForBackend(
        planInstructions, static_cast<std::uint32_t>(instructions.size()), nullptr, 0u, nullptr, 0u,
        layer.c_str(), static_cast<std::uint8_t>(backend), nullptr, 0u, nullptr, 0u, nullptr, 0u,
        nullptr, 0u, &sizes, &failure);
    if (output.status != YK_RECIPE_PLAN_OK && output.status != YK_RECIPE_PLAN_BUFFER_TOO_SMALL) {
        output.diagnostic = failure.message;
        return output;
    }

    output.info = sizes;
    output.steps.resize(sizes.stepCount);
    output.sets.resize(sizes.setCount);
    output.slots.resize(sizes.slotCount);
    output.diagnostics.resize(sizes.diagnosticCount);
    output.status = services.plan.deriveForBackend(
        planInstructions, static_cast<std::uint32_t>(instructions.size()), nullptr, 0u, nullptr, 0u,
        layer.c_str(), static_cast<std::uint8_t>(backend), output.steps.data(),
        static_cast<std::uint32_t>(output.steps.size()), output.sets.data(),
        static_cast<std::uint32_t>(output.sets.size()), output.slots.data(),
        static_cast<std::uint32_t>(output.slots.size()), output.diagnostics.data(),
        static_cast<std::uint32_t>(output.diagnostics.size()), &output.info, &failure);
    if (output.status != YK_RECIPE_PLAN_OK) output.diagnostic = failure.message;
    return output;
}

// Caller-owned storage for the plan service.  The generated service never allocates the set
// rows, their element bytes, or the step cache; keeping those objects together here makes the
// editor's worker boundary explicit and lets a second identical open reuse the keyed producer
// memory.  The ABI pointers are rebound after a move because the vectors own the backing bytes.
struct RecipePlanOwnedMemory {
    std::vector<std::uint8_t> bytes;
    std::vector<std::uint8_t> mask;
    YkRecipePlanMemory abi{};

    void SizeFor(const YkRecipePlanSet& set, bool clear, bool maskRequired) {
        if (clear || bytes.size() != set.totalBytes) bytes.assign(set.totalBytes, 0u);
        if (clear || mask.size() != set.capacityBucket) mask.assign(set.capacityBucket, 0u);
        abi.bytes = bytes.empty() ? nullptr : bytes.data();
        abi.byteCapacity = static_cast<std::uint32_t>(bytes.size());
        abi.capacity = set.capacityBucket;
        abi.maskBytes = maskRequired && !mask.empty() ? mask.data() : nullptr;
        abi.maskCapacity = maskRequired ? static_cast<std::uint32_t>(mask.size()) : 0u;
        if (clear) {
            abi.liveCount = 0u;
            abi.capped = 0u;
            abi.valid = 0u;
            abi.producerValid = 0u;
            abi.referenceCount = 0u;
            abi.key = {};
            abi.producerKey = {};
            abi.maskValid = 0u;
        }
    }
};

struct RecipePlanEvaluationResult {
    std::vector<SdfInstruction> tape;
    std::vector<YkRecipePlanPoint> points;
    std::vector<YkRecipePlanStepResult> steps;
    std::uint32_t pointCount = 0u;
    std::uint32_t producerCount = 0u;
    std::uint32_t capacityClass = 0u;
    double recomputeMs = 0.0;
    std::uint32_t status = YK_RECIPE_PLAN_INVALID_ARGUMENT;
    std::string diagnostic;

    [[nodiscard]] bool valid() const noexcept {
        return status == YK_RECIPE_PLAN_OK;
    }
};

// The only non-generated code in this seam is the scalar callback adapter.  It uses the fixed
// runtime ABI in four replicated lanes so surface sampling is evaluated by the same kernel CPU
// interpreter as the rest of VIXEN's recipe path; no SDF opcode is duplicated here.
class RecipePlanWorkspace {
public:
    explicit RecipePlanWorkspace(const RecipeServiceApis* serviceApis = nullptr)
        : serviceApis_(serviceApis) {}
    ~RecipePlanWorkspace() { ReleaseEvaluator(); }

    RecipePlanWorkspace(const RecipePlanWorkspace&) = delete;
    RecipePlanWorkspace& operator=(const RecipePlanWorkspace&) = delete;

    RecipePlanWorkspace(RecipePlanWorkspace&& other) noexcept
        : plan(std::move(other.plan)), memories_(std::move(other.memories_)),
          memoryApis_(std::move(other.memoryApis_)), caches_(std::move(other.caches_)), results_(std::move(other.results_)),
          scalarSlots_(std::move(other.scalarSlots_)), evaluator_(other.evaluator_),
          evaluatorStatus_(other.evaluatorStatus_), serviceApis_(other.serviceApis_) {
        other.evaluator_ = nullptr;
        RebindMemoryPointers();
    }

    RecipePlanWorkspace& operator=(RecipePlanWorkspace&& other) noexcept {
        if (this == &other) return *this;
        ReleaseEvaluator();
        plan = std::move(other.plan);
        memories_ = std::move(other.memories_);
        memoryApis_ = std::move(other.memoryApis_);
        caches_ = std::move(other.caches_);
        results_ = std::move(other.results_);
        scalarSlots_ = std::move(other.scalarSlots_);
        evaluator_ = other.evaluator_;
        evaluatorStatus_ = other.evaluatorStatus_;
        serviceApis_ = other.serviceApis_;
        other.evaluator_ = nullptr;
        RebindMemoryPointers();
        return *this;
    }

    RecipePlanDerivation plan;

    [[nodiscard]] bool Prepare(std::span<const SdfInstruction> instructions,
                               std::string_view layerName,
                               YkRecipePlanBackendProfile backend = YK_RECIPE_PLAN_BACKEND_STORED) {
        auto next = DeriveRecipePlan(instructions, layerName, backend, serviceApis_);
        if (!next.valid()) {
            plan = std::move(next);
            memories_.clear();
            caches_.clear();
            results_.clear();
            scalarSlots_.clear();
            return false;
        }

        const bool sameShape = plan.valid() && plan.steps.size() == next.steps.size() &&
            plan.sets.size() == next.sets.size() && plan.slots.size() == next.slots.size() &&
            std::equal(plan.steps.begin(), plan.steps.end(), next.steps.begin(),
                       [](const auto& a, const auto& b) {
                           return std::memcmp(&a, &b, sizeof(a)) == 0;
                       }) &&
            std::equal(plan.sets.begin(), plan.sets.end(), next.sets.begin(),
                       [](const auto& a, const auto& b) {
                           return std::memcmp(&a, &b, sizeof(a)) == 0;
                       });
        plan = std::move(next);
        if (!sameShape) {
            memories_.clear();
            caches_.clear();
            results_.clear();
            scalarSlots_.clear();
        }

        memories_.resize(plan.sets.size());
        memoryApis_.resize(plan.sets.size());
        const bool maskRequired = std::any_of(plan.steps.begin(), plan.steps.end(), [](const auto& step) {
            return step.kind == YK_RECIPE_PLAN_ELEMENT_FILTER;
        });
        for (std::size_t i = 0; i < plan.sets.size(); ++i)
            memories_[i].SizeFor(plan.sets[i], !sameShape, maskRequired);
        caches_.resize(plan.steps.size());
        results_.resize(plan.steps.size());
        scalarSlots_.resize(plan.slots.size());
        RebindMemoryPointers();
        return true;
    }

    [[nodiscard]] RecipePlanEvaluationResult EvaluateAndExpand(
        std::span<const SdfInstruction> instructions,
        std::string_view layerName,
        std::string_view elementName,
        std::uint8_t layerOp,
        float blendRadius,
        std::span<const SdfInstruction> surfaceProgram,
        std::span<const float> surfaceParameters,
        const std::array<float, 3>& boundsMin,
        const std::array<float, 3>& boundsMax,
        std::uint64_t seedLineage = 0u) {
        RecipePlanEvaluationResult output;
        if (!Prepare(instructions, layerName) || plan.sets.empty()) {
            output.status = plan.status;
            output.diagnostic = plan.diagnostic;
            return output;
        }
        const auto& services = ResolveRecipeServiceApis(serviceApis_);
        if (!services.planAvailable || services.plan.evaluateStale == nullptr ||
            services.plan.expandMemoryForTape == nullptr || services.cpu.lower == nullptr ||
            services.cpu.evaluate4 == nullptr) {
            output.status = YK_RECIPE_PLAN_INVALID_ARGUMENT;
            output.diagnostic = "recipe plan/runtime service unavailable";
            return output;
        }

        ReleaseEvaluator();
        YkRecipeDiagnostic runtimeDiagnostic{};
        evaluatorStatus_ = services.cpu.lower(
            YK_RECIPE_PROFILE_CPU_SIMD4_STRICT,
            reinterpret_cast<const YkRecipeInstruction*>(surfaceProgram.data()),
            static_cast<std::uint32_t>(surfaceProgram.size()),
            surfaceParameters.empty() ? nullptr : surfaceParameters.data(),
            static_cast<std::uint32_t>(surfaceParameters.size()), &evaluator_, &runtimeDiagnostic);
        if (evaluatorStatus_ != YK_RECIPE_OK || evaluator_ == nullptr) {
            output.status = YK_RECIPE_PLAN_INVALID_ARGUMENT;
            output.diagnostic = runtimeDiagnostic.message;
            return output;
        }

        const auto layer = std::string(layerName);
        const auto element = std::string(elementName);
        YkRecipePlanEvaluationInputs inputs{};
        inputs.instructions = reinterpret_cast<const YkRecipePlanInstruction*>(instructions.data());
        inputs.instructionCount = static_cast<std::uint32_t>(instructions.size());
        inputs.layerName = layer.c_str();
        inputs.elementName = element.c_str();
        inputs.layerOp = layerOp;
        inputs.blendRadius = blendRadius;
        inputs.evaluate = &EvaluatePosition;
        inputs.user = this;
        std::copy(boundsMin.begin(), boundsMin.end(), inputs.boundsMin);
        std::copy(boundsMax.begin(), boundsMax.end(), inputs.boundsMax);
        inputs.seedLineage = seedLineage;
        inputs.scalarSlots = scalarSlots_.empty() ? nullptr : scalarSlots_.data();
        inputs.scalarSlotCount = static_cast<std::uint32_t>(scalarSlots_.size());

        const auto recomputeStart = std::chrono::steady_clock::now();
        YkRecipePlanDiagnostic failure{};
        output.status = services.plan.evaluateStale(
            reinterpret_cast<const YkRecipePlanStep*>(plan.steps.data()),
            static_cast<std::uint32_t>(plan.steps.size()), plan.sets.data(),
            static_cast<std::uint32_t>(plan.sets.size()), &inputs,
            memoryApis_.data(), static_cast<std::uint32_t>(memoryApis_.size()), caches_.data(),
            static_cast<std::uint32_t>(caches_.size()), results_.data(),
            static_cast<std::uint32_t>(results_.size()), &failure);
        output.diagnostic = failure.message;
        output.steps = results_;
        SyncMemoryViews();
        if (output.status != YK_RECIPE_PLAN_OK) return output;

        std::size_t placementSet = 0u;
        for (std::size_t i = 0; i < plan.steps.size(); ++i) {
            if (results_[i].status == YK_RECIPE_PLAN_STEP_RECOMPUTED &&
                (plan.steps[i].kind == YK_RECIPE_PLAN_CANDIDATES_TO_POINTS ||
                 plan.steps[i].kind == YK_RECIPE_PLAN_ORDERED_SPACING_FILTER ||
                 plan.steps[i].kind == YK_RECIPE_PLAN_PATH_PRODUCER)) {
                ++output.producerCount;
            }
            if (plan.steps[i].kind == YK_RECIPE_PLAN_PLACEMENT)
                placementSet = plan.steps[i].setIndex;
        }
        if (placementSet >= memories_.size()) {
            output.status = YK_RECIPE_PLAN_INVALID_ARGUMENT;
            output.diagnostic = "plan placement refers to an unavailable set memory";
            return output;
        }

        const auto& set = plan.sets[placementSet];
        // The editor exposes the concrete capacity class (32/64/...) rather than the
        // generator's zero-based class ordinal.  This is the value that tells an author
        // whether a count edit stays in the same upload bucket.
        output.capacityClass = set.capacityBucket;
        output.points.resize(std::max<std::uint32_t>(1u, set.capacityBucket));
        std::uint32_t pointCount = 0u;
        std::uint32_t outputCount = 0u;
        std::uint32_t outputCapacity = std::max<std::uint32_t>(64u,
            set.capacityBucket * std::max<std::uint32_t>(32u,
                static_cast<std::uint32_t>(instructions.size() + 8u)));
        YkRecipePlanExpansionInfo expansion{};
        YkRecipePlanDiagnostic expansionDiagnostic{};
        for (;;) {
            output.tape.resize(outputCapacity);
            const auto expansionStatus = services.plan.expandMemoryForTape(
                reinterpret_cast<const YkRecipePlanInstruction*>(instructions.data()),
                static_cast<std::uint32_t>(instructions.size()), layer.c_str(), element.c_str(),
                layerOp, blendRadius, &memoryApis_[placementSet], &set, output.points.data(),
                static_cast<std::uint32_t>(output.points.size()), &pointCount,
                reinterpret_cast<YkRecipePlanInstruction*>(output.tape.data()), outputCapacity,
                &outputCount, &expansion, &expansionDiagnostic);
            if (expansionStatus != YK_RECIPE_PLAN_BUFFER_TOO_SMALL) {
                output.status = expansionStatus;
                output.diagnostic = expansionDiagnostic.message;
                if (output.status == YK_RECIPE_PLAN_OK) {
                    output.pointCount = pointCount;
                    output.tape.resize(outputCount);
                }
                break;
            }
            if (outputCapacity >= (1u << 20u)) {
                output.status = expansionStatus;
                output.diagnostic = "expanded tape exceeds the caller-owned capacity bound";
                break;
            }
            outputCapacity *= 2u;
        }
        ReleaseEvaluator();
        SyncMemoryViews();
        output.recomputeMs = std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now() - recomputeStart).count();
        return output;
    }

    [[nodiscard]] const std::vector<RecipePlanOwnedMemory>& memories() const noexcept {
        return memories_;
    }

private:
    static int EvaluatePosition(const float position[3], float* distance, float gradient[3], void* user) {
        auto* workspace = static_cast<RecipePlanWorkspace*>(user);
        if (!workspace || !workspace->evaluator_) return 1;
        const auto& services = ResolveRecipeServiceApis(workspace->serviceApis_);
        std::array<float, 12> positions{};
        for (std::size_t lane = 0; lane < 4u; ++lane) {
            positions[lane * 3u + 0u] = position[0];
            positions[lane * 3u + 1u] = position[1];
            positions[lane * 3u + 2u] = position[2];
        }
        std::array<float, 4> distances{};
        std::array<float, 12> gradients{};
        YkRecipeDiagnostic diagnostic{};
        const auto status = gradient != nullptr && services.cpu.evaluateGradient4 != nullptr
            ? services.cpu.evaluateGradient4(workspace->evaluator_, positions.data(), distances.data(),
                                             gradients.data(), &diagnostic)
            : services.cpu.evaluate4(workspace->evaluator_, positions.data(), distances.data(),
                                     nullptr, &diagnostic);
        if (status != YK_RECIPE_OK) return 0;
        *distance = distances[0];
        if (gradient != nullptr) {
            gradient[0] = gradients[0];
            gradient[1] = gradients[1];
            gradient[2] = gradients[2];
        }
        return 1;
    }

    void RebindMemoryPointers() {
        memoryApis_.resize(memories_.size());
        const bool maskRequired = std::any_of(plan.steps.begin(), plan.steps.end(), [](const auto& step) {
            return step.kind == YK_RECIPE_PLAN_ELEMENT_FILTER;
        });
        for (std::size_t i = 0; i < memories_.size() && i < plan.sets.size(); ++i)
        {
            memories_[i].SizeFor(plan.sets[i], false, maskRequired);
            memoryApis_[i] = memories_[i].abi;
        }
    }

    void SyncMemoryViews() {
        for (std::size_t i = 0; i < memories_.size() && i < memoryApis_.size(); ++i)
            memories_[i].abi = memoryApis_[i];
        RebindMemoryPointers();
    }

    void ReleaseEvaluator() {
        if (evaluator_ == nullptr) return;
        const auto& services = ResolveRecipeServiceApis(serviceApis_);
        if (services.cpu.release != nullptr) services.cpu.release(evaluator_);
        evaluator_ = nullptr;
    }

    std::vector<RecipePlanOwnedMemory> memories_;
    std::vector<YkRecipePlanMemory> memoryApis_;
    std::vector<YkRecipePlanStepCache> caches_;
    std::vector<YkRecipePlanStepResult> results_;
    std::vector<std::uint32_t> scalarSlots_;
    YkRecipeProgram* evaluator_ = nullptr;
    std::uint32_t evaluatorStatus_ = YK_RECIPE_INVALID_ARGUMENT;
    const RecipeServiceApis* serviceApis_ = nullptr;
};

[[nodiscard]] inline std::string RecipeContentDigest(
    std::span<const SdfInstruction> instructions,
    std::span<const Yeroket::Sdf::Kernels::PathInstance> pathRows = {}) {
    const auto& services = GetRecipeServiceApis();
    if (!services.available || services.cpu.contentDigest == nullptr) return {};

    char digest[YK_RECIPE_RUNTIME_DIGEST_CHARS]{};
    const auto status = services.cpu.contentDigest(
        reinterpret_cast<const YkRecipeInstruction*>(instructions.data()),
        static_cast<std::uint32_t>(instructions.size()),
        pathRows.empty() ? nullptr : pathRows.data(),
        static_cast<std::uint32_t>(pathRows.size()),
        sizeof(Yeroket::Sdf::Kernels::PathInstance), digest);
    return status == YK_RECIPE_OK ? std::string(digest) : std::string{};
}

// CPU evaluation is owned by the fixed runtime ABI.  Keep the lane packing here so callers do
// not need the retired generated SIMD lowering type: the service ABI is four interleaved xyz
// positions and four scalar results.
[[nodiscard]] inline RecipeCpuEvaluation4 EvaluateRecipe4(
    std::span<const SdfInstruction> instructions,
    std::span<const glm::vec3> positions,
    std::span<const float> parameters = {},
    bool captureDeclaredPositions = false) {
    RecipeCpuEvaluation4 output;
    if (positions.size() != 4u) return output;
    const auto& services = GetRecipeServiceApis();
    if (!services.available || services.cpu.lower == nullptr || services.cpu.evaluate4 == nullptr) return output;

    YkRecipeProgram* program = nullptr;
    YkRecipeDiagnostic diagnostic{};
    output.status = services.cpu.lower(
        YK_RECIPE_PROFILE_CPU_SIMD4_STRICT,
        reinterpret_cast<const YkRecipeInstruction*>(instructions.data()),
        static_cast<std::uint32_t>(instructions.size()),
        parameters.empty() ? nullptr : parameters.data(),
        static_cast<std::uint32_t>(parameters.size()), &program, &diagnostic);
    if (output.status != YK_RECIPE_OK || program == nullptr) {
        output.diagnostic = diagnostic.message;
        return output;
    }

    std::array<float, 12> packedPositions{};
    for (std::size_t lane = 0; lane < positions.size(); ++lane) {
        packedPositions[lane * 3u + 0u] = positions[lane].x;
        packedPositions[lane * 3u + 1u] = positions[lane].y;
        packedPositions[lane * 3u + 2u] = positions[lane].z;
    }
    output.status = services.cpu.evaluate4(
        program, packedPositions.data(), output.distances.data(),
        captureDeclaredPositions ? output.declaredPositions.data() : nullptr, &diagnostic);
    if (output.status != YK_RECIPE_OK) output.diagnostic = diagnostic.message;
    services.cpu.release(program);
    return output;
}

struct RecipeRegistrationAnalysis {
    enum class BoundSource { Authored, Derived, EngineDefault };

    BoundSource boundSource = BoundSource::EngineDefault;
    bool occupancyAvailable = false;
    std::uint64_t occupancySampledPoints = 0u;
    std::uint64_t occupancySkippedPoints = 0u;
    std::uint32_t occupancyExactCells = 0u;
    std::uint32_t occupancySampledCells = 0u;
    std::uint32_t status = YK_RECIPE_ANALYSIS_OK;
    std::uint32_t shellCount = 0u;
    std::string diagnostic;
};

struct RecipeRegistrationOptions {
    // When set, a bound the kernel can derive replaces the authored one (the application sets it
    // for every recipe without runtime parameters); an underivable program keeps the authored bound.
    bool preferDerivedBound = false;
    // False skips the occupancy grid (a runtime-parameter recipe must not inherit a grid sampled
    // at one parameter value) and leaves the entry's grid cleared.
    bool occupancy = true;
    // True derives the recipe's certified shells (R860) into entry.derivedShells. Off by default:
    // nothing selects a shell per instance yet, and the derivation costs time at registration.
    bool shells = false;
};

// R892.23: a glyph leaf may leave a shell when it carries its largest inside distance. Writes that
// distance, in the row's own units, into instruction-data slot 1 of every GlyphOutline instruction
// whose row is baked (the slot the kernel declares for the vanishing-leaf relaxation; the walk and
// the generated shader text do not read it). The value is the largest bound over the row's glyphs,
// from the facts the font import stored. A row without a baked form keeps 0: its leaf never vanishes.
// Returns the number of instructions stamped.
inline std::uint32_t StampGlyphInsideDistances(RecipeRegistry::RecipeEntry& entry) {
    std::uint32_t stamped = 0;
    for (SdfInstruction& instruction : entry.bytecode) {
        if (static_cast<SdfOpCode>(instruction.opCode) != SdfOpCode::GlyphOutline) continue;
        const std::uint32_t row = std::bit_cast<std::uint32_t>(instruction.data[0]);
        float inside = 0.0f;
        if (row < entry.glyphBakedRows.size() && entry.glyphBakedRows[row].Baked()) {
            const GlyphBakedRow& baked = entry.glyphBakedRows[row];
            const GlyphBakeImage* image = baked.face->images.empty() ? nullptr : baked.face->images.front().get();
            for (const GlyphBakePlacement& placement : baked.placements) {
                const float units = image ? image->InsideDistanceUnits(placement.glyphId) : 0.0f;
                if (!(units > 0.0f) || !(baked.fontUnitsPerRowUnit > 0.0f)) { inside = 0.0f; break; }
                inside = std::max(inside, std::nextafter(units / baked.fontUnitsPerRowUnit, std::numeric_limits<float>::infinity()));
            }
        }
        instruction.data[1] = inside;
        stamped += inside > 0.0f ? 1u : 0u;
    }
    return stamped;
}

// Registration is intentionally one service call for the whole family.  In particular, the
// authored sphere is supplied to the kernel as boundSupplied, so a service-side conservative
// derivation can never replace an authored bound.
[[nodiscard]] inline RecipeRegistrationAnalysis AnalyzeRecipeRegistration(
    RecipeRegistry::RecipeEntry& entry,
    float defaultBoundRadius,
    float defaultStepRelaxation,
    std::uint32_t occupancyDense = 64u,
    std::uint32_t occupancyCoarse = 16u,
    RecipeRegistrationOptions options = {}) {
    RecipeRegistrationAnalysis summary;
    entry.derivedShells.clear();
    entry.derivedShellBoundRadius = 0.0f;
    StampGlyphInsideDistances(entry);
    const auto& services = GetRecipeServiceApis();
    if (!services.available || !RecipeAnalysisAvailable(services)) {
        summary.status = YK_RECIPE_ANALYSIS_UNAVAILABLE;
        summary.diagnostic = RecipeServiceAvailabilityMessage(services);
        entry.boundCenter = glm::vec3(0.0f);
        entry.boundRadius = defaultBoundRadius;
        entry.stepRelaxation = defaultStepRelaxation;
        return summary;
    }

    bool derivedOverAuthored = false;
    if (options.preferDerivedBound && entry.boundRadius > 0.0f) {
        YkRecipeAnalysisRequest boundOnly{};
        boundOnly.structSize = sizeof(boundOnly);
        boundOnly.flags = YK_RECIPE_ANALYSIS_BOUND;
        boundOnly.backend = YK_RECIPE_ANALYSIS_BACKEND_CPU_STRICT;
        boundOnly.parameterCount = static_cast<std::uint32_t>(entry.parameterValues.size());
        boundOnly.parameters = entry.parameterValues.empty() ? nullptr : entry.parameterValues.data();
        YkRecipeAnalysisResult* boundResult = nullptr;
        YkRecipeAnalysisDiagnostic boundDiagnostic{};
        if (services.analysis.analyze(
                &boundOnly, reinterpret_cast<const YkRecipeAnalysisInstruction*>(entry.bytecode.data()),
                static_cast<std::uint32_t>(entry.bytecode.size()), &boundResult, &boundDiagnostic) ==
                YK_RECIPE_ANALYSIS_OK && boundResult != nullptr) {
            YkRecipeAnalysisBound derived{};
            derived.structSize = sizeof(derived);
            if (services.analysis.bound(boundResult, &derived) == YK_RECIPE_ANALYSIS_OK &&
                derived.available != 0u && derived.radius > 0.0f && std::isfinite(derived.radius)) {
                entry.boundCenter = glm::vec3(derived.center[0], derived.center[1], derived.center[2]);
                entry.boundRadius = derived.radius;
                derivedOverAuthored = true;
            }
            services.analysis.release(boundResult);
        }
    }

    YkRecipeAnalysisRequest request{};
    request.structSize = sizeof(request);
    request.flags = YK_RECIPE_ANALYSIS_BOUND | (options.occupancy ? YK_RECIPE_ANALYSIS_OCCUPANCY : 0u) |
        (options.shells ? YK_RECIPE_ANALYSIS_SHELLS : 0u);
    // R860.2 draft tolerance for the ladder thresholds; the shells themselves do not depend on it.
    request.shellTolerance = options.shells ? 1.0f : 0.0f;
    request.backend = YK_RECIPE_ANALYSIS_BACKEND_CPU_STRICT;
    request.parameterCount = static_cast<std::uint32_t>(entry.parameterValues.size());
    request.parameters = entry.parameterValues.empty() ? nullptr : entry.parameterValues.data();
    request.boundSupplied = entry.boundRadius > 0.0f ? 1u : 0u;
    request.boundCenter[0] = entry.boundCenter.x;
    request.boundCenter[1] = entry.boundCenter.y;
    request.boundCenter[2] = entry.boundCenter.z;
    request.boundRadius = entry.boundRadius;
    request.occupancyDense = occupancyDense;
    request.occupancyCoarse = occupancyCoarse;

    YkRecipeAnalysisResult* result = nullptr;
    YkRecipeAnalysisDiagnostic diagnostic{};
    summary.status = services.analysis.analyze(
        &request,
        reinterpret_cast<const YkRecipeAnalysisInstruction*>(entry.bytecode.data()),
        static_cast<std::uint32_t>(entry.bytecode.size()), &result, &diagnostic);
    if (summary.status != YK_RECIPE_ANALYSIS_OK || result == nullptr) {
        summary.diagnostic = diagnostic.message;
        entry.boundCenter = glm::vec3(0.0f);
        entry.boundRadius = defaultBoundRadius;
        entry.stepRelaxation = defaultStepRelaxation;
        return summary;
    }

    YkRecipeAnalysisBound bound{};
    bound.structSize = sizeof(bound);
    if (services.analysis.bound(result, &bound) == YK_RECIPE_ANALYSIS_OK && bound.available != 0u) {
        if (request.boundSupplied != 0u) {
            summary.boundSource = RecipeRegistrationAnalysis::BoundSource::Authored;
        } else {
            entry.boundCenter = glm::vec3(bound.center[0], bound.center[1], bound.center[2]);
            entry.boundRadius = bound.radius;
            summary.boundSource = RecipeRegistrationAnalysis::BoundSource::Derived;
        }
    } else {
        entry.boundCenter = glm::vec3(0.0f);
        entry.boundRadius = defaultBoundRadius;
        summary.boundSource = RecipeRegistrationAnalysis::BoundSource::EngineDefault;
    }
    if (!(entry.boundRadius > 0.0f)) {
        entry.boundCenter = glm::vec3(0.0f);
        entry.boundRadius = defaultBoundRadius;
        summary.boundSource = RecipeRegistrationAnalysis::BoundSource::EngineDefault;
    }
    if (!(entry.stepRelaxation > 0.0f)) entry.stepRelaxation = defaultStepRelaxation;
    if (derivedOverAuthored) summary.boundSource = RecipeRegistrationAnalysis::BoundSource::Derived;

    YkRecipeAnalysisOccupancy occupancy{};
    occupancy.structSize = sizeof(occupancy);
    if (services.analysis.occupancy(result, &occupancy, nullptr, 0u) == YK_RECIPE_ANALYSIS_OK &&
        occupancy.available != 0u && occupancy.valueCount != 0u) {
        summary.occupancySampledPoints = occupancy.sampledPoints;
        summary.occupancySkippedPoints = occupancy.skippedPoints;
        summary.occupancyExactCells = occupancy.exactCells;
        summary.occupancySampledCells = occupancy.sampledCells;
        std::vector<float> values(occupancy.valueCount);
        const auto occupancyStatus = services.analysis.occupancy(
            result, &occupancy, values.data(), static_cast<std::uint32_t>(values.size()));
        if (occupancyStatus == YK_RECIPE_ANALYSIS_OK) {
            entry.occupancyGridValues = std::move(values);
            entry.occupancyGridDim = occupancy.dim;
            entry.occupancyGridAabbMin = glm::vec3(
                occupancy.aabbMinimum[0], occupancy.aabbMinimum[1], occupancy.aabbMinimum[2]);
            entry.occupancyGridCellSize = occupancy.cellSize;
            summary.occupancyAvailable = true;
        }
    }
    if (!summary.occupancyAvailable) {
        entry.occupancyGridValues.clear();
        entry.occupancyGridDim = 0u;
        entry.occupancyGridAabbMin = glm::vec3(0.0f);
        entry.occupancyGridCellSize = 0.0f;
    }

    if (options.shells && services.analysis.shellLadder != nullptr && services.analysis.shell != nullptr) {
        YkRecipeAnalysisShellLadder ladder{};
        ladder.structSize = sizeof(ladder);
        if (services.analysis.shellLadder(result, &ladder) == YK_RECIPE_ANALYSIS_OK && ladder.available != 0u) {
            entry.derivedShellBoundRadius = ladder.boundRadius;
            for (std::uint32_t level = 1; level <= ladder.shellCount; ++level) {
                YkRecipeAnalysisShell info{};
                info.structSize = sizeof(info);
                std::uint32_t count = 0;
                if (services.analysis.shell(result, level, nullptr, 0u, &count, &info) != YK_RECIPE_ANALYSIS_OK || count == 0u) break;
                RecipeRegistry::RecipeEntry::DerivedShell shell;
                shell.bytecode.resize(count);
                static_assert(sizeof(SdfInstruction) == sizeof(YkRecipeAnalysisInstruction), "one recipe record");
                if (services.analysis.shell(result, level, reinterpret_cast<YkRecipeAnalysisInstruction*>(shell.bytecode.data()),
                        count, &count, &info) != YK_RECIPE_ANALYSIS_OK) break;
                shell.certifiedError = info.certifiedError;
                shell.rules = info.rules;
                shell.certificate = info.certificate;
                shell.toleranceScale = (info.rules & YK_RECIPE_ANALYSIS_RULE_DROP_VANISHING_ROW) != 0u
                    ? YK_RECIPE_ANALYSIS_VANISHING_ROW_TOLERANCE_SCALE : 1.0f;
                entry.derivedShells.push_back(std::move(shell));
            }
        }
    }
    summary.shellCount = static_cast<std::uint32_t>(entry.derivedShells.size());

    services.analysis.release(result);
    return summary;
}

struct RecipeSceneVariantResult {
    std::vector<SdfInstruction> instructions;
    YkRecipeAnalysisVariantStats stats{};
    std::uint32_t status = YK_RECIPE_ANALYSIS_UNAVAILABLE;
};

struct RecipeSceneAnalysis {
    RecipeSceneVariantResult tile;
    RecipeSceneVariantResult compacted;
    std::uint32_t status = YK_RECIPE_ANALYSIS_UNAVAILABLE;
};

// Scene preparation owns the domain facts and asks the same analysis result for both variants.
// The helper is deliberately data-only so render-graph callers can retain the returned tapes
// without importing the retired tile/compaction implementation headers.
[[nodiscard]] inline RecipeSceneAnalysis AnalyzeRecipeScene(
    std::span<const SdfInstruction> instructions,
    std::span<const float> parameters,
    glm::vec3 domainMinimum,
    glm::vec3 domainMaximum,
    std::uint32_t backend,
    bool domainEnforced,
    std::uint32_t requiredOutputChannels,
    std::array<std::uint8_t, YK_RECIPE_ANALYSIS_MAX_CHANNELS> channelDependencies,
    bool duplicateSelectionAndProvenanceEquivalent,
    std::uint64_t sourceRevision) {
    RecipeSceneAnalysis output;
    const auto& services = GetRecipeServiceApis();
    if (!services.available || !RecipeAnalysisAvailable(services)) return output;

    YkRecipeAnalysisRequest request{};
    request.structSize = sizeof(request);
    request.flags = YK_RECIPE_ANALYSIS_TILE | YK_RECIPE_ANALYSIS_COMPACTED;
    request.backend = backend;
    request.parameterCount = static_cast<std::uint32_t>(parameters.size());
    request.parameters = parameters.empty() ? nullptr : parameters.data();
    request.domainMinimum[0] = domainMinimum.x;
    request.domainMinimum[1] = domainMinimum.y;
    request.domainMinimum[2] = domainMinimum.z;
    request.domainMaximum[0] = domainMaximum.x;
    request.domainMaximum[1] = domainMaximum.y;
    request.domainMaximum[2] = domainMaximum.z;
    request.domainEnforced = domainEnforced ? 1u : 0u;
    request.requiredOutputChannels = requiredOutputChannels;
    for (std::size_t index = 0; index < channelDependencies.size(); ++index)
        request.channelDependencies[index] = channelDependencies[index];
    request.duplicateSelectionAndProvenanceEquivalent = duplicateSelectionAndProvenanceEquivalent ? 1u : 0u;
    request.sourceRevision = sourceRevision;

    YkRecipeAnalysisResult* result = nullptr;
    YkRecipeAnalysisDiagnostic diagnostic{};
    output.status = services.analysis.analyze(
        &request,
        reinterpret_cast<const YkRecipeAnalysisInstruction*>(instructions.data()),
        static_cast<std::uint32_t>(instructions.size()), &result, &diagnostic);
    if (output.status != YK_RECIPE_ANALYSIS_OK || result == nullptr) return output;

    const auto readVariant = [&](std::uint32_t kind, RecipeSceneVariantResult& target) {
        target.stats.structSize = sizeof(target.stats);
        std::uint32_t count = 0;
        target.status = services.analysis.variant(result, kind, nullptr, 0u, &count, &target.stats);
        if (target.status != YK_RECIPE_ANALYSIS_OK || count == 0u) return;
        target.instructions.resize(count);
        target.status = services.analysis.variant(
            result, kind,
            reinterpret_cast<YkRecipeAnalysisInstruction*>(target.instructions.data()),
            count, &count, &target.stats);
        if (target.status == YK_RECIPE_ANALYSIS_OK) target.instructions.resize(count);
        else target.instructions.clear();
    };
    readVariant(YK_RECIPE_ANALYSIS_VARIANT_TILE, output.tile);
    readVariant(YK_RECIPE_ANALYSIS_VARIANT_COMPACTED, output.compacted);
    services.analysis.release(result);
    return output;
}

[[nodiscard]] inline std::string RecipeGpuField(
    std::span<const SdfInstruction> instructions,
    std::uint32_t recipeId,
    bool declaredPositionOutParam,
    std::span<const Yeroket::Sdf::Kernels::PathInstance> pathRows = {},
    std::uint32_t glyphIndexBase = 0u,
    bool boundedGlyph = false,
    bool readInstructionOperands = false,
    bool carryMaterialId = false,
    std::uint32_t materialDefault = 0u,
    bool carryEmission = false) {
    const auto& services = GetRecipeServiceApis();
    if (!services.available || services.gpu.lower == nullptr || services.gpu.text == nullptr ||
        services.gpu.release == nullptr) return {};

    YkRecipeGpuRequest request{};
    request.structSize = sizeof(request);
    request.backend = YK_RECIPE_GPU_BACKEND_GLSL_FIELD;
    request.flags = (declaredPositionOutParam ? YK_RECIPE_GPU_FIELD_DECLARED_POSITION : 0u) |
                    (boundedGlyph ? YK_RECIPE_GPU_FIELD_BOUNDED_GLYPH : 0u) |
                    (readInstructionOperands ? YK_RECIPE_GPU_FIELD_TAPE_OPERANDS : 0u);
    request.alias = recipeId;
    request.glyphIndexBase = glyphIndexBase;
    // GPU request masks use the same generated semantic ordinal as recipe Output descriptors;
    // outputSlot is a separate compact storage bit and must not be used here.
    request.outputChannelMask = (carryMaterialId ? RecipeOutputRequestMaskFor(SEM_MATERIAL_ID) : 0u) |
                                (carryEmission ? RecipeOutputRequestMaskFor(SEM_EMISSION) : 0u);
    request.materialDefault = materialDefault;
    YkRecipeGpuModule* module = nullptr;
    YkRecipeGpuDiagnostic diagnostic{};
    const auto status = services.gpu.lower(
        &request,
        reinterpret_cast<const YkRecipeGpuInstruction*>(instructions.data()),
        static_cast<std::uint32_t>(instructions.size()),
        pathRows.empty() ? nullptr : pathRows.data(),
        static_cast<std::uint32_t>(pathRows.size()),
        sizeof(Yeroket::Sdf::Kernels::PathInstance), &module, &diagnostic);
    if (status != YK_RECIPE_GPU_OK || module == nullptr) return {};

    std::size_t length = 0;
    std::string field;
    if (services.gpu.text(module, YK_RECIPE_GPU_PART_FIELD, nullptr, 0u, &length) == YK_RECIPE_GPU_OK) {
        std::vector<char> buffer(length + 1u, '\0');
        if (services.gpu.text(module, YK_RECIPE_GPU_PART_FIELD, buffer.data(), buffer.size(), &length) == YK_RECIPE_GPU_OK)
            field.assign(buffer.data(), length);
    }
    services.gpu.release(module);
    return field;
}

// What the kernel GPU service reports about the row-walking leaves (glyph outlines, paths) of one
// recipe: how many its field evaluates only where they can change the result (the exact skip), and
// the instruction index of each leaf that is evaluated at every sample because it does not sit in
// the guarded shape (leaf, Intersect with a bounding operand, monotone steps, Subtract or Union).
struct RecipeRowWalkingLeaves {
    std::uint32_t count = 0;
    std::uint32_t guarded = 0;
    std::vector<std::uint32_t> unguardedInstructions;
};

[[nodiscard]] inline RecipeRowWalkingLeaves RecipeGpuRowWalkingLeaves(
    std::span<const SdfInstruction> instructions,
    std::span<const Yeroket::Sdf::Kernels::PathInstance> pathRows = {}) {
    RecipeRowWalkingLeaves leaves;
    const auto& services = GetRecipeServiceApis();
    if (!services.available || services.gpu.lower == nullptr || services.gpu.text == nullptr ||
        services.gpu.release == nullptr) return leaves;
    YkRecipeGpuRequest request{};
    request.structSize = sizeof(request);
    request.backend = YK_RECIPE_GPU_BACKEND_GLSL_FIELD;
    YkRecipeGpuModule* module = nullptr;
    YkRecipeGpuDiagnostic diagnostic{};
    const auto status = services.gpu.lower(
        &request,
        reinterpret_cast<const YkRecipeGpuInstruction*>(instructions.data()),
        static_cast<std::uint32_t>(instructions.size()),
        pathRows.empty() ? nullptr : pathRows.data(),
        static_cast<std::uint32_t>(pathRows.size()),
        sizeof(Yeroket::Sdf::Kernels::PathInstance), &module, &diagnostic);
    if (status != YK_RECIPE_GPU_OK || module == nullptr) return leaves;
    std::size_t length = 0;
    std::string manifest;
    if (services.gpu.text(module, YK_RECIPE_GPU_PART_MANIFEST, nullptr, 0u, &length) == YK_RECIPE_GPU_OK) {
        std::vector<char> buffer(length + 1u, 0);
        if (services.gpu.text(module, YK_RECIPE_GPU_PART_MANIFEST, buffer.data(), buffer.size(), &length) == YK_RECIPE_GPU_OK)
            manifest.assign(buffer.data(), length);
    }
    services.gpu.release(module);
    // The manifest carries this entry only for a recipe that has such leaves.
    const std::size_t entry = manifest.find("\"rowWalkingLeaves\"");
    if (entry == std::string::npos) return leaves;
    const auto number = [&](const char* key) -> std::uint32_t {
        const std::size_t at = manifest.find(key, entry);
        return at == std::string::npos ? 0u
            : static_cast<std::uint32_t>(std::strtoul(manifest.c_str() + at + std::strlen(key), nullptr, 10));
    };
    leaves.count = number("\"count\": ");
    leaves.guarded = number("\"guarded\": ");
    std::size_t at = manifest.find("\"unguardedInstructions\": [", entry);
    if (at == std::string::npos) return leaves;
    at = manifest.find('[', at) + 1u;
    while (at < manifest.size() && manifest[at] != ']') {
        char* end = nullptr;
        const unsigned long value = std::strtoul(manifest.c_str() + at, &end, 10);
        if (end == manifest.c_str() + at) break;
        leaves.unguardedInstructions.push_back(static_cast<std::uint32_t>(value));
        at = static_cast<std::size_t>(end - manifest.c_str());
        while (at < manifest.size() && (manifest[at] == ',' || manifest[at] == ' ')) ++at;
    }
    return leaves;
}

[[nodiscard]] inline RecipeGpuTapeResult RecipeGpuTape(
    std::span<const SdfInstruction> instructions) {
    RecipeGpuTapeResult output;
    const auto& services = GetRecipeServiceApis();
    if (!services.available || services.gpu.lower == nullptr || services.gpu.tape == nullptr ||
        services.gpu.release == nullptr) return output;

    YkRecipeGpuRequest request{};
    request.structSize = sizeof(request);
    request.backend = YK_RECIPE_GPU_BACKEND_GLSL_TAPE;
    YkRecipeGpuModule* module = nullptr;
    YkRecipeGpuDiagnostic diagnostic{};
    output.status = services.gpu.lower(
        &request,
        reinterpret_cast<const YkRecipeGpuInstruction*>(instructions.data()),
        static_cast<std::uint32_t>(instructions.size()), nullptr, 0u, 0u, &module, &diagnostic);
    if (output.status != YK_RECIPE_GPU_OK || module == nullptr) {
        output.diagnostic = diagnostic.message;
        return output;
    }

    std::uint32_t count = 0u;
    output.status = services.gpu.tape(module, nullptr, 0u, &count,
                                      &output.valueCount, &output.positionCount);
    if (output.status == YK_RECIPE_GPU_OK && count != 0u) {
        output.instructions.resize(count);
        output.status = services.gpu.tape(module, output.instructions.data(), count, &count,
                                          &output.valueCount, &output.positionCount);
        if (output.status == YK_RECIPE_GPU_OK) output.instructions.resize(count);
        else output.instructions.clear();
    }
    services.gpu.release(module);
    return output;
}

struct RecipePlanSurfaceEvaluator {
    const YkRecipeRuntimeApi* cpu = nullptr;
    const YkRecipeProgram* program = nullptr;
};

inline int EvaluateRecipePlanSurface(const float position[3], float* distance, float gradient[3], void* user) {
    auto* evaluator = static_cast<RecipePlanSurfaceEvaluator*>(user);
    if (evaluator == nullptr || evaluator->cpu == nullptr || evaluator->program == nullptr ||
        evaluator->cpu->evaluateGradient4 == nullptr || position == nullptr || distance == nullptr || gradient == nullptr)
        return 0;
    std::array<float, 12> positions{};
    for (std::size_t lane = 0u; lane < 4u; ++lane)
        std::copy_n(position, 3u, positions.data() + lane * 3u);
    std::array<float, 4> distances{};
    std::array<float, 12> gradients{};
    YkRecipeDiagnostic diagnostic{};
    const auto status = evaluator->cpu->evaluateGradient4(
        evaluator->program, positions.data(), distances.data(), gradients.data(), &diagnostic);
    if (status != YK_RECIPE_OK) return 0;
    *distance = distances[0];
    std::copy_n(gradients.data(), 3u, gradient);
    return 1;
}

// The editor's bytecode remains the authoring source; the generated plan service owns point
// generation, its bounded expansion, and register allocation. This consumer only supplies the
// field evaluator and the bounds/name metadata retained by document flattening.
[[nodiscard]] inline RecipeGpuTapeResult RecipeGpuTape(
    const RecipeRegistry::RecipeEntry& entry) {
    const auto& services = GetRecipeServiceApis();
    RecipeGpuTapeResult output;
    const auto instructions = std::span<const SdfInstruction>(entry.planInstructions);
    const auto sampleOpcode = static_cast<std::uint32_t>(SdfOpCode::SampleSurface);
    const auto instanceOpcode = static_cast<std::uint32_t>(SdfOpCode::Instance);
    const bool hasSample = std::any_of(instructions.begin(), instructions.end(), [&](const auto& instruction) {
        return instruction.opCode == sampleOpcode;
    });
    const bool hasInstance = std::any_of(instructions.begin(), instructions.end(), [&](const auto& instruction) {
        return instruction.opCode == instanceOpcode;
    });
    if (!hasSample && !hasInstance) return RecipeGpuTape(instructions);
    if (!services.available || !services.planAvailable || !RecipePlanAvailable(services) ||
        services.plan.derive == nullptr || services.plan.evaluateStale == nullptr ||
        services.plan.lowerTapeFromMemory == nullptr || !entry.planContextAvailable || !(entry.boundRadius > 0.0f)) {
        output.diagnostic = "recipe plan context or generated plan service is unavailable";
        return output;
    }
    const auto instance = std::find_if(instructions.begin(), instructions.end(), [&](const auto& instruction) {
        return instruction.opCode == instanceOpcode;
    });
    if (instance == instructions.end() || !std::isfinite(instance->data[2]) || !std::isfinite(instance->data[3]) ||
        instance->data[2] < 0.0f || instance->data[3] <= 0.0f || std::floor(instance->data[2]) != instance->data[2] ||
        std::floor(instance->data[3]) != instance->data[3]) {
        output.diagnostic = "recipe plan has no bounded Instance element program";
        return output;
    }
    const std::size_t elementOffset = static_cast<std::size_t>(instance->data[2]);
    const std::size_t elementCount = static_cast<std::size_t>(instance->data[3]);
    if (elementOffset > instructions.size() || elementCount > instructions.size() - elementOffset) {
        output.diagnostic = "recipe plan Instance element program is outside the flattened recipe";
        return output;
    }
    // SampleSurface belongs to the document hull in bytecode.  The plan's
    // bounded element program is copied into the tape by the kernel lowerer;
    // evaluating that element as the sampling surface collapses the producer
    // to zero points for fixtures such as the riveted plate.
    YkRecipeProgram* surfaceProgram = nullptr;
    YkRecipeDiagnostic cpuDiagnostic{};
    const auto cpuStatus = services.cpu.lower(
        YK_RECIPE_PROFILE_CPU_SIMD4_STRICT,
        reinterpret_cast<const YkRecipeInstruction*>(entry.bytecode.data()),
        static_cast<std::uint32_t>(entry.bytecode.size()),
        entry.parameterValues.empty() ? nullptr : entry.parameterValues.data(),
        static_cast<std::uint32_t>(entry.parameterValues.size()), &surfaceProgram, &cpuDiagnostic);
    if (cpuStatus != YK_RECIPE_OK || surfaceProgram == nullptr) {
        output.diagnostic = cpuDiagnostic.message[0] == '\0' ? "recipe plan surface program failed CPU lowering" : cpuDiagnostic.message;
        return output;
    }
    RecipePlanSurfaceEvaluator evaluator{&services.cpu, surfaceProgram};

    YkRecipePlanInfo planInfo{};
    YkRecipePlanDiagnostic planFailure{};
    const auto deriveStatus = services.plan.derive(
        reinterpret_cast<const YkRecipePlanInstruction*>(instructions.data()),
        static_cast<std::uint32_t>(instructions.size()), entry.planLayerName.c_str(),
        nullptr, 0u, nullptr, 0u, nullptr, 0u, nullptr, 0u, &planInfo, &planFailure);
    if ((deriveStatus != YK_RECIPE_PLAN_BUFFER_TOO_SMALL && deriveStatus != YK_RECIPE_PLAN_OK) ||
        planInfo.valid == 0u || planInfo.setCount != 1u || planInfo.stepCount == 0u) {
        output.diagnostic = planFailure.message[0] == '\0' ? "recipe plan derivation refused the bounded set" : planFailure.message;
        services.cpu.release(surfaceProgram);
        return output;
    }
    std::vector<YkRecipePlanStep> steps(planInfo.stepCount);
    std::vector<YkRecipePlanSet> sets(planInfo.setCount);
    std::vector<YkRecipePlanSlot> slots(planInfo.slotCount);
    std::vector<YkRecipePlanDiagnostic> planDiagnostics(planInfo.diagnosticCount);
    const auto filledStatus = services.plan.derive(
        reinterpret_cast<const YkRecipePlanInstruction*>(instructions.data()),
        static_cast<std::uint32_t>(instructions.size()), entry.planLayerName.c_str(),
        steps.data(), static_cast<std::uint32_t>(steps.size()), sets.data(), static_cast<std::uint32_t>(sets.size()),
        slots.data(), static_cast<std::uint32_t>(slots.size()),
        planDiagnostics.empty() ? nullptr : planDiagnostics.data(), static_cast<std::uint32_t>(planDiagnostics.size()),
        &planInfo, &planFailure);
    if (filledStatus != YK_RECIPE_PLAN_OK || sets[0].maximumTapeInstructionCount == 0u) {
        output.diagnostic = planFailure.message[0] == '\0' ? "recipe plan has no generated tape capacity" : planFailure.message;
        services.cpu.release(surfaceProgram);
        return output;
    }

    const YkRecipePlanSet& set = sets[0];
    std::vector<std::uint8_t> memoryBytes(set.totalBytes);
    const bool needsElementFilterMask = std::any_of(steps.begin(), steps.end(), [](const auto& step) {
        return step.kind == YK_RECIPE_PLAN_ELEMENT_FILTER;
    });
    std::vector<std::uint8_t> maskBytes;
    if (needsElementFilterMask) maskBytes.resize(set.capacityBucket);
    YkRecipePlanMemory memory{};
    memory.bytes = memoryBytes.data(); memory.byteCapacity = static_cast<std::uint32_t>(memoryBytes.size());
    memory.capacity = set.capacityBucket;
    memory.maskBytes = needsElementFilterMask ? maskBytes.data() : nullptr;
    memory.maskCapacity = needsElementFilterMask ? static_cast<std::uint32_t>(maskBytes.size()) : 0u;
    std::vector<YkRecipePlanMemory> memories{memory};
    std::vector<YkRecipePlanStepCache> caches(steps.size());
    std::vector<YkRecipePlanStepResult> results(steps.size());
    std::vector<std::uint32_t> scalarSlots(instructions.size());
    YkRecipePlanEvaluationInputs inputs{};
    inputs.instructions = reinterpret_cast<const YkRecipePlanInstruction*>(instructions.data());
    inputs.instructionCount = static_cast<std::uint32_t>(instructions.size());
    inputs.layerName = entry.planLayerName.c_str(); inputs.elementName = entry.planElementName.c_str();
    inputs.layerOp = entry.planLayerOp; inputs.blendRadius = entry.planBlendRadius;
    inputs.evaluate = &EvaluateRecipePlanSurface; inputs.user = &evaluator;
    inputs.boundsMin[0] = entry.boundCenter.x - entry.boundRadius;
    inputs.boundsMin[1] = entry.boundCenter.y - entry.boundRadius;
    inputs.boundsMin[2] = entry.boundCenter.z - entry.boundRadius;
    inputs.boundsMax[0] = entry.boundCenter.x + entry.boundRadius;
    inputs.boundsMax[1] = entry.boundCenter.y + entry.boundRadius;
    inputs.boundsMax[2] = entry.boundCenter.z + entry.boundRadius;
    inputs.pathRows = entry.pathInstances.empty() ? nullptr : entry.pathInstances.data();
    inputs.pathRowCount = static_cast<std::uint32_t>(entry.pathInstances.size());
    inputs.pathRowStride = sizeof(Yeroket::Sdf::Kernels::PathInstance);
    inputs.scalarSlots = scalarSlots.data(); inputs.scalarSlotCount = static_cast<std::uint32_t>(scalarSlots.size());
    YkRecipePlanDiagnostic evaluationDiagnostic{};
    const auto evaluationStatus = services.plan.evaluateStale(
        steps.data(), static_cast<std::uint32_t>(steps.size()), sets.data(), static_cast<std::uint32_t>(sets.size()),
        &inputs, memories.data(), static_cast<std::uint32_t>(memories.size()), caches.data(),
        static_cast<std::uint32_t>(caches.size()), results.data(), static_cast<std::uint32_t>(results.size()),
        &evaluationDiagnostic);
    if (evaluationStatus != YK_RECIPE_PLAN_OK) {
        output.diagnostic = evaluationDiagnostic.message[0] == '\0' ? "recipe plan surface evaluation failed" : evaluationDiagnostic.message;
        services.cpu.release(surfaceProgram);
        return output;
    }
    if (memories[0].liveCount == 0u) {
        output.diagnostic = "recipe plan surface evaluation produced no points within the derived bounds";
        services.cpu.release(surfaceProgram);
        return output;
    }

    std::vector<YkRecipePlanTapeInstruction> lowered(set.maximumTapeInstructionCount);
    std::uint32_t loweredCount = 0u;
    YkRecipePlanExpansionInfo expansion{};
    YkRecipePlanDiagnostic loweringDiagnostic{};
    const auto loweringStatus = services.plan.lowerTapeFromMemory(
        reinterpret_cast<const YkRecipePlanInstruction*>(instructions.data()),
        static_cast<std::uint32_t>(instructions.size()), entry.planLayerName.c_str(), entry.planElementName.c_str(),
        entry.planLayerOp, entry.planBlendRadius, memories.data(), &set, lowered.data(),
        static_cast<std::uint32_t>(lowered.size()), &loweredCount, &output.valueCount, &output.positionCount,
        &expansion, &loweringDiagnostic);
    services.cpu.release(surfaceProgram);
    if (loweringStatus != YK_RECIPE_PLAN_OK || loweredCount > lowered.size()) {
        output.diagnostic = loweringDiagnostic.message[0] == '\0' ? "generated recipe plan tape lowering failed" : loweringDiagnostic.message;
        output.diagnostic += " (expanded points=" + std::to_string(expansion.pointCount) +
            ", records=" + std::to_string(expansion.recordCount) + ")";
        return output;
    }
    static_assert(sizeof(YkRecipePlanTapeInstruction) == sizeof(YkRecipeGpuTapeInstruction));
    output.instructions.resize(loweredCount);
    if (loweredCount != 0u)
        std::memcpy(output.instructions.data(), lowered.data(), loweredCount * sizeof(lowered[0]));
    output.status = YK_RECIPE_GPU_OK;
    return output;
}

inline std::string WithGlyphOutlineBuffer(const std::string& source, std::uint32_t binding,
                                          std::uint32_t set = 0u) {
    constexpr std::string_view marker = "#endif // GLYPHOUTLINEINSTANCE_GLSL\n";
    const auto at = source.find(marker);
    if (at == std::string::npos) return source;
    std::string output = source;
    output.insert(at + marker.size(),
        "layout(set = " + std::to_string(set) + ", std430, binding = " + std::to_string(binding) +
        ") readonly buffer GlyphOutlineBuffer {\n"
        "    GlyphOutlineInstance glyphOutlineInstances[];\n"
        "};\n");
    return output;
}

inline std::string WithPathInstanceBuffer(const std::string& source, std::uint32_t binding,
                                          std::uint32_t set = 0u) {
    constexpr std::string_view marker = "#endif // PATHINSTANCE_GLSL\n";
    const auto at = source.find(marker);
    if (at == std::string::npos) return source;
    std::string output = source;
    output.insert(at + marker.size(),
        "layout(set = " + std::to_string(set) + ", std430, binding = " + std::to_string(binding) +
        ") readonly buffer PathInstanceBuffer {\n"
        "    PathInstance pathInstances[];\n"
        "};\n");
    return output;
}

inline std::string WithoutGlyphOutlineKernel(const std::string& source) {
    constexpr std::string_view signature = "float SdfCore_GlyphOutline(";
    const auto begin = source.find(signature);
    if (begin == std::string::npos) return source;
    const auto open = source.find('{', begin);
    if (open == std::string::npos) return source;
    int depth = 0;
    std::size_t end = open;
    for (; end < source.size(); ++end) {
        if (source[end] == '{') ++depth;
        else if (source[end] == '}' && --depth == 0) { ++end; break; }
    }
    std::string output = source;
    output.erase(begin, end - begin);
    return output;
}

// Pointer/count spelling for existing shader-test call sites.  The retired emitter accepted
// this shape; keeping only this thin service adapter lets those tests migrate without exposing
// any old lowering implementation or generated type.
[[nodiscard]] inline std::string RecipeGpuField(
    const SdfInstruction* instructions,
    std::uint32_t count,
    std::uint32_t recipeId,
    bool declaredPositionOutParam = false,
    const RecipeRegistry* /*registry*/ = nullptr,
    std::span<const Yeroket::Sdf::Kernels::GlyphOutlineInstance> /*glyphInstances*/ = {},
    std::uint32_t glyphIndexBase = 0u,
    std::span<const Yeroket::Sdf::Kernels::PathInstance> pathRows = {},
    bool readInstructionOperands = false,
    bool boundedGlyph = false,
    bool carryMaterialId = false,
    std::uint32_t materialDefault = 0u,
    bool carryEmission = false) {
    return RecipeGpuField(
        std::span<const SdfInstruction>(instructions, count), recipeId, declaredPositionOutParam,
        pathRows, glyphIndexBase, boundedGlyph, readInstructionOperands, carryMaterialId,
        materialDefault, carryEmission);
}

} // namespace Vixen::SVO::Recipe
