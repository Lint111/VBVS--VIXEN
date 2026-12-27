#include "Nodes/ShaderLibraryNode.h"
#include "Core/NodeRegistration.h"
#include "Core/RenderGraph.h"
#include "VulkanDevice.h"
#include "Core/NodeLogging.h"
#include "Core/TaskProfiles/SimpleTaskProfile.h"  // Sprint 6.5: Profile integration
#include "error/VulkanError.h"
#include "MainCacher.h"
#include "ShaderModuleCacher.h"
#include "FrameTrace.h"
#include <ShaderBundleBuilder.h>
#include <ShaderCompiler.h>
#include <chrono>
#include <exception>
#include "Message.h"
#include "MessageBus.h"

namespace Vixen::RenderGraph {

// ====== ShaderLibraryNodeType ======


// ====== ShaderLibraryNode ======

ShaderLibraryNode::ShaderLibraryNode(
    const std::string& instanceName,
    NodeType* nodeType
)
    : TypedNode<ShaderLibraryNodeConfig>(instanceName, nodeType)
{
}

void ShaderLibraryNode::TypedSetupImpl(TypedSetupContext& ctx) {
    NODE_LOG_DEBUG("ShaderLibraryNode::Setup: Called - graph-scope initialization");

    // Subscribe to DeviceMetadataEvent for shader version validation
    if (GetMessageBus()) {
        SubscribeToMessage(
            Vixen::EventBus::DeviceMetadataEvent::TYPE,
            [this](const Vixen::EventBus::BaseEventMessage& msg) {
                this->OnDeviceMetadata(msg);
                return true;
            }
        );
        NODE_LOG_INFO("ShaderLibraryNode: Subscribed to DeviceMetadataEvent");
    } else {
        NODE_LOG_WARNING("ShaderLibraryNode: MessageBus not available - cannot subscribe to device metadata");
    }

    RegisterShaderModuleCacher();

    // Sprint 6.5: Register compile-time task profile for cost estimation
    std::string profileId = GetInstanceName() + "_compile";
    compileProfile_ = GetOrCreateProfile<SimpleTaskProfile>(profileId, profileId, "pipeline");
    if (compileProfile_) {
        RegisterPhaseProfile(TaskProfilePhase::Compile, compileProfile_);
        NODE_LOG_INFO("[ShaderLibraryNode] Registered compile profile: " + profileId);
    }

    NODE_LOG_DEBUG("ShaderLibraryNode::Setup: Complete");
}

void ShaderLibraryNode::RegisterShaderBuilder(
    std::function<ShaderManagement::ShaderBundleBuilder(int, int)> builderFunc
) {
    shaderBuilderFuncs.push_back(builderFunc);
    NODE_LOG_DEBUG("ShaderLibraryNode::RegisterShaderBuilder: Builder function registered (total: " +
                  std::to_string(shaderBuilderFuncs.size()) + ")");
}

void ShaderLibraryNode::TypedCompileImpl(TypedCompileContext& ctx) {
    NODE_LOG_DEBUG("ShaderLibraryNode::Compile: START - Phase G shader builder");

    // Sprint 6.5: Start compile timing (RAII - records on scope exit)
    auto compileSample = compileProfile_ ? compileProfile_->Sample() : ITaskProfile::Sampler(nullptr);

    // Access VulkanDevice input (compile-time dependency)
    VulkanDevice* devicePtr = ctx.In(ShaderLibraryNodeConfig::VULKAN_DEVICE_IN);
    if (devicePtr == nullptr) {
        throw std::runtime_error("ShaderLibraryNode: VulkanDevice input is null during Compile");
    }

    NODE_LOG_DEBUG("ShaderLibraryNode::Compile: VulkanDevice retrieved: " + std::to_string(reinterpret_cast<uint64_t>(devicePtr)));
    SetDevice(devicePtr);

    InitializeShaderModuleCacher();

    // Determine target shader versions
    int targetVulkan = deviceVulkanVersion;
    int targetSpirv = deviceSpirvVersion;
    if (hasReceivedDeviceMetadata) {
        NODE_LOG_INFO("ShaderLibraryNode: Using device metadata (Vulkan " + std::to_string(targetVulkan) +
                      ", SPIR-V " + std::to_string(targetSpirv) + ")");
    } else {
        NODE_LOG_WARNING("ShaderLibraryNode: Using default versions (Vulkan " + std::to_string(targetVulkan) +
                         ", SPIR-V " + std::to_string(targetSpirv) + ")");
    }

    CompileShaderBundle(targetVulkan, targetSpirv);
    CreateShaderModules();

    // Output device and shader data bundle
    ctx.Out(ShaderLibraryNodeConfig::VULKAN_DEVICE_OUT, device);
    ctx.Out(ShaderLibraryNodeConfig::SHADER_DATA_BUNDLE, shaderBundle_);

    NODE_LOG_INFO("ShaderLibraryNode: All outputs set - ready for downstream nodes");
}

void ShaderLibraryNode::TypedExecuteImpl(TypedExecuteContext& ctx) {
    // Intentional no-op: shader compilation happens in CompileImpl; nothing to do per-frame.
}

void ShaderLibraryNode::TypedCleanupImpl(TypedCleanupContext& ctx) {
    NODE_LOG_DEBUG("Cleanup: ShaderLibraryNode - releasing resources");

    // Release shared_ptrs (cacher owns the VkShaderModule handles and will destroy them)
    NODE_LOG_DEBUG("ShaderLibraryNode: Releasing shader module references (cacher owns resources)");
    vertexShader.reset();
    fragmentShader.reset();

    NODE_LOG_DEBUG("Cleanup: ShaderLibraryNode complete");
}

void ShaderLibraryNode::DeviceReleaseImpl() {
    // A driver compile in progress cannot be interrupted, but the pipelines behind it are not started any more.
    stopWarming_->store(true);
    if (precompile_.valid()) retiredPrecompiles_.push_back(std::move(precompile_));
    for (const auto& job : retiredPrecompiles_) job.wait();
    retiredPrecompiles_.clear();
    precompile_ = {};
    stopWarming_ = std::make_shared<std::atomic<bool>>(false);  // a node that survives a device loss compiles again
}

void ShaderLibraryNode::BeginPrecompile(std::vector<PipelineWarmer> warmers) {
    if (shaderBuilderFuncs.empty()) {
        return;
    }
    acceptedPrecompile_ = false;
    if (precompile_.valid()) {
        retiredPrecompiles_.push_back(std::move(precompile_));
    }
    std::erase_if(retiredPrecompiles_, [](const std::shared_future<PrecompileResult>& job) {
        return job.wait_for(std::chrono::seconds(0)) == std::future_status::ready;
    });

    std::shared_ptr<::ShaderManagement::ShaderBundleBuilder> builder;
    {
        // Benchmark-only span: the builder callback splices the live recipe table into the source.
        VIXEN_FRAME_TRACE_SCOPE("recipe-edit", "emit:" + GetInstanceName());
        builder = std::make_shared<::ShaderManagement::ShaderBundleBuilder>(
            shaderBuilderFuncs[0](deviceVulkanVersion, deviceSpirvVersion));
    }
    precompileVulkan_ = deviceVulkanVersion;
    precompileSpirv_ = deviceSpirvVersion;
    precompile_ = std::async(std::launch::async, [builder, name = GetInstanceName(), stop = stopWarming_,
                                                   warmers = std::move(warmers)]() -> PrecompileResult {
        static_cast<void>(name);  // read only by the benchmark-build spans below
        PrecompileResult prepared;
        {
            VIXEN_FRAME_TRACE_SCOPE("recipe-edit", "spirv:" + name);
            // A failed build prevents publication of the entire generation.
            auto result = builder->Build();
            if (!result.success) {
                prepared.skips.push_back("the shader build failed: " + result.errorMessage);
                return prepared;
            }
            prepared.bundle = std::move(result.bundle);
        }
        for (const auto& warm : warmers) {
            if (stop->load()) break;
            VIXEN_FRAME_TRACE_SCOPE("recipe-edit", "precreate:" + name);
            try {
                if (std::string skip = warm(prepared.bundle); !skip.empty()) prepared.skips.push_back(std::move(skip));
            } catch (const std::exception& error) {
                prepared.skips.push_back(error.what());
            }
        }
        return prepared;
    }).share();
}

std::vector<std::string> ShaderLibraryNode::PrecompileSkips() const {
    return precompile_.valid() && IsPrecompileReady() ? precompile_.get().skips : std::vector<std::string>{};
}

bool ShaderLibraryNode::PrecompileSucceeded() const {
    return precompile_.valid() && IsPrecompileReady() && precompile_.get().bundle &&
           precompileVulkan_ == deviceVulkanVersion && precompileSpirv_ == deviceSpirvVersion;
}

bool ShaderLibraryNode::IsPrecompileReady() const {
    return !precompile_.valid() || precompile_.wait_for(std::chrono::seconds(0)) == std::future_status::ready;
}

void ShaderLibraryNode::WaitPrecompile() {
    if (precompile_.valid()) {
        precompile_.wait();
    }
}

void ShaderLibraryNode::OnDeviceMetadata(const Vixen::EventBus::BaseEventMessage& message) {
    auto* metadataEvent = static_cast<const Vixen::EventBus::DeviceMetadataEvent*>(&message);
    if (!metadataEvent) {
        NODE_LOG_WARNING("ShaderLibraryNode: Received invalid DeviceMetadataEvent");
        return;
    }

    const auto& selectedDevice = metadataEvent->GetSelectedDevice();
    deviceVulkanVersion = selectedDevice.GetVulkanVersionShorthand();
    deviceSpirvVersion = selectedDevice.GetSpirvVersionShorthand();
    hasReceivedDeviceMetadata = true;

    NODE_LOG_INFO("ShaderLibraryNode: Device metadata received - " + selectedDevice.deviceName +
                  " (Vulkan " + std::to_string(deviceVulkanVersion) +
                  ", SPIR-V " + std::to_string(deviceSpirvVersion) + ")");
}

void ShaderLibraryNode::RegisterShaderModuleCacher() {
    auto& mainCacher = GetOwningGraph()->GetMainCacher();
    if (mainCacher.IsRegistered(typeid(CashSystem::ShaderModuleWrapper))) {
        NODE_LOG_DEBUG("ShaderLibraryNode: ShaderModuleCacher already registered");
        return;
    }

    NODE_LOG_DEBUG("ShaderLibraryNode: Registering ShaderModuleCacher...");
    mainCacher.RegisterCacher<
        CashSystem::ShaderModuleCacher,
        CashSystem::ShaderModuleWrapper,
        CashSystem::ShaderModuleCreateParams
    >(
        typeid(CashSystem::ShaderModuleWrapper),
        "ShaderModule",
        true  // device-dependent
    );
    NODE_LOG_DEBUG("ShaderLibraryNode: ShaderModuleCacher registered");
}

void ShaderLibraryNode::InitializeShaderModuleCacher() {
    auto& mainCacher = GetOwningGraph()->GetMainCacher();
    NODE_LOG_DEBUG("ShaderLibraryNode: Getting ShaderModuleCacher from MainCacher...");

    shaderModuleCacher = mainCacher.GetCacher<
        CashSystem::ShaderModuleCacher,
        CashSystem::ShaderModuleWrapper,
        CashSystem::ShaderModuleCreateParams
    >(typeid(CashSystem::ShaderModuleWrapper), device);

    if (!shaderModuleCacher) {
        throw std::runtime_error("ShaderLibraryNode: Failed to get ShaderModuleCacher (device=" +
                                 std::to_string(reinterpret_cast<uint64_t>(device)) + ")");
    }

    NODE_LOG_DEBUG("ShaderLibraryNode: ShaderModuleCacher initialized successfully");
}

void ShaderLibraryNode::CompileShaderBundle(int targetVulkan, int targetSpirv) {
    if (shaderBuilderFuncs.empty()) {
        throw std::runtime_error("ShaderLibraryNode: No shader builders registered. Call RegisterShaderBuilder() before compilation.");
    }

    // MVP: Compile only first registered shader program
    NODE_LOG_DEBUG("ShaderLibraryNode: Compiling shader bundle (first of " +
                   std::to_string(shaderBuilderFuncs.size()) + " registered)");

    if (acceptedPrecompile_ && precompile_.valid()) {
        acceptedPrecompile_ = false;
        if (precompile_.wait_for(std::chrono::seconds(0)) != std::future_status::ready) {
            retiredPrecompiles_.push_back(std::move(precompile_));  // not finished: never used, waited for before the device goes away
        } else {
            const auto prepared = precompile_.get().bundle;
            precompile_ = {};  // consume once
            if (prepared && precompileVulkan_ == targetVulkan && precompileSpirv_ == targetSpirv) {
                NODE_LOG_INFO("ShaderLibraryNode: using the precompiled shader bundle (no frame-thread rebuild)");
                shaderBundle_ = prepared;
                return;
            }
        }
    }

    ShaderManagement::ShaderBundleBuilder builder = shaderBuilderFuncs[0](targetVulkan, targetSpirv);
    auto result = builder.Build();

    if (!result.success) {
        throw std::runtime_error("ShaderLibraryNode: Shader compilation failed: " + result.errorMessage);
    }

    NODE_LOG_INFO("ShaderLibraryNode: Shader bundle built (compile: " +
                  std::to_string(result.compileTime.count()) + "ms, reflect: " +
                  std::to_string(result.reflectTime.count()) + "ms)");

    shaderBundle_ = std::move(result.bundle);
}

void ShaderLibraryNode::CreateShaderModules() {
    NODE_LOG_INFO("ShaderLibraryNode: Creating VkShaderModules via CashSystem");

    for (const auto& stage : shaderBundle_->program.stages) {
        VkShaderStageFlagBits vkStage;
        const char* stageName;

        if (stage.stage == ShaderManagement::ShaderStage::Vertex) {
            vkStage = VK_SHADER_STAGE_VERTEX_BIT;
            stageName = "Vertex";
        } else if (stage.stage == ShaderManagement::ShaderStage::Fragment) {
            vkStage = VK_SHADER_STAGE_FRAGMENT_BIT;
            stageName = "Fragment";
        } else {
            continue;
        }

        auto shaderWrapper = shaderModuleCacher->GetOrCreateFromSpirv(
            stage.spirvCode,
            stage.entryPoint,
            {},
            vkStage,
            std::string("Draw_") + stageName
        );

        if (stage.stage == ShaderManagement::ShaderStage::Vertex) {
            vertexShader = shaderWrapper;
        } else {
            fragmentShader = shaderWrapper;
        }

        NODE_LOG_INFO("ShaderLibraryNode: " + std::string(stageName) + " shader module created (VkShaderModule: " +
                      std::to_string(reinterpret_cast<uint64_t>(shaderWrapper->shaderModule)) + ")");
    }

    NODE_LOG_INFO("ShaderLibraryNode: All shader modules successfully created");
}

} // namespace Vixen::RenderGraph

// Self-registration (M3): registrar kept in this TU; RenderGraphNodes is whole-archived so it is not stripped.
VIXEN_REGISTER_NODE(Vixen::RenderGraph::ShaderLibraryNodeType);
