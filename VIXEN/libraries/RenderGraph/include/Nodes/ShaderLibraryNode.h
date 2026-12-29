#pragma once

#include "Core/TypedNodeInstance.h"
#include "Core/NodeType.h"
#include "Data/Nodes/ShaderLibraryNodeConfig.h"
#include <ShaderDataBundle.h>
#include <ShaderBundleBuilder.h>
#include <atomic>
#include <memory>
#include <functional>
#include <future>
#include <vector>

// Forward declarations
namespace CashSystem {
    class ShaderModuleCacher;
    struct ShaderModuleWrapper;
}

namespace Vixen::RenderGraph {

/**
 * @brief Node type for shader library management
 *
 * Manages multiple shader programs with compile-time type safety.
 * Minimal implementation: synchronous compilation only.
 *
 * Type ID: 110
 */
class ShaderLibraryNode;

class ShaderLibraryNodeType : public TypedNodeType<ShaderLibraryNodeConfig, ShaderLibraryNode> {
public:
    ShaderLibraryNodeType(const std::string& typeName = "ShaderLibrary")
        : TypedNodeType<ShaderLibraryNodeConfig, ShaderLibraryNode>(typeName) {}
    virtual ~ShaderLibraryNodeType() = default;

};

/**
 * @brief Typed node instance for shader library (minimal synchronous version)
 *
 * Uses ShaderLibraryNodeConfig for compile-time type safety.
 *
 * Inputs: None (programs registered via API)
 *
 * Outputs:
 * - SHADER_PROGRAMS (ShaderProgramDescriptor*[]) - Array of program descriptors
 *
 * API:
 * - RegisterProgram() - Add shader program definition
 * - GetProgram() - Get compiled program descriptor by ID
 */
class ShaderLibraryNode : public TypedNode<ShaderLibraryNodeConfig> {
public:

    ShaderLibraryNode(
        const std::string& instanceName,
        NodeType* nodeType
    );
    ~ShaderLibraryNode() override = default;

    /// Recipe-Live-App-Bucketed-Dispatch Inc4 M3: read the real device's resolved GLSL compile
    /// target versions (Vulkan/SPIR-V shorthand, e.g. 130/160), for a caller OUTSIDE the graph
    /// that needs to compile GLSL directly via ShaderManagement::ShaderCompiler (bypassing this
    /// node's own RegisterShaderBuilder callback path entirely) but must still target the SAME
    /// environment every other shader in the graph targets -- ShaderCompiler's own
    /// CompilationOptions default (Vulkan 1.2/SPIR-V 1.5) is a safe FLOOR, not necessarily what
    /// the actual selected device supports, and a #version 460 GLSL source can fail to compile
    /// ("Unable to parse built-ins") against too-low a target environment. 120/150 (this node's
    /// own pre-device-metadata defaults) until OnDeviceMetadata has actually fired once.
    auto RecipeBundle() const {return shaderBundle_;}
    int GetDeviceVulkanVersion() const { return deviceVulkanVersion; }
    int GetDeviceSpirvVersion() const { return deviceSpirvVersion; }

    // ===== Program Management API =====

    /**
     * @brief Register shader program via builder function
     *
     * Accepts a function that configures and returns a ShaderBundleBuilder.
     * This decouples the node from builder implementation details.
     * Can be called multiple times to register multiple shader programs.
     *
     * @param builderFunc Function that returns configured ShaderBundleBuilder
     *
     * Example:
     * @code
     * shaderLibNode->RegisterShaderBuilder([](int vulkanVer, int spirvVer) {
     *     ShaderManagement::ShaderBundleBuilder builder;
     *     builder.SetProgramName("ComputeTest")
     *            .SetTargetVulkanVersion(vulkanVer)
     *            .SetTargetSpirvVersion(spirvVer)
     *            .AddStageFromFile(ShaderManagement::ShaderStage::Compute, "ComputeTest.comp", "main");
     *     return builder;
     * });
     * @endcode
     */
    void RegisterShaderBuilder(
        std::function<::ShaderManagement::ShaderBundleBuilder(int vulkanVersion, int spirvVersion)> builderFunc
    );

    // ===== Off-thread precompile (swap-at-boundary shader recompile) =====

    /**
     * @brief Start compiling the first registered shader program on a worker thread.
     *
     * The builder callback runs HERE (the caller's thread: it reads application state such as the
     * live recipe table), and only the resulting ShaderBundleBuilder::Build() moves to the worker.
     * Build() fills the on-disk SPIR-V cache and its finished bundle is handed to the next Compile of
     * this node (the frame boundary swap), which then skips the rebuild. A second call supersedes the first: the older job
     * is retired (its shader build cannot be cancelled; it is waited for before the device goes away). No-op without a
     * registered builder.
     *
     * R864.4: each warmer runs on the same worker after a successful Build(), with the finished
     * bundle (ComputePipelineNode::MakePipelineWarmer creates the consumer pipeline through its
     * cacher key). IsPrecompileReady() therefore also means "consumer pipelines exist", and the
     * swap Compile finds them instead of creating them on the frame thread. A warmer returns why it
     * created nothing (empty = created): the swap Compile then creates that pipeline on the frame
     * thread, which can hold a frame for many seconds, so PrecompileSkips() lets the host report it.
     */
    using PipelineWarmer = std::function<std::string(const std::shared_ptr<::ShaderManagement::ShaderDataBundle>&)>;
    void BeginPrecompile(std::vector<PipelineWarmer> warmers = {});

    // Capture the callable, not its product. A packaged future does not
    // join the worker when a newer transaction supersedes this one.
    std::function<void()> DeferRecipeBuild(std::vector<PipelineWarmer> warmers) {
        if (shaderBuilderFuncs.empty()) throw std::logic_error("recipe builder missing");
        acceptedPrecompile_=false;
        if (precompile_.valid()) retiredPrecompiles_.push_back(std::move(precompile_));
        std::erase_if(retiredPrecompiles_,[](auto& job) {
            return job.wait_for(std::chrono::seconds(0))==std::future_status::ready;
        });
        precompileVulkan_=deviceVulkanVersion;
        precompileSpirv_=deviceSpirvVersion;
        auto work=std::make_shared<std::packaged_task<PrecompileResult()>>(
            [build=shaderBuilderFuncs.front(),vk=precompileVulkan_,spv=precompileSpirv_,
             stop=stopWarming_,warmers=std::move(warmers)] {
                PrecompileResult ready;
                if (stop->load()) return ready;
                auto builder=build(vk,spv);
                auto result=builder.Build();
                if (!result.success || !result.bundle) {
                    ready.skips.push_back("recipe compile failed: "+result.errorMessage);
                    return ready;
                }
                std::shared_ptr<::ShaderManagement::ShaderDataBundle> bundle=std::move(result.bundle);
                for (auto& warm:warmers) {
                    if (stop->load()) return ready;
                    auto reason=warm(bundle);
                    if (!reason.empty()) {
                        ready.skips.push_back(std::move(reason));
                        return ready;
                    }
                }
                ready.bundle=std::move(bundle);
                return ready;
            });
        precompile_=work->get_future().share();
        return [work]{(*work)();};
    }

    /// True when no precompile is running (none started, or the latest one finished).
    [[nodiscard]] bool IsPrecompileReady() const;
    [[nodiscard]] bool PrecompileSucceeded() const;
    // Keep the old bundle through downstream pipeline compilation. A rejected
    // wave can rebind the exact same shaders without invoking a compiler.
    void AcceptPrecompile() noexcept {
        previousBundle_ = shaderBundle_;
        acceptedPrecompile_ = true;
        restoringBundle_ = false;
    }
    void CommitAcceptance() noexcept { previousBundle_.reset(); }
    void CancelAcceptance() noexcept {
        acceptedPrecompile_ = false;
        shaderBundle_ = std::move(previousBundle_);
        restoringBundle_ = true;
    }
    [[nodiscard]] bool AwaitingActivation() const noexcept { return acceptedPrecompile_; }

    /// Why the latest finished precompile left pipelines to the frame thread; empty when it left none.
    /// Call between IsPrecompileReady() and the swap Compile, which consumes the result.
    [[nodiscard]] std::vector<std::string> PrecompileSkips() const;

    /// Block until the latest precompile has finished (used by deterministic capture).
    void WaitPrecompile();

protected:
    // Template method pattern - override *Impl() methods
    void TypedSetupImpl(TypedSetupContext& ctx) override;
    void TypedCompileImpl(TypedCompileContext& ctx) override;
    void TypedExecuteImpl(TypedExecuteContext& ctx) override;
    void TypedCleanupImpl(TypedCleanupContext& ctx) override;
    /// Waits for the precompile workers: their warmers create pipelines on the device that is released next.
    void DeviceReleaseImpl() override;

private:
    // Note: device member is inherited from base class NodeInstance
    // Set in Setup() via SetDevice(), used throughout Compile()

    // CashSystem integration - cached during Compile()
    CashSystem::ShaderModuleCacher* shaderModuleCacher = nullptr;

    // ShaderManagement integration - Phase 1
    std::shared_ptr<::ShaderManagement::ShaderDataBundle> shaderBundle_;

    // Loaded shader modules (cached from ShaderModuleCacher)
    std::shared_ptr<CashSystem::ShaderModuleWrapper> vertexShader;
    std::shared_ptr<CashSystem::ShaderModuleWrapper> fragmentShader;

    // Device metadata (received via EventBus).
    // Defaults are a conservative safe floor (Vulkan 1.2 / SPIR-V 1.5) so that any shader compiled
    // before DeviceMetadataEvent is received never targets a higher SPIR-V version than a Vulkan-1.2
    // device can accept (e.g. Mesa Dozen on WSL2 reports apiVersion = 1.2 even though the instance
    // requests 1.3).  Once OnDeviceMetadata fires these are replaced with the device's real caps.
    int deviceVulkanVersion = 120;  // Safe floor: Vulkan 1.2
    int deviceSpirvVersion = 150;   // Safe floor: SPIR-V 1.5 (matches Vulkan 1.2 per spec §46.1)
    bool hasReceivedDeviceMetadata = false;

    // Event handlers
    void OnDeviceMetadata(const Vixen::EventBus::BaseEventMessage& message);

    // Shader builder functions (registered via RegisterShaderBuilder)
    std::vector<std::function<::ShaderManagement::ShaderBundleBuilder(int, int)>> shaderBuilderFuncs;

    // Latest off-thread precompile and the superseded ones still running.
    // A precompile yields the built bundle (null when the build failed). The next Compile of this node
    // consumes a FINISHED latest bundle instead of rebuilding it (preprocess, cache lookup, reflection and
    // SDI generation cost ~65 ms per library on the frame thread); an unfinished one is retired unused.
    struct PrecompileResult {
        std::shared_ptr<::ShaderManagement::ShaderDataBundle> bundle;
        std::vector<std::string> skips;
    };
    std::shared_ptr<::ShaderManagement::ShaderDataBundle> previousBundle_;
    bool restoringBundle_ = false;
    bool acceptedPrecompile_ = false;
    std::shared_future<PrecompileResult> precompile_;
    std::vector<std::shared_future<PrecompileResult>> retiredPrecompiles_;
    std::shared_ptr<std::atomic<bool>> stopWarming_ = std::make_shared<std::atomic<bool>>(false);
    int precompileVulkan_ = 0;
    int precompileSpirv_ = 0;

    // Task profile for compile-time cost estimation (Sprint 6.5)
    ITaskProfile* compileProfile_ = nullptr;

    // Helper methods
    void RegisterShaderModuleCacher();
    void InitializeShaderModuleCacher();
    void CompileShaderBundle(int targetVulkan, int targetSpirv);
    void CreateShaderModules();
};

} // namespace Vixen::RenderGraph
