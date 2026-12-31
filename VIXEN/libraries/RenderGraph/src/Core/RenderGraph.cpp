#include <optional>
#include "Core/ImageUsage.h"
#include "EnvironmentFlags.h"
#include "Core/VariadicTypedNode.h"
#include "Core/RenderGraph.h"
#include "KernelDispatch/FramePipeline.h"
#include "Core/CalibrationStore.h"
#include "Data/Core/ResourceConfig.h"
#include "CapabilityGraph.h"
#include "Core/IGraphCompilable.h"
#include "Core/PhaseTiming.h"
#include "PrepareCompileProbe.h"
#include "FrameTrace.h"
#include "Core/ICommandBufferPreallocator.h"  // Capability interface — command-buffer pre-allocation without concrete-node coupling (AR#3/#4)
#include "KernelDispatch/TaskExecutor.h"
#include "VulkanDevice.h"
#include "Core/BoundedQueueIdle.h"
#include "RuntimeCachePaths.h"
#include "Message.h"  // FrameStartEvent, FrameEndEvent
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <stdexcept>
#include <unordered_set>
#include <filesystem>
#include <iomanip>
#include <sstream>
#include <system_error>
#include <cstdlib>  // std::getenv / std::atoi — device-loss fault-injection hook (VIXEN_SIMULATE_DEVICE_LOSS)
#include <cstring>
#include "Nodes/Common/GpuDeviceClass.h"
#include <limits>
#include <thread>
#include <future>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

// Logging macros for RenderGraph (uses mainLogger instead of nodeLogger). All message evaluation
// is owned by the logger library's single compile-time seam.
#define GRAPH_LOG_DEBUG(msg) VIXEN_LOG_DEBUG(mainLogger, msg)
#define GRAPH_LOG_INFO(msg) VIXEN_LOG_INFO(mainLogger, msg)
#define GRAPH_LOG_WARNING(msg) VIXEN_LOG_WARNING(mainLogger, msg)
#define GRAPH_LOG_ERROR(msg) VIXEN_LOG_ERROR(mainLogger, msg)
#define GRAPH_LOG_CRITICAL(msg) VIXEN_LOG_CRITICAL(mainLogger, msg)

namespace Vixen::RenderGraph {

namespace {
void WaitUntil(std::chrono::steady_clock::time_point deadline) {
#ifdef _WIN32
    struct Timer {
        HANDLE handle = CreateWaitableTimerExW(nullptr, nullptr,
            CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_MODIFY_STATE | SYNCHRONIZE);
        ~Timer() { if (handle) CloseHandle(handle); }
    };
    thread_local Timer timer;
    const auto remaining = deadline - std::chrono::steady_clock::now();
    if (remaining <= std::chrono::steady_clock::duration::zero()) return;
    if (timer.handle) {
        LARGE_INTEGER due{};
        due.QuadPart = -(std::chrono::duration_cast<std::chrono::nanoseconds>(remaining).count() + 99) / 100;
        if (SetWaitableTimer(timer.handle, &due, 0, nullptr, nullptr, FALSE) &&
            WaitForSingleObject(timer.handle, INFINITE) == WAIT_OBJECT_0) return;
    }
#endif
    std::this_thread::sleep_until(deadline);
}
uint64_t HashExecutionNodeNames(const std::vector<NodeInstance*>& executionOrder) {
    constexpr uint64_t offsetBasis = 14695981039346656037ULL;
    constexpr uint64_t prime = 1099511628211ULL;
    uint64_t hash = offsetBasis;

    for (const NodeInstance* node : executionOrder) {
        const std::string& name = node->GetInstanceName();
        for (unsigned char byte : name) {
            hash ^= byte;
            hash *= prime;
        }
        hash ^= 0;
        hash *= prime;
    }
    return hash;
}
} // namespace

RenderGraph::RenderGraph(
    NodeTypeRegistry* registry,
    EventBus::MessageBus* messageBus,
    Logger* mainLogger,
    CashSystem::MainCacher* mainCacher
)
    : typeRegistry(registry)
    , messageBus(messageBus)
    , mainCacher(mainCacher)
{
    if (!registry) {
        throw std::runtime_error("Node type registry cannot be null");
    }

    if (mainLogger) {
        this->mainLogger = mainLogger;
    }

    // Measurement mode must be visible in the run log (R761): pacing off is never a product default.
    if (!framePacingEnabled_) {
        GRAPH_LOG_WARNING("[RenderGraph::RenderGraph] frame pacing OFF (VIXEN_FRAME_PACING off): measurement mode");
    }

    if (mainCacher) {
        // The frame pipeline is an adapter over the injected MainCacher executor. It deliberately
        // does not create a RenderGraph-owned worker pool, so frame compute and recurring domains
        // share the same admission budget as T-031's scene-body work.
        framePipeline_ = std::make_unique<KernelDispatch::FramePipeline>(
            mainCacher->GetTaskExecutor());
    }

    // Subscribe to events using RAII ScopedSubscriptions
    if (messageBus) {
        subscriptions_.SetBus(messageBus);

        subscriptions_.SubscribeWithResult<EventBus::QueueSubmitRequestMessage>(
            [this](const EventBus::QueueSubmitRequestMessage& msg) {
                // MessageBus is the MPSC publication boundary. This handler runs on the graph
                // thread; ownership of the immutable request then moves into the fixed drain phase.
                offGraphSubmits_.push_back(SubmitRecord::FromQueueSubmitRequest(msg.request));
                return true;
            }
        );

        subscriptions_.SubscribeWithResult<EventTypes::CleanupRequestedMessage>(
            [this](const EventTypes::CleanupRequestedMessage& msg) {
                this->HandleCleanupRequest(msg);
                return true;
            }
        );

        subscriptions_.Subscribe<EventBus::WindowCloseEvent>(
            [this](const EventBus::WindowCloseEvent& msg) {
                this->HandleWindowClose();
            }
        );

        subscriptions_.SubscribeWithResult<EventTypes::RenderPauseEvent>(
            [this](const EventTypes::RenderPauseEvent& msg) {
                this->HandleRenderPause(msg);
                return true;
            }
        );

        subscriptions_.SubscribeWithResult<EventTypes::WindowResizedMessage>(
            [this](const EventTypes::WindowResizedMessage& msg) {
                this->HandleWindowResize(msg);
                return true;
            }
        );

        subscriptions_.SubscribeWithResult<EventBus::WindowStateChangeEvent>(
            [this](const EventBus::WindowStateChangeEvent& msg) {
                this->HandleWindowStateChange(msg);
                return true;
            }
        );

        subscriptions_.SubscribeWithResult<EventTypes::DeviceSyncRequestedMessage>(
            [this](const EventTypes::DeviceSyncRequestedMessage& msg) {
                this->HandleDeviceSyncRequest(msg);
                return true;
            }
        );
    }

    // Sprint 6.5: Initialize profile registry with built-in factories
    taskProfileRegistry_.Init();
}

void RenderGraph::SetIdleWindowFiller(IdleWindowFiller filler) {
    idleWindowFiller_ = std::move(filler);
    for (auto& [queue, timeline] : queueTimelines_) {
        (void)queue;
        timeline.idleWindowFiller = &idleWindowFiller_;
    }
}

void RenderGraph::PaceFrameUntil(std::chrono::steady_clock::time_point deadline) {
    FrameWaitLedger& ledger = frameWaitLedgers_[activeWaitLedgerIndex_];
    const auto windowStarted = std::chrono::steady_clock::now();
    const auto remaining = deadline - windowStarted;
    if (remaining <= std::chrono::steady_clock::duration::zero()) return;
    const uint64_t initialPrediction = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(remaining).count());
    const uint64_t frameIndex = ledger.frameIndex;
    const bool hasFiller = static_cast<bool>(idleWindowFiller_);
    if (!hasFiller) {
        WaitUntil(deadline);
        ledger.RecordWait(IdleWindow::Kind::FramePace, initialPrediction,
                          static_cast<uint64_t>(std::max<int64_t>(0,
                              std::chrono::duration_cast<std::chrono::nanoseconds>(
                                  std::chrono::steady_clock::now() - windowStarted).count())));
        return;
    }

    for (;;) {
        const auto now = std::chrono::steady_clock::now();
        if (now >= deadline) {
            ledger.RecordWait(IdleWindow::Kind::FramePace, initialPrediction,
                              static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                  now - windowStarted).count()));
            return;
        }
        const uint64_t predicted = static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(deadline - now).count());
        std::stop_source closed;
        const IdleWindow window{IdleWindow::Kind::FramePace, frameIndex, predicted, 0,
                                closed.get_token()};
        if (predicted > 0) idleWindowFiller_(window);
        const auto afterFill = std::chrono::steady_clock::now();
        if (afterFill >= deadline) {
            closed.request_stop();
            ledger.RecordWait(IdleWindow::Kind::FramePace, initialPrediction,
                              static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                  afterFill - windowStarted).count()));
            return;
        }
        const uint64_t boundNs = std::min(predicted, GpuWaitBoundNs());
        WaitUntil(std::min(deadline, afterFill + std::chrono::nanoseconds(boundNs)));
    }
}

size_t RenderGraph::LoadCalibration(const std::filesystem::path& baseDir, const GPUIdentifier& gpu) {
    calibrationStore_ = std::make_unique<CalibrationStore>(baseDir);
    calibrationStore_->SetGPU(gpu);
    auto result = calibrationStore_->Load(taskProfileRegistry_);
    return result.profileCount;
}

bool RenderGraph::SaveCalibration() {
    if (!calibrationStore_) return false;
    auto result = calibrationStore_->Save(taskProfileRegistry_);
    return result.success;
}

RenderGraph::~RenderGraph() {
    PhaseTiming::PrintSummary();
    // Lock census summary (VIXEN_LOCK_CENSUS builds only; a no-op otherwise). Printed before the
    // shutdown event so the numbers cover exactly the frames RenderFrame() sampled.
#if VIXEN_LOCK_CENSUS
    lockCensus_.Report();
#endif

    // Sprint 6.5: Publish shutdown event for CalibrationStore auto-save
    if (messageBus) {
        messageBus->Publish(
            std::make_unique<EventBus::ApplicationShuttingDownEvent>(0)
        );
        messageBus->ProcessMessages();  // Ensure event is processed before cleanup
    }

    // Note: Device-dependent cache cleanup happens in DeviceNode::CleanupImpl()
    // Only cleanup global (device-independent) caches here
    // Guard against corrupted pointer (can happen during exception-triggered destruction)
    if (mainCacher && reinterpret_cast<uintptr_t>(mainCacher) != 0xFFFFFFFFFFFFFFFF) {
        mainCacher->CleanupGlobalCaches();
    }

    // Unsubscribe from events - ScopedSubscriptions handles this automatically via RAII
    // No manual Unsubscribe() calls needed

    // Flush deferred destructions before cleanup
    deferredDestruction.Flush();

    Clear();
}

NodeHandle RenderGraph::AddNodeImpl(NodeType* nodeType, const std::string& instanceName) {
    // Check if instance name already exists
    if (nameToHandle.find(instanceName) != nameToHandle.end()) {
        throw std::runtime_error("Instance name already exists: " + instanceName);
    }

    // Check instancing limits
    NodeTypeId typeId = nodeType->GetTypeId();
    uint32_t currentCount = GetInstanceCount(typeId);
    uint32_t maxInstances = nodeType->GetMaxInstances();
    if (maxInstances > 0 && currentCount >= maxInstances) {
        throw std::runtime_error("Max instance count reached for type: " + nodeType->GetTypeName());
    }

    // Create instance
    auto instance = nodeType->CreateInstance(instanceName);
    if (!instance) {
        throw std::runtime_error("Failed to create instance for type: " + nodeType->GetTypeName());
    }

    // Add to graph
    uint32_t index = static_cast<uint32_t>(instances.size());
    NodeHandle handle = CreateHandle(index);

    instances.push_back(std::move(instance));
    nameToHandle[instanceName] = handle;
    instancesByType[typeId].push_back(instances[index].get());

    // Set handle and owning graph pointer
    instances[index]->SetHandle(handle);
    instances[index]->SetOwningGraph(this);

    // Inject MessageBus for event publishing/subscription
    instances[index]->SetMessageBus(messageBus);

    // Attach node to parent logger (loggers disabled by default)
    instances[index]->RegisterToParentLogger(mainLogger);

    // Add to topology
    topology.AddNode(instances[index].get());

    // Mark as needing compilation
    isCompiled = false;

    return handle;
}

NodeHandle RenderGraph::AddNode(
    const std::string& typeName,
    const std::string& instanceName
) {
    NodeType* type = typeRegistry->GetNodeType(typeName);
    if (!type) {
        throw std::runtime_error("Unknown node type: " + typeName);
    }
    return AddNodeImpl(type, instanceName);
}

NodeHandle RenderGraph::AddNode(NodeTypeId typeId, const std::string& instanceName) {
    NodeType* type = typeRegistry->GetNodeType(typeId);
    if (!type) {
        throw std::runtime_error("Unknown node type ID");
    }
    return AddNodeImpl(type, instanceName);
}

SubGraphHandle RenderGraph::Instantiate(const std::string& typeName,
                                        const std::string& instanceName) {
    NodeType* type = typeRegistry->GetNodeType(typeName);
    auto* groupType = dynamic_cast<IRegisteredSubGraphNodeType*>(type);
    if (!groupType) {
        throw std::runtime_error("Registered node type is not a SubGraphType: " + typeName);
    }
    return groupType->Instantiate(*this, instanceName);
}

SubGraphProviderSelection RenderGraph::InstantiateProviderForInput(
    const Vixen::CapabilityGraph& capabilities,
    NodeHandle target,
    uint32_t targetInput,
    const std::string& instanceName) {
    NodeInstance* targetNode = GetInstanceInternal(target);
    if (!targetNode) throw std::runtime_error("Invalid target node for module provider selection");
    const ResourceDescriptor* targetDesc =
        targetNode->GetNodeType()->GetInputDescriptor(targetInput);
    if (!targetDesc) throw std::runtime_error("Invalid target input for module provider selection");
    if (!targetDesc->nullable || !HasExecute(targetDesc->role)) {
        throw std::runtime_error("Capability-selected module inputs must be optional Execute slots");
    }

    IRegisteredSubGraphNodeType* selectedType = nullptr;
    uint32_t selectedPort = 0;
    for (NodeType* candidate : typeRegistry->GetAllNodeTypes()) {
        auto* groupType = dynamic_cast<IRegisteredSubGraphNodeType*>(candidate);
        if (!groupType || groupType->GetCapabilityName().empty() ||
            !capabilities.IsCapabilityAvailable(std::string(groupType->GetCapabilityName()))) {
            continue;
        }
        for (uint32_t output = 0; output < candidate->GetOutputCount(); ++output) {
            const ResourceDescriptor* outputDesc = candidate->GetOutputDescriptor(output);
            if (!outputDesc || outputDesc->role != SlotRole::Output ||
                outputDesc->type != targetDesc->type ||
                outputDesc->declaredType == std::type_index(typeid(void)) ||
                outputDesc->declaredType != targetDesc->declaredType) {
                continue;
            }
            if (selectedType) {
                throw std::runtime_error("More than one registered group provides the capability-selected input '" +
                                         targetDesc->name + "'");
            }
            selectedType = groupType;
            selectedPort = output;
        }
    }

    if (!selectedType) return {};
    return {selectedType->Instantiate(*this, instanceName), selectedPort};
}

void RenderGraph::ConnectNodes(
    NodeHandle from,
    uint32_t outputIdx,
    NodeHandle to,
    uint32_t inputIdx,
    bool isVariadic,
    SlotRole variadicRole
) {
    NodeInstance* fromNode = GetInstanceInternal(from);
    NodeInstance* toNode = GetInstanceInternal(to);

    if (!fromNode || !toNode) {
        throw std::runtime_error("Invalid node handle");
    }

    GRAPH_LOG_INFO("[RenderGraph::ConnectNodes] Connecting " + fromNode->GetInstanceName() +
                  "[" + std::to_string(outputIdx) + "] -> " + toNode->GetInstanceName() +
                  "[" + std::to_string(inputIdx) + "]");

    // Validate indices
    NodeType* fromType = fromNode->GetNodeType();
    NodeType* toType = toNode->GetNodeType();

    if (outputIdx >= fromType->GetOutputCount()) {
        std::string error = "Invalid output index " + std::to_string(outputIdx) + 
                          " (max: " + std::to_string(fromType->GetOutputCount()) + 
                          ") for node: " + fromNode->GetInstanceName();
        throw std::runtime_error(error);
    }

    auto* variadicTarget = isVariadic ? dynamic_cast<IVariadicNode*>(toNode) : nullptr;
    if (isVariadic && (!variadicTarget || !variadicTarget->GetVariadicSlotInfo(inputIdx))) {
        throw std::runtime_error("Invalid variadic input index " + std::to_string(inputIdx) +
                                 " for node: " + toNode->GetInstanceName());
    }
    if (!isVariadic && inputIdx >= toType->GetInputCount()) {
        std::string error = "Invalid input index " + std::to_string(inputIdx) +
                          " (max: " + std::to_string(toType->GetInputCount()) +
                          ") for node: " + toNode->GetInstanceName();
        throw std::runtime_error(error);
    }

    // VALIDATION: Check if input slot is already connected
    // It's OK for one output to connect to many inputs (fan-out)
    // But NOT OK for many outputs to connect to one input (multiple drivers)
    Resource* existingInput = isVariadic
        ? variadicTarget->GetVariadicSlotInfo(inputIdx)->resource
        : toNode->GetInput(inputIdx, 0);
    if (existingInput != nullptr) {
        // Recoverable, like the index-validation throws above: a bad Connect()
        // must be catchable by the host/mod wiring the graph, not process-fatal.
        std::string error = "Duplicate connection: input slot " + std::to_string(inputIdx) +
                          " of " + toNode->GetInstanceName() + " is already connected. Attempted " +
                          fromNode->GetInstanceName() + "[output " + std::to_string(outputIdx) + "] -> " +
                          toNode->GetInstanceName() + "[input " + std::to_string(inputIdx) + "]. " +
                          "Multiple outputs cannot drive the same input slot.";
        GRAPH_LOG_ERROR(error);
        throw std::runtime_error(error);
    }

    // Connect all array elements from output to input
    // Check if the source output has multiple array elements
    size_t outputArraySize = fromNode->GetOutputCount(outputIdx);

    // If no outputs set yet, assume scalar (size 1)
    if (outputArraySize == 0) {
        outputArraySize = 1;
    }
    if (isVariadic && outputArraySize != 1) {
        throw std::runtime_error("Variadic graph-boundary input accepts one resource per slot");
    }

    // Connect each array element
    for (size_t arrayIdx = 0; arrayIdx < outputArraySize; arrayIdx++) {
        Resource* resource = fromNode->GetOutput(outputIdx, static_cast<uint32_t>(arrayIdx));
        if (!resource) {
            resource = CreateResourceForOutput(fromNode, outputIdx);
            fromNode->SetOutput(outputIdx, static_cast<uint32_t>(arrayIdx), resource);
        }

        // Register resource producer for dependency tracking
        dependencyTracker.RegisterResourceProducer(resource, fromNode, outputIdx);

        // Connect to input at same array index
        if (isVariadic) {
            VariadicSlotInfo slotInfo = *variadicTarget->GetVariadicSlotInfo(inputIdx);
            if (resource->GetType() != slotInfo.resourceType) {
                throw std::runtime_error("Variadic graph-boundary resource type does not match " +
                                         toNode->GetInstanceName());
            }
            slotInfo.resource = resource;
            slotInfo.sourceNode = from;
            slotInfo.sourceOutput = outputIdx;
            slotInfo.slotRole = variadicRole;
            variadicTarget->UpdateVariadicSlot(inputIdx, slotInfo);
        } else {
            toNode->SetInput(inputIdx, static_cast<uint32_t>(arrayIdx), resource);
        }
    }

    // Add dependency (once per connection, not per array element)
    toNode->AddDependency(fromNode);
    GRAPH_LOG_INFO("[RenderGraph::ConnectNodes] Added dependency: " + toNode->GetInstanceName() +
                  " depends on " + fromNode->GetInstanceName());

    // Add edge to topology
    GraphEdge edge;
    edge.source = fromNode;
    edge.sourceOutputIndex = outputIdx;
    edge.target = toNode;
    edge.targetInputIndex = inputIdx;
    edge.isVariadic = isVariadic;
    topology.AddEdge(edge);
    GRAPH_LOG_INFO("[RenderGraph::ConnectNodes] Added topology edge");

    // Mark as needing compilation
    isCompiled = false;
}

void RenderGraph::RemoveNode(NodeHandle handle) {
    NodeInstance* node = GetInstanceInternal(handle);
    if (!node) {
    return;
}


    // Remove from topology
    topology.RemoveNode(node);

    // Remove from name map
    nameToHandle.erase(node->GetInstanceName());

    // Remove from type map
    NodeTypeId typeId = node->GetTypeId();
    auto& typeInstances = instancesByType[typeId];
    typeInstances.erase(
        std::remove(typeInstances.begin(), typeInstances.end(), node),
        typeInstances.end()
    );

    // Remove from instances array
    // Note: This invalidates handles, so this is a destructive operation
    instances.erase(instances.begin() + handle.index);

    // Rebuild handle mappings
    nameToHandle.clear();
    for (size_t i = 0; i < instances.size(); ++i) {
        nameToHandle[instances[i]->GetInstanceName()] = CreateHandle(static_cast<uint32_t>(i));
    }

    isCompiled = false;
}

namespace {
void ValidateDeclaredPortPair(const ResourceDescriptor& source,
                              const ResourceDescriptor& target,
                              const std::string& description) {
    if (!source.visualRelaxationReason.empty() && !target.acceptsVisualRelaxation)
        throw std::runtime_error("Visual relaxation cannot feed deterministic input for " + description +
                                 ": " + source.visualRelaxationReason);
    // Older SubGraphType declarations used only the compile-time slot types and
    // did not initialize the runtime PortConfig descriptors. Keep those
    // declarations compatible; their expanded member edges are checked below.
    const bool sourceUndeclared = source.declaredType == std::type_index(typeid(void)) &&
                                  source.role == SlotRole::None;
    const bool targetUndeclared = target.declaredType == std::type_index(typeid(void)) &&
                                  target.role == SlotRole::None;
    if ((!sourceUndeclared && source.role != SlotRole::Output) ||
        (!targetUndeclared && (target.role == SlotRole::Output ||
                              target.role == SlotRole::None))) {
        throw std::runtime_error("Invalid slot roles for " + description);
    }
    if (source.type != target.type ||
        (!sourceUndeclared && !targetUndeclared &&
         source.declaredType != target.declaredType)) {
        throw std::runtime_error("Declared slot type mismatch for " + description);
    }
    if (source.lifetime == ResourceLifetime::Transient &&
        target.lifetime == ResourceLifetime::Persistent) {
        throw std::runtime_error("Transient module output cannot feed a persistent input for " +
                                 description);
    }
}

void ValidateDeclaredVariadicPortPair(const ResourceDescriptor& source,
                                      const NodeInstance& target,
                                      uint32_t targetSlot,
                                      SlotRole targetRole,
                                      const std::string& description) {
    const auto* variadic = dynamic_cast<const IVariadicNode*>(&target);
    const VariadicSlotInfo* slot = variadic ? variadic->GetVariadicSlotInfo(targetSlot) : nullptr;
    if (!slot) {
        throw std::runtime_error("Invalid bound sub-graph member input slot");
    }

    const bool sourceUndeclared = source.declaredType == std::type_index(typeid(void)) &&
                                  source.role == SlotRole::None;
    if ((!sourceUndeclared && source.role != SlotRole::Output) ||
        targetRole == SlotRole::Output || targetRole == SlotRole::None) {
        throw std::runtime_error("Invalid slot roles for " + description);
    }
    if (source.type != slot->resourceType) {
        throw std::runtime_error("Declared slot type mismatch for " + description);
    }
}
}

void RenderGraph::Connect(NodeHandle source, uint32_t sourceOutput,
                          const SubGraphHandle& target, uint32_t targetPort) {
    NodeInstance* sourceNode = GetInstanceInternal(source);
    if (!sourceNode || !target.state_ || target.state_->graph != this) {
        throw std::runtime_error("Invalid node or sub-graph input handle");
    }
    if (targetPort >= target.state_->inputSchema.size()) {
        throw std::runtime_error("Sub-graph input port index is out of range");
    }
    const ResourceDescriptor* sourceDesc =
        sourceNode->GetNodeType()->GetOutputDescriptor(sourceOutput);
    if (!sourceDesc) throw std::runtime_error("Invalid source output slot");
    const ResourceDescriptor& portDesc = target.state_->inputSchema[targetPort];
    ValidateDeclaredPortPair(*sourceDesc, portDesc, "node to group input");

    bool found = false;
    for (const SubGraphBinding& binding : target.state_->inputBindings) {
        if (binding.port != targetPort) continue;
        NodeInstance* member = GetInstanceInternal(binding.member);
        if (!member) throw std::runtime_error("Invalid bound sub-graph member node");
        if (binding.isVariadic) {
            ValidateDeclaredVariadicPortPair(*sourceDesc, *member, binding.memberSlot,
                                             binding.role, "node to group member input");
        } else {
            const ResourceDescriptor* memberDesc =
                member->GetNodeType()->GetInputDescriptor(binding.memberSlot);
            if (!memberDesc) throw std::runtime_error("Invalid bound sub-graph member input slot");
            ValidateDeclaredPortPair(*sourceDesc, *memberDesc, "node to group member input");
        }
        ConnectNodes(source, sourceOutput, binding.member, binding.memberSlot,
                     binding.isVariadic, binding.role);
        found = true;
    }
    for (const SubGraphBinding& output : target.state_->outputBindings) {
        if (!output.forwardsInput || output.inputPort != targetPort) continue;
        if (!sourceDesc->visualRelaxationReason.empty() &&
            target.state_->outputSchema[output.port].visualRelaxationReason.empty())
            throw std::runtime_error("Forwarding cannot erase a visual relaxation");
        found = true;
        target.state_->forwardedInputs[targetPort].push_back({source, sourceOutput});
        for (const SubGraphEndpoint& downstream : target.state_->forwardedTargets[targetPort]) {
            NodeInstance* downstreamNode = GetInstanceInternal(downstream.node);
            if (!downstreamNode) throw std::runtime_error("Invalid forwarded sub-graph target node");
            const ResourceDescriptor* downstreamDesc =
                downstreamNode->GetNodeType()->GetInputDescriptor(downstream.slot);
            if (!downstreamDesc) throw std::runtime_error("Invalid forwarded sub-graph target input slot");
            ValidateDeclaredPortPair(*sourceDesc, *downstreamDesc,
                                     "node to forwarded sub-graph target");
            ConnectNodes(source, sourceOutput, downstream.node, downstream.slot);
        }
    }
    if (!found && !portDesc.nullable) {
        throw std::runtime_error("Sub-graph input port " + std::to_string(targetPort) +
                                 " is not bound");
    }
}

void RenderGraph::Connect(const SubGraphHandle& source, uint32_t sourcePort,
                          NodeHandle target, uint32_t targetInput) {
    if (!source.state_ || source.state_->graph != this) {
        throw std::runtime_error("Invalid sub-graph source handle");
    }
    NodeInstance* targetNode = GetInstanceInternal(target);
    if (!targetNode || sourcePort >= source.state_->outputSchema.size()) {
        throw std::runtime_error("Invalid sub-graph output or target node handle");
    }
    const ResourceDescriptor& portDesc = source.state_->outputSchema[sourcePort];
    const ResourceDescriptor* targetDesc = targetNode->GetNodeType()->GetInputDescriptor(targetInput);
    if (!targetDesc) throw std::runtime_error("Invalid target input slot");
    ValidateDeclaredPortPair(portDesc, *targetDesc, "group output to node input");

    size_t count = 0;
    for (const SubGraphBinding& binding : source.state_->outputBindings) {
        if (binding.port != sourcePort) continue;
        ++count;
        if (binding.forwardsInput) {
            source.state_->forwardedTargets[binding.inputPort].push_back({target, targetInput});
            const auto incoming = source.state_->forwardedInputs.find(binding.inputPort);
            if (incoming != source.state_->forwardedInputs.end()) {
                for (const SubGraphEndpoint& endpoint : incoming->second) {
                    NodeInstance* member = GetInstanceInternal(endpoint.node);
                    if (!member) throw std::runtime_error("Invalid forwarded sub-graph source node");
                    const ResourceDescriptor* memberDesc =
                        member->GetNodeType()->GetOutputDescriptor(endpoint.slot);
                    if (!memberDesc)
                        throw std::runtime_error("Invalid forwarded sub-graph source output slot");
                    ValidateDeclaredPortPair(*memberDesc, *targetDesc,
                                             "forwarded group output to node input");
                    ConnectNodes(endpoint.node, endpoint.slot, target, targetInput);
                }
            }
            continue;
        }
        NodeInstance* member = GetInstanceInternal(binding.member);
        if (!member) throw std::runtime_error("Invalid bound sub-graph member node");
        const ResourceDescriptor* memberDesc =
            member->GetNodeType()->GetOutputDescriptor(binding.memberSlot);
        if (!memberDesc) throw std::runtime_error("Invalid bound sub-graph member output slot");
        ValidateDeclaredPortPair(*memberDesc, *targetDesc, "group member output to node input");
        ConnectNodes(binding.member, binding.memberSlot, target, targetInput);
    }
    if (count != 1) {
        throw std::runtime_error("Sub-graph output port must resolve to exactly one member");
    }
}

void RenderGraph::Connect(const SubGraphHandle& source, uint32_t sourcePort,
                          const SubGraphHandle& target, uint32_t targetPort) {
    if (!source.state_ || source.state_->graph != this ||
        !target.state_ || target.state_->graph != this ||
        sourcePort >= source.state_->outputSchema.size() ||
        targetPort >= target.state_->inputSchema.size()) {
        throw std::runtime_error("Invalid sub-graph boundary handle");
    }
    const ResourceDescriptor& sourceDesc = source.state_->outputSchema[sourcePort];
    const ResourceDescriptor& targetDesc = target.state_->inputSchema[targetPort];
    ValidateDeclaredPortPair(sourceDesc, targetDesc, "group output to group input");

    size_t sourceCount = 0;
    bool targetFound = false;
    for (const SubGraphBinding& sourceBinding : source.state_->outputBindings) {
        if (sourceBinding.port != sourcePort) continue;
        ++sourceCount;
        std::vector<SubGraphEndpoint> sourceEndpoints;
        if (sourceBinding.forwardsInput) {
            const auto incoming = source.state_->forwardedInputs.find(sourceBinding.inputPort);
            if (incoming == source.state_->forwardedInputs.end() || incoming->second.empty()) {
                throw std::runtime_error("Forwarded sub-graph output has no connected input");
            }
            sourceEndpoints = incoming->second;
        } else {
            sourceEndpoints.push_back({sourceBinding.member, sourceBinding.memberSlot});
        }

        for (const SubGraphEndpoint& endpoint : sourceEndpoints) {
            NodeInstance* sourceMember = GetInstanceInternal(endpoint.node);
            if (!sourceMember) throw std::runtime_error("Invalid bound sub-graph output node");
            const ResourceDescriptor* memberOutput =
                sourceMember->GetNodeType()->GetOutputDescriptor(endpoint.slot);
            if (!memberOutput) throw std::runtime_error("Invalid bound sub-graph output slot");

            for (const SubGraphBinding& targetBinding : target.state_->inputBindings) {
                if (targetBinding.port != targetPort) continue;
                targetFound = true;
                NodeInstance* targetMember = GetInstanceInternal(targetBinding.member);
                if (!targetMember) throw std::runtime_error("Invalid bound sub-graph input node");
                if (targetBinding.isVariadic) {
                    ValidateDeclaredVariadicPortPair(
                        *memberOutput, *targetMember, targetBinding.memberSlot,
                        targetBinding.role, "group member output to group member input");
                } else {
                    const ResourceDescriptor* memberInput =
                        targetMember->GetNodeType()->GetInputDescriptor(targetBinding.memberSlot);
                    if (!memberInput) throw std::runtime_error("Invalid bound sub-graph input slot");
                    ValidateDeclaredPortPair(*memberOutput, *memberInput,
                                             "group member output to group member input");
                }
                ConnectNodes(endpoint.node, endpoint.slot, targetBinding.member,
                             targetBinding.memberSlot, targetBinding.isVariadic,
                             targetBinding.role);
            }
            for (const SubGraphBinding& targetOutput : target.state_->outputBindings) {
                if (!targetOutput.forwardsInput || targetOutput.inputPort != targetPort) continue;
                if (!sourceDesc.visualRelaxationReason.empty() &&
                    target.state_->outputSchema[targetOutput.port].visualRelaxationReason.empty())
                    throw std::runtime_error("Forwarding cannot erase a visual relaxation");
                targetFound = true;
                target.state_->forwardedInputs[targetPort].push_back(endpoint);
                for (const SubGraphEndpoint& downstream : target.state_->forwardedTargets[targetPort]) {
                    NodeInstance* downstreamNode = GetInstanceInternal(downstream.node);
                    if (!downstreamNode)
                        throw std::runtime_error("Invalid forwarded sub-graph target node");
                    const ResourceDescriptor* downstreamDesc =
                        downstreamNode->GetNodeType()->GetInputDescriptor(downstream.slot);
                    if (!downstreamDesc)
                        throw std::runtime_error("Invalid forwarded sub-graph target input slot");
                    ValidateDeclaredPortPair(*memberOutput, *downstreamDesc,
                                             "group member output to forwarded target");
                    ConnectNodes(endpoint.node, endpoint.slot, downstream.node, downstream.slot);
                }
            }
        }
    }
    if (sourceCount != 1 || (!targetFound && !targetDesc.nullable)) {
        throw std::runtime_error("Sub-graph boundary must resolve to one output and a bound input");
    }
}


void RenderGraph::Clear() {
    renderPassFinalLayouts_.clear();
    // Save persistent caches BEFORE cleanup destroys resources
    if (mainCacher) {
        const std::filesystem::path cacheDir = Vixen::RuntimeCacheDirectory();
        GRAPH_LOG_INFO("[RenderGraph::Clear] Saving persistent caches to: " + cacheDir.string());

        auto saveFuture = mainCacher->SaveAllAsync(cacheDir);
        bool saveSuccess = saveFuture.get();

        if (saveSuccess) {
            GRAPH_LOG_INFO("[RenderGraph::Clear] Persistent caches saved successfully");
        } else {
            GRAPH_LOG_WARNING("[RenderGraph::Clear] Warning: Some caches failed to save");
        }
    }

    // Execute cleanup callbacks in dependency order BEFORE clearing instances
    ExecuteCleanup();

    instances.clear();
    resources.clear();  // Destroys all graph-owned resources (centralized cleanup)
    nameToHandle.clear();
    instancesByType.clear();
    executionOrder.clear();
    executionTaskPlan_ = {};
    topology.Clear();
    dependencyTracker.Clear();
    // usedDevices.clear();
    // usedDevices.push_back(primaryDevice);
    isCompiled = false;
}

void RenderGraph::HandleWindowClose() {
    // Defensive: validate mainLogger before any logging (guards against use-after-free)
    if (mainLogger && reinterpret_cast<uintptr_t>(mainLogger) > 0x10000) {
        GRAPH_LOG_INFO("[RenderGraph] Received WindowCloseEvent - initiating graceful cleanup");
    }

    // Wait for GPU to finish all work before cleanup
    for (const auto& inst : instances) {
        if (inst) {
            auto* device = inst->GetDevice();
            if (device && device->device != VK_NULL_HANDLE) {
                vkDeviceWaitIdle(device->device);
                break;  // Only need to wait once per unique device
            }
        }
    }

    // Save persistent caches BEFORE cleanup destroys resources (async for responsiveness)
    if (mainCacher) {
        const std::filesystem::path cacheDir = Vixen::RuntimeCacheDirectory();
        GRAPH_LOG_INFO("[RenderGraph] Saving persistent caches asynchronously to: " + cacheDir.string());

        auto saveFuture = mainCacher->SaveAllAsync(cacheDir);

        // Wait for async save to complete before cleanup
        bool saveSuccess = saveFuture.get();

        if (saveSuccess) {
            GRAPH_LOG_INFO("[RenderGraph] Persistent caches saved successfully");
        } else {
            GRAPH_LOG_WARNING("[RenderGraph] Warning: Some caches failed to save");
        }
    }

    // Execute cleanup (destroys all Vulkan resources)
    ExecuteCleanup();

    GRAPH_LOG_INFO("[RenderGraph] Cleanup complete");

    // Acknowledge shutdown to application
    if (messageBus) {
        messageBus->Publish(
            std::make_unique<EventBus::ShutdownAckEvent>(0, "RenderGraph")
        );
    }
}

void RenderGraph::ExecuteCleanup() {
    GRAPH_LOG_INFO("[RenderGraph::ExecuteCleanup] Executing cleanup callbacks...");

    InvalidateExecutionEpoch();

    // AR#16: from here the graph's resources are being destroyed. Mark the graph un-renderable so
    // RenderFrame() stops executing nodes (which would index freed per-image sync arrays and trip a
    // vector-out-of-range on shutdown). The render loop may run one more iteration after a
    // WindowCloseEvent triggers this cleanup.
    isCleanedUp = true;

    // Check if cleanup has already been executed
    if (cleanupStack.GetNodeCount() == 0) {
        // Standalone node fixtures and host integrations may submit one-shot work through
        // this graph without registering the node in cleanupStack.  They still populate
        // queueTimelines_ with command-buffer/pool release callbacks, so returning here
        // leaks those callbacks (and can leave native drivers holding child objects while
        // the test tears down the VkDevice).  The timeline owns the device handle; wait
        // for each unique device before releasing its deferred resources.
        std::unordered_set<VkDevice> devices;
        for (const auto& [queue, timeline] : queueTimelines_) {
            (void)queue;
            if (timeline.device != VK_NULL_HANDLE) devices.insert(timeline.device);
        }
        for (VkDevice device : devices) {
            vkDeviceWaitIdle(device);
        }
        ReleaseQueueTimelines();
        GRAPH_LOG_INFO("[RenderGraph::ExecuteCleanup] Released standalone queue timelines");
        return;
    }

    // Ensure devices are idle before running cleanup
    WaitForGraphDevicesIdle();
    ReleaseQueueTimelines();

    cleanupStack.ExecuteAll();
    GRAPH_LOG_INFO("[RenderGraph::ExecuteCleanup] Cleanup complete");
}

void RenderGraph::RegisterExternalCleanup(
    const std::string& dependencyNodeName,
    std::function<void()> cleanupCallback,
    const std::string& externalSystemName
) {
    // Find the dependency node's handle
    NodeInstance* depNode = GetInstanceByName(dependencyNodeName);
    if (!depNode) {
        GRAPH_LOG_ERROR("[RenderGraph::RegisterExternalCleanup] Dependency node '" +
                       dependencyNodeName + "' not found for external system '" +
                       externalSystemName + "'");
        return;
    }

    // Find index of dependency node
    uint32_t depIndex = UINT32_MAX;
    for (size_t i = 0; i < instances.size(); ++i) {
        if (instances[i].get() == depNode) {
            depIndex = static_cast<uint32_t>(i);
            break;
        }
    }

    if (depIndex == UINT32_MAX) {
        GRAPH_LOG_ERROR("[RenderGraph::RegisterExternalCleanup] Failed to find index for node '" +
                       dependencyNodeName + "'");
        return;
    }

    NodeHandle depHandle = CreateHandle(depIndex);

    // Generate unique handle for external cleanup node (audit V-N10: per-graph atomic counter,
    // not a process-global function-local static — see externalCleanupCounter_'s declaration).
    NodeHandle externalHandle;
    externalHandle.index = externalCleanupCounter_.fetch_add(1, std::memory_order_relaxed);

    // Register in cleanup stack with dependency
    cleanupStack.Register(
        externalHandle,
        "External:" + externalSystemName,
        std::move(cleanupCallback),
        {depHandle} // Depends on the graph node
    );

    GRAPH_LOG_INFO("[RenderGraph::RegisterExternalCleanup] Registered external cleanup '" +
                  externalSystemName + "' with dependency on '" + dependencyNodeName + "'");
}

void RenderGraph::SetDeviceBudgetManager(std::shared_ptr<DeviceBudgetManager> manager) {
    deviceBudgetManager_ = std::move(manager);

    // Propagate to MainCacher for cacher-level allocation tracking
    GetMainCacher().SetBudgetManager(deviceBudgetManager_.get());

    GRAPH_LOG_INFO("[RenderGraph] DeviceBudgetManager " +
        std::string(deviceBudgetManager_ ? "configured" : "cleared"));
}

VkImageUsageFlags RenderGraph::DeriveImageUsage(NodeInstance* producer,
                                               const std::vector<uint32_t>& outputs) const {
    using Port = std::pair<NodeInstance*, uint32_t>;
    std::set<Port> visited;
    std::vector<Port> pending;
    for (uint32_t output : outputs) pending.emplace_back(producer, output);
    VkImageUsageFlags usage = 0;
    while (!pending.empty()) {
        const auto port = pending.back();
        pending.pop_back();
        if (!visited.insert(port).second) continue;
        for (const auto& edge : topology.GetOutgoingEdges(port.first)) {
            if (edge.sourceOutputIndex != port.second) continue;
            if (edge.isVariadic) {
                const auto* variadic = dynamic_cast<const IVariadicNode*>(edge.target);
                const auto* slot = variadic ? variadic->GetVariadicSlotInfo(edge.targetInputIndex) : nullptr;
                if (!slot) throw std::runtime_error("Image consumer has no variadic slot metadata");
                usage |= ImageUsageForDescriptor(slot->descriptorType);
            } else if (const auto* desc = edge.target->GetNodeType()->GetInputDescriptor(edge.targetInputIndex)) {
                usage |= desc->imageUsage | ImageUsageForAccess(desc->accessKind);
            }
            for (uint32_t output : edge.target->GetForwardedImageOutputs(edge.targetInputIndex, edge.isVariadic)) {
                pending.emplace_back(edge.target, output);
            }
        }
    }
    return usage;
}

void RenderGraph::RegisterRenderPassFinalLayout(VkRenderPass pass, VkImageLayout layout) {
    renderPassFinalLayouts_[pass] = layout;
}

VkImageLayout RenderGraph::GetRenderPassFinalLayout(VkRenderPass pass) const {
    auto it = renderPassFinalLayouts_.find(pass);
    if (it == renderPassFinalLayouts_.end()) {
        throw std::runtime_error("Render pass has no graph-owned final layout");
    }
    return it->second;
}

void RenderGraph::Compile() {
    GRAPH_LOG_INFO("[RenderGraph::Compile] Starting compilation...");
    BeginExecutionEpoch();

    // Pre-allocate EventBus based on graph complexity (Sprint 5.5)
    PreAllocateEventBus();

    // Validation
    GRAPH_LOG_INFO("[RenderGraph::Compile] Phase: Validation...");
    std::string errorMessage;
    if (!Validate(errorMessage)) {
        GRAPH_LOG_ERROR("[RenderGraph::Compile] VALIDATION FAILED: " + errorMessage);
        throw std::runtime_error("Graph validation failed: " + errorMessage);
    }

    // Hook: PreTopologyBuild
    lifecycleHooks.ExecuteGraphHooks(GraphLifecyclePhase::PreTopologyBuild, this);

    // Phase 1: Propagate device affinity
    // PropagateDeviceAffinity();  // Removed - single device system

    // Phase 2: Analyze dependencies and build execution order
    GRAPH_LOG_INFO("[RenderGraph::Compile] Phase: AnalyzeDependencies...");
    AnalyzeDependencies();

    // Hook: PostTopologyBuild
    lifecycleHooks.ExecuteGraphHooks(GraphLifecyclePhase::PostTopologyBuild, this);

    // Hook: PreExecutionOrder
    lifecycleHooks.ExecuteGraphHooks(GraphLifecyclePhase::PreExecutionOrder, this);

    // Phase 3: Allocate resources
    GRAPH_LOG_INFO("[RenderGraph::Compile] Phase: AllocateResources...");
    AllocateResources();

    // Hook: PostExecutionOrder (after resource allocation, before compilation)
    lifecycleHooks.ExecuteGraphHooks(GraphLifecyclePhase::PostExecutionOrder, this);

    // Hook: PreCompilation
    lifecycleHooks.ExecuteGraphHooks(GraphLifecyclePhase::PreCompilation, this);

    // Phase 4: Generate pipelines
    GRAPH_LOG_INFO("[RenderGraph::Compile] Phase: GeneratePipelines...");
    GeneratePipelines();

    // Phase 5: Build final execution order
    GRAPH_LOG_INFO("[RenderGraph::Compile] Phase: BuildExecutionOrder...");
    BuildExecutionOrder();

    // Hook: PostCompilation
    lifecycleHooks.ExecuteGraphHooks(GraphLifecyclePhase::PostCompilation, this);

    // Phase 6: Pre-allocate resources based on node requirements (Sprint 5.5)
    GRAPH_LOG_INFO("[RenderGraph::Compile] Phase: PreAllocateResources...");
    PreAllocateResources();

    // Sprint 6.4: Build resource access tracker for parallel execution
    GRAPH_LOG_INFO("[RenderGraph::Compile] Phase: BuildResourceAccessTracker...");
    resourceAccessTracker_.BuildFromTopology(topology);
    GRAPH_LOG_INFO("[RenderGraph::Compile] ResourceAccessTracker built: " +
        std::to_string(resourceAccessTracker_.GetResourceCount()) + " resources, " +
        std::to_string(resourceAccessTracker_.GetNodeCount()) + " nodes tracked");

    // Auto-sync: bake the frame sync schedule from the access model (P2/P5a M2).
    // Locate the swapchain node's SWAPCHAIN_PUBLIC Resource* so the scheduler can
    // flag it as an image resource (enables baked image-barrier replay).
    // Headless / test graphs that have no SwapChainNode get nullptr → buffer-only barriers.
    const Resource* swapchainResource = nullptr;
    for (NodeInstance* node : executionOrder) {
        NodeType* nodeType = node ? node->GetNodeType() : nullptr;
        if (nodeType && nodeType->GetTypeName() == "SwapChain") {
            swapchainResource = node->GetOutput(1 /*SWAPCHAIN_PUBLIC*/, 0);
            break;
        }
    }
    if (!frameSyncScheduler_.Build(executionOrder, resourceAccessTracker_, swapchainResource))
        throw std::runtime_error("RenderGraph::Compile: frame sync schedule refused: " +
                                 frameSyncScheduler_.GetFailure());

    // The CPU task projection must consume this compile's GPU dependencies.
    BuildExecutionTaskPlan();

    // Lock-free phase 1 (design §2.5): assign each node its stable submit-channel ordinal (its
    // executionOrder position) and size the channel to the node count. A frame-path submit then
    // publishes into its own slot with no lock; the owner drains in this ordinal order. Nodes not in
    // executionOrder keep SIZE_MAX and submit directly (never publish).
    for (std::size_t i = 0; i < executionOrder.size(); ++i) {
        if (executionOrder[i]) executionOrder[i]->SetSubmitOrdinal(i);
    }
    submitChannel_.Configure(executionOrder.size());

    std::ostringstream fingerprint;
    fingerprint << std::hex << std::setfill('0') << std::setw(16)
                << HashExecutionNodeNames(executionOrder);
    GRAPH_LOG_INFO("[BootScheduleFingerprint] fp=" + fingerprint.str() +
                   " nodes=" + std::to_string(executionOrder.size()) +
                   " edges=" + std::to_string(topology.GetEdgeCount()));
    const auto findExecutionIndex = [this](const char* name) {
        const auto it = std::find_if(executionOrder.begin(), executionOrder.end(),
            [name](const NodeInstance* node) { return node->GetInstanceName() == name; });
        return it == executionOrder.end() ? -1 : static_cast<int>(it - executionOrder.begin());
    };
    GRAPH_LOG_INFO("[BootSchedulePrecedence] test_dispatch=" + std::to_string(findExecutionIndex("test_dispatch")) +
                   " shadow_visibility_wave=" + std::to_string(findExecutionIndex("shadow_visibility_wave")));
    // E3-T1 probe (temporary, log-only): frame-sync payload of the two timestamped compute
    // passes. Absence is reported as -1, never coerced to 0 — an absent group must fail the
    // boot's integrity check rather than masquerade as an empty payload.
    {
        struct ProbePayload { int gid = -1, wait = -1, sig = -1, bar = -1; };
        const auto probeGroup = [this](const char* name) {
            ProbePayload p;
            const auto it = std::find_if(executionOrder.begin(), executionOrder.end(),
                [name](const NodeInstance* node) { return node->GetInstanceName() == name; });
            if (it == executionOrder.end()) return p;
            const SubmitGroup* g = FindGroupForNode(GetFrameSyncSchedule(), *it);
            if (!g) return p;
            p.gid  = static_cast<int>(g->groupId);
            p.wait = static_cast<int>(g->waitEdges.size());
            p.sig  = static_cast<int>(g->signalEdges.size());
            p.bar  = static_cast<int>(g->entryBarriers.size());
            return p;
        };
        const auto fmt = [](const ProbePayload& p) {
            return "gid:" + std::to_string(p.gid) + ",wait:" + std::to_string(p.wait) +
                   ",sig:" + std::to_string(p.sig) + ",bar:" + std::to_string(p.bar);
        };
        const ProbePayload march = probeGroup("test_dispatch");
        const ProbePayload wave  = probeGroup("shadow_visibility_wave");
        const int marchEff = march.bar + (march.sig > 0 ? 1 : 0);
        const int waveEff  =             (wave.sig  > 0 ? 1 : 0);
        GRAPH_LOG_INFO("[BootFrameSyncProbe] march=" + fmt(march) + " wave=" + fmt(wave) +
                       " eff=" + std::to_string(marchEff) + ":" + std::to_string(waveEff));
    }
    GRAPH_LOG_INFO("[RenderGraph::Compile] FrameSyncSchedule built: " +
        std::to_string(GetFrameSyncSchedule().groups.size()) + " groups, " +
        std::to_string(GetFrameSyncSchedule().edges.size()) + " edges");

    GRAPH_LOG_INFO("[RenderGraph::Compile] Compilation complete!");
    isCompiled = true;
}


void RenderGraph::NotifyDeviceLost(const std::string& site) {
    // KI-004: a lost device invalidates every remaining node execution in this frame — abort the frame
    // via the central abort (same mechanism as the out-of-date acquire path) so no node downstream of
    // the detection site records/submits against objects RecoverFromDeviceLoss is about to tear down.
    // Latching only deviceLost_ was not enough: the Execute loop checks frameAborted_ between nodes,
    // but deviceLost_ only at frame END, so a downstream ComputeDispatch still submitted on the
    // condemned frame and raced the recovery teardown (loader-level invalid-commandBuffer abort).
    // Set before the idempotency return: a repeat mid-frame detection must keep the abort armed.
    AbortCurrentFrame();
    // AR#1 Phase 3, Increment 1. Idempotent latch: the first detection wins so we report a single,
    // coherent device-loss origin even though several GPU calls (submit/present/wait) may all fail in
    // the same frame. The device + every child object is invalid from here; RenderFrame() short-circuits
    // to VK_ERROR_DEVICE_LOST until recovery (Increment 2) rebuilds on a fresh device and clears the flag.
    if (deviceLost_) {
        GRAPH_LOG_WARNING("[RenderGraph::NotifyDeviceLost] (already latched) further device-lost at: " + site);
        return;
    }
    deviceLost_ = true;
    GRAPH_LOG_ERROR("[RenderGraph::NotifyDeviceLost] VK_ERROR_DEVICE_LOST detected at: " + site +
                    " — the GPU device and all its resources are now invalid; rendering halts until recovery.");
}

GpuFaultKind RenderGraph::ReportGpuFault(const std::string& site, VkResult result, bool fromBoundedWait) {
    const GpuFaultKind kind = ClassifyGpuResult(result, fromBoundedWait);
    if (kind == GpuFaultKind::None) return kind;
    ++gpuFaultCounts_[static_cast<size_t>(kind)];
    switch (kind) {
        case GpuFaultKind::DeviceLost:
            if (!lossIsInjected_) genuineDeviceLoss_ = true;
            NotifyDeviceLost(site);
            break;
        case GpuFaultKind::WatchdogTimeout:
            if (!lossIsInjected_) genuineDeviceLoss_ = true;
            // A bounded wait that expires means the GPU stopped making progress: same remedy as loss.
            NotifyDeviceLost(site + " (watchdog: wait exceeded " +
                             std::to_string(GpuWaitBoundNs() / 1'000'000ull) + " ms)");
            break;
        default:
            AbortCurrentFrame();
            if (frameFault_ == VK_SUCCESS) frameFault_ = result;
            GRAPH_LOG_ERROR("[RenderGraph::ReportGpuFault] " + std::string(GpuFaultKindName(kind)) +
                            " (VkResult " + std::to_string(result) + ") at: " + site);
            break;
    }
    return kind;
}

bool RenderGraph::RecoverFromDeviceLoss() {
    if (!deviceLost_) {
        return true;  // nothing to recover
    }
    if (deviceLostUnrecoverable_) {
        return false;  // already determined the device is gone for good — don't spin
    }

    // Recovery-storm guard: a workload that re-loses the device right after every recovery would
    // otherwise loop forever. Fail cleanly after kMaxConsecutiveRecoveries back-to-back losses.
    if (lastRecoveryFrame_ != 0 && (globalFrameIndex + 1) - lastRecoveryFrame_ <= kRecoveryStormWindowFrames) {
        ++consecutiveRecoveries_;
    } else {
        consecutiveRecoveries_ = 1;
    }
    if (consecutiveRecoveries_ > kMaxConsecutiveRecoveries) {
        deviceLostUnrecoverable_ = true;
        GRAPH_LOG_ERROR("[RenderGraph::RecoverFromDeviceLoss] Device lost " + std::to_string(consecutiveRecoveries_) +
                        " times within " + std::to_string(kRecoveryStormWindowFrames) +
                        " frames each — giving up (recovery storm)");
        return false;
    }

    if (!InProcessRecoveryIsSafe(genuineDeviceLoss_, GraphHasTranslatedDevice())) {
        deviceLostUnrecoverable_ = true;
        GRAPH_LOG_ERROR("[RenderGraph::RecoverFromDeviceLoss] genuine device loss on a translated (Dozen) device: "
                        "in-process recreation is unsafe — failing cleanly so the process can be restarted "
                        "(VIXEN_RECOVER_TRANSLATED_DEVICE=1 overrides)");
        return false;
    }

    GRAPH_LOG_INFO("[RenderGraph::RecoverFromDeviceLoss] ===== DEVICE-LOSS RECOVERY: rebuilding the graph on a fresh device =====");
    InvalidateExecutionEpoch();

    // Announce the reset (Reason::DriverReset, with the OLD/lost device handle) for observability and any
    // subscriber not torn down by the graph. The authoritative device-cache clear also happens in
    // DeviceNode::CleanupImpl during teardown below (idempotent), so this is not load-bearing for caches.
    if (messageBus) {
        void* oldDeviceHandle = nullptr;
        for (const auto& inst : instances) {
            if (inst && inst->GetNodeType() && inst->GetNodeType()->GetTypeName() == "Device") {
                oldDeviceHandle = inst->GetDevice();
                break;
            }
        }
        messageBus->Publish(std::make_unique<EventBus::DeviceInvalidationEvent>(
            0, oldDeviceHandle, EventBus::DeviceInvalidationEvent::Reason::DriverReset,
            "device-loss recovery (VK_ERROR_DEVICE_LOST)"));
        messageBus->ProcessMessages();
    }

    try {
        // Drain in-flight work before destroying resources, bounded by the watchdog: each VulkanDevice has a
        // single queue, so a bounded queue drain is a complete device drain. On a truly-lost device the
        // drain returns DEVICE_LOST immediately; a wait that outlives the bound means the GPU is wedged
        // and tearing resources down would destroy objects it is still using, so fail cleanly instead.
        if (!DrainGraphDevicesBounded()) {
            deviceLostUnrecoverable_ = true;
            GRAPH_LOG_ERROR("[RenderGraph::RecoverFromDeviceLoss] GPU did not drain within the watchdog bound — the device is unrecoverable");
            return false;
        }
        // The queues are drained or lost: release the owner's pending one-shots and its timelines
        // before the devices they belong to are destroyed.
        ReleaseQueueTimelines();

        // --- Pass 1: TEARDOWN in REVERSE execution order (children before the device) ---
        // reason = DeviceLost: every node releases its device-child resources (same as Recompile, which
        // all nodes already do); WindowNode keeps the window+surface; DeviceNode (last) destroys the old
        // VkDevice and clears device caches.
        for (auto it = executionOrder.rbegin(); it != executionOrder.rend(); ++it) {
            NodeInstance* node = *it;
            if (!node) continue;
            GRAPH_LOG_INFO("[RenderGraph::RecoverFromDeviceLoss] Teardown: " + node->GetInstanceName());
            node->Cleanup(CleanupReason::DeviceLost);
        }

        BeginExecutionEpoch();

        // --- Pass 2: REBUILD in FORWARD execution order (device first, then its dependents) ---
        // DeviceNode::CompileImpl creates the new VulkanDevice and publishes it on VULKAN_DEVICE_OUT;
        // each downstream node re-reads the new VulkanDevice* via ctx.In on Setup/Compile and recreates
        // its resources. Mirrors the per-node bookkeeping in RecompileDirtyNodes.
        for (NodeInstance* node : executionOrder) {
            if (!node) continue;
            GRAPH_LOG_INFO("[RenderGraph::RecoverFromDeviceLoss] Rebuild: " + node->GetInstanceName());
            node->Setup();
            node->ResetInputsUsedInCompile();
            node->Compile();
            node->ClearNeedsRecompile();
            node->ResetCleanupFlag();                     // allow a future teardown to run again
            cleanupStack.ResetExecuted(node->GetHandle());
            // DeviceNode reports a failed adapter enumeration / vkCreateDevice by logging and returning,
            // which would hand every downstream node a VulkanDevice with a null VkDevice and crash in
            // the driver. Stop the rebuild here and fail cleanly instead.
            if (!node->ProducesUsableDevice()) {
                InvalidateExecutionEpoch();
                deviceLostUnrecoverable_ = true;
                GRAPH_LOG_ERROR("[RenderGraph::RecoverFromDeviceLoss] Device recreation produced no VkDevice — the device is unrecoverable");
                return false;
            }
        }
    } catch (const std::exception& e) {
        InvalidateExecutionEpoch();
        deviceLostUnrecoverable_ = true;
        GRAPH_LOG_ERROR(std::string("[RenderGraph::RecoverFromDeviceLoss] Rebuild failed — the device is unrecoverable: ") + e.what());
        return false;
    } catch (...) {
        InvalidateExecutionEpoch();
        deviceLostUnrecoverable_ = true;
        GRAPH_LOG_ERROR("[RenderGraph::RecoverFromDeviceLoss] Rebuild failed with a non-std exception — the device is unrecoverable");
        return false;
    }

    // Rebuilt successfully. Clear the latch and any stale dirty work (everything was just rebuilt).
    deviceLost_ = false;
    genuineDeviceLoss_ = false;
    lossIsInjected_ = false;
    lastRecoveryFrame_ = globalFrameIndex + 1;  // +1 so 0 stays "never recovered"
    dirtyNodes.clear();
    GRAPH_LOG_INFO("[RenderGraph::RecoverFromDeviceLoss] ===== RECOVERY COMPLETE: rendering resumes on the new device =====");
    return true;
}

void RenderGraph::BeginExecutionEpoch() {
    executionStopSource_.request_stop();
    executionStopSource_ = std::stop_source{};
    const uint64_t epoch = executionEpoch_.fetch_add(1, std::memory_order_release) + 1;
    if (framePipeline_) framePipeline_->BeginEpoch(epoch);
}

void RenderGraph::InvalidateExecutionEpoch() {
    if (executionStopSource_.request_stop()) {
        const uint64_t epoch = executionEpoch_.fetch_add(1, std::memory_order_release) + 1;
        if (framePipeline_) framePipeline_->BeginEpoch(epoch);
    }
}

void RenderGraph::AbortCurrentFrame() {
    frameAborted_ = true;
    InvalidateExecutionEpoch();
}

bool RenderGraph::UseLoweredGraph() const {
    const char* value = std::getenv("VIXEN_GRAPH_LOWERED");
    if (!value) return false;
    return std::strcmp(value, "1") == 0 || std::strcmp(value, "true") == 0 ||
           std::strcmp(value, "TRUE") == 0 || std::strcmp(value, "on") == 0 ||
           std::strcmp(value, "ON") == 0;
}

int RenderGraph::GraphWorkerCount() const {
    const char* value = std::getenv("VIXEN_GRAPH_WORKERS");
    if (value && *value) {
        char* end = nullptr;
        const long parsed = std::strtol(value, &end, 10);
        if (end != value && *end == '\0' && parsed > 0) {
            return static_cast<int>(std::min<long>(
                parsed, static_cast<long>(std::numeric_limits<int>::max())));
        }
    }
    return static_cast<int>(std::max(1u, std::thread::hardware_concurrency()));
}

VkResult RenderGraph::SubmitNodeWork(NodeInstance* producer, SubmitRecord&& record) {
    VulkanDevice* const device = producer ? producer->GetDevice() : nullptr;
    if (!device) {
        GRAPH_LOG_ERROR("[RenderGraph::SubmitNodeWork] node '" +
                        (producer ? producer->GetInstanceName() : std::string("<null>")) +
                        "' submits without a device (it must SetDevice at compile)");
        if (record.onRetired) record.onRetired();  // nothing was submitted
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    record.device = device;
    // Lowered executor: publish into the producer's own slot; the owner drain issues it after the
    // wave barrier. Sequential executor: the producer runs on the graph thread, which is the owner.
    if (submitChannelDraining_ && submitChannel_.IsConfigured() &&
        producer->GetSubmitOrdinal() < submitChannel_.Size()) {
        submitChannel_.Publish(producer->GetSubmitOrdinal(), std::move(record));
        return VK_SUCCESS;
    }
    return IssueRecord(record);
}

VkResult RenderGraph::SubmitOneShot(NodeInstance* producer, VkCommandPool pool, VkCommandBuffer cmd,
                                    std::function<void()> release) {
    VulkanDevice* const device = producer ? producer->GetDevice() : nullptr;
    SubmitRecord record;
    VkCommandBufferSubmitInfo command{VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO};
    command.commandBuffer = cmd;
    record.commandBuffers.push_back(command);
    const VkDevice vkDevice = device ? device->device : VK_NULL_HANDLE;
    record.onRetired = [vkDevice, pool, cmd, release = std::move(release)] {
        if (vkDevice != VK_NULL_HANDLE && pool != VK_NULL_HANDLE && cmd != VK_NULL_HANDLE)
            vkFreeCommandBuffers(vkDevice, pool, 1, &cmd);
        if (release) release();
    };
    return SubmitNodeWork(producer, std::move(record));
}

VkResult RenderGraph::ReleaseAfterIssued(NodeInstance* producer, std::function<void()> release) {
    SubmitRecord marker;
    marker.onRetired = std::move(release);
    return SubmitNodeWork(producer, std::move(marker));
}

QueueUse RenderGraph::LastSubmittedUse(VkQueue queue) const {
    const auto where = queueTimelines_.find(queue);
    if (where == queueTimelines_.end()) return {};
    return {where->second.semaphore, where->second.lastSignaled};
}

void RenderGraph::SchedulePreparation() {
    // Use the earliest native owner deadline. Leave installed filler callbacks
    // their entire interval. A missed deadline always starts immediately.
    auto deadline = QueueTimeline::Clock::time_point::max();
    for (auto& [queue, stream] : queueTimelines_) {
        if (!stream.native || !stream.predecessor) continue;
        deadline = std::min(deadline, stream.frames.StartTime());
    }
    if (deadline == QueueTimeline::Clock::time_point::max()) return;
    if (!idleWindowFiller_ && deadline > QueueTimeline::Clock::now()) {
        VIXEN_FRAME_TRACE_SCOPE("app", "schedule-step");
        WaitUntil(deadline);
    }
    const auto start = QueueTimeline::Clock::now();
    for (auto& [queue, stream] : queueTimelines_)
        if (stream.native && stream.predecessor) stream.frames.started = start;
}

VkResult RenderGraph::OpenFrameGate() {
    if (framePhase_ == FramePhase::Failed)
        return deviceLost_ ? VK_ERROR_DEVICE_LOST : frameFault_;
    if (framePhase_ != FramePhase::Preparing) return VK_SUCCESS;

    VIXEN_FRAME_TRACE_SCOPE("queue", "frame-gate");
    QueueTimeline::Clock::time_point deadline{};
    for (auto& [queue, stream] : queueTimelines_) {
        // Only the owner has a predecessor. Its last signal covers sibling work too.
        if (!stream.predecessor) continue;
        if (const auto result = stream.WaitForFrame(); result != VK_SUCCESS) {
            framePhase_ = FramePhase::Failed;
            ReportGpuFault("RenderGraph::OpenFrameGate", result, true);
            return result;
        }
        deadline = std::max(deadline, stream.paceDeadline);
    }
    // Spend the same window on both obligations. An overrun buys no catch-up frames.
    if (deadline > QueueTimeline::Clock::now()) {
        PhaseTiming::ScopedWait paceTimer("frame-pace");
        PaceFrameUntil(deadline);
    }
    framePhase_ = FramePhase::Issuing;
    return VK_SUCCESS;
}

VkResult RenderGraph::IssueRecord(SubmitRecord& rec) {
    // An upload or another early producer can precede the input node. It must cross
    // the same gate. No producer gets permission to queue frame N+1 behind N.
    if (const auto gate = OpenFrameGate(); gate != VK_SUCCESS) {
        if (rec.completion) rec.completion->PublishFailed(gate);
        if (rec.onRetired) rec.onRetired();
        return gate;
    }
    VulkanDevice* const device = rec.device;
    if (!device) {
        if (rec.completion) rec.completion->PublishFailed(VK_ERROR_INITIALIZATION_FAILED);
        if (rec.onRetired) {
            auto retire = std::move(rec.onRetired);
            retire();
        }
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    QueueTimeline& timeline = queueTimelines_[device->queue];
    timeline.frameIndex = frameWaitLedgers_[activeWaitLedgerIndex_].frameIndex;
    timeline.frameLedger = &frameWaitLedgers_[activeWaitLedgerIndex_];
    timeline.idleWindowFiller = &idleWindowFiller_;
    if (timeline.semaphore == VK_NULL_HANDLE) {
        VkSemaphoreTypeCreateInfo typeInfo{VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO};
        typeInfo.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
        VkSemaphoreCreateInfo info{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
        info.pNext = &typeInfo;
        const VkResult created = vkCreateSemaphore(device->device, &info, nullptr, &timeline.semaphore);
        if (created != VK_SUCCESS) {
            timeline.semaphore = VK_NULL_HANDLE;
            if (rec.completion) rec.completion->PublishFailed(created);
            if (rec.onRetired) rec.onRetired();
            ReportGpuFault("RenderGraph::IssueRecord vkCreateSemaphore (queue timeline)", created);
            return created;
        }
        timeline.device = device->device;
        timeline.native = GpuDeviceClassIsNative(GpuDeviceClassName(*device));
    }

    VkResult result = VK_SUCCESS;
    {
        if (rec.present) {
            VkPresentInfoKHR presentInfo{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
            VkSwapchainPresentFenceInfoEXT presentFenceInfo{};
            if (rec.presentFence != VK_NULL_HANDLE) {
                presentFenceInfo.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_PRESENT_FENCE_INFO_EXT;
                presentFenceInfo.swapchainCount = 1;
                presentFenceInfo.pFences = &rec.presentFence;
                presentInfo.pNext = &presentFenceInfo;
            }
            presentInfo.waitSemaphoreCount = rec.presentWait != VK_NULL_HANDLE ? 1u : 0u;
            presentInfo.pWaitSemaphores = rec.presentWait != VK_NULL_HANDLE ? &rec.presentWait : nullptr;
            presentInfo.swapchainCount = 1;
            presentInfo.pSwapchains = &rec.swapchain;
            presentInfo.pImageIndices = &rec.imageIndex;
#if UNDERSET_NATIVE_BENCHMARK
            const auto started = std::chrono::steady_clock::now();
#endif
            if (rec.presentFn) {
                VIXEN_FRAME_TRACE_SCOPE("present", "vkQueuePresentKHR");
                result = rec.presentFn(device->queue, &presentInfo);
            } else {
                result = VK_ERROR_INITIALIZATION_FAILED;
            }
#if UNDERSET_NATIVE_BENCHMARK
            if (VIXEN_DIAGNOSTIC_ENV("VIXEN_GPUYIELD_TRACE")) {
                const auto completed = std::chrono::steady_clock::now();
                std::fprintf(stderr, "[GPUYIELD_HOST] operation=present-owner start_ns=%lld end_ns=%lld result=%d\n",
                    static_cast<long long>(std::chrono::duration_cast<std::chrono::nanoseconds>(started.time_since_epoch()).count()),
                    static_cast<long long>(std::chrono::duration_cast<std::chrono::nanoseconds>(completed.time_since_epoch()).count()),
                    static_cast<int>(result));
            }
#endif
        } else {
            const PFN_vkQueueSubmit2 submit2 = device->fpQueueSubmit2;
            const VkQueue queue = device->queue;
            std::optional<SubmitRecord::Sibling> sibling;
            const VkQueue other = device->ComputeSibling();
            if (submit2 && rec.independentInterior && other && other != queue) {
                auto& lane = queueTimelines_[other];
                if (!lane.semaphore) {
                    VkSemaphoreTypeCreateInfo type{VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO};
                    type.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
                    VkSemaphoreCreateInfo info{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
                    info.pNext = &type;
                    const auto status = vkCreateSemaphore(device->device, &info, nullptr, &lane.semaphore);
                    if (status != VK_SUCCESS) {
                        lane.semaphore = VK_NULL_HANDLE;
                        if (status == VK_ERROR_DEVICE_LOST) {
                            ReportGpuFault("RenderGraph::IssueRecord sibling timeline", status);
                            return status;
                        }
                    }
                }
                if (lane.semaphore) {
                    lane.device = device->device;
                    lane.frameIndex = timeline.frameIndex;
                    lane.frameLedger = timeline.frameLedger;
                    lane.idleWindowFiller = timeline.idleWindowFiller;
                    sibling.emplace(SubmitRecord::Sibling{
                        [submit2, other](const VkSubmitInfo2& info, VkFence fence) {
                            return submit2(other, 1, &info, fence);
                        }, lane});
                }
            }
            // A queue timeline signal covers all earlier submissions. Cross
            // the boundary on the device even when the host already observed
            // completion. This also orders persistent history and readbacks.
            if (timeline.predecessor) {
                VkSemaphoreSubmitInfo wait{VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO};
                wait.semaphore = timeline.semaphore;
                wait.value = timeline.predecessor;
                wait.stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
                rec.waits.push_back(wait);
            }
            const bool inFrame = framePhase_ == FramePhase::Issuing;
            if (inFrame && !timeline.frameIssued) {
                timeline.frameIssued = true;
                if (timeline.native) timeline.frames.issued = QueueTimeline::Clock::now();
                if (framePacingEnabled_ && timeline.native)
                    timeline.paceDeadline = QueueTimeline::Clock::now() +
                        std::chrono::nanoseconds(capacityTracker_.GetConfig().gpuTimeBudgetNs);
            }
            result = submit2
                ? rec.Submit([submit2, queue](const VkSubmitInfo2& info, VkFence fence) {
                      return submit2(queue, 1, &info, fence);
                  }, timeline, sibling ? &*sibling : nullptr,
                  inFrame && timeline.native ? SubmitRecord::Pacing::NativeFrame
                                             : SubmitRecord::Pacing::Capped)
                : VK_ERROR_INITIALIZATION_FAILED;
        }
    }
    if (result == VK_SUCCESS && !rec.present && framePhase_ == FramePhase::Issuing)
        timeline.predecessor = 0;
    if (rec.completion) {
        if (result == VK_SUCCESS && !rec.present) rec.completion->PublishSubmitted(timeline.lastSignaled);
        else if (result != VK_SUCCESS) rec.completion->PublishFailed(result);
    }
    if (rec.completion) {
        auto completion = rec.completion;
        auto retire = std::move(rec.onRetired);
        auto wrapped = [completion, retire = std::move(retire)]() mutable {
            if (retire) retire();
            completion->PublishRetired();
        };
        if (result == VK_SUCCESS && !rec.present) {
            timeline.Defer(timeline.lastSignaled, std::move(wrapped));
        } else {
            wrapped();
        }
        rec.onRetired = nullptr;
    } else if (rec.onRetired) {
        auto retire = std::move(rec.onRetired);
        if (result == VK_SUCCESS && !rec.present) timeline.Defer(timeline.lastSignaled, std::move(retire));
        else retire();
        rec.onRetired = nullptr;
    }
    return result;
}

void RenderGraph::DrainOffGraphSubmits() {
    if (offGraphSubmits_.empty()) return;
    std::vector<SubmitRecord> pending;
    pending.swap(offGraphSubmits_);
    for (SubmitRecord& record : pending) {
        const VkResult result = IssueRecord(record);
        if (result == VK_SUCCESS) continue;
        if (record.completion) record.completion->PublishFailed(result);
        ReportGpuFault("RenderGraph::DrainOffGraphSubmits", result);
    }
}

GpuWaitResult RenderGraph::WaitIssuedWork(VulkanDevice* device, uint64_t boundNs) {
    if (!device || submitChannelDraining_) return {};
    const auto found = queueTimelines_.find(device->queue);
    if (found == queueTimelines_.end() || found->second.semaphore == VK_NULL_HANDLE) return {};
    QueueTimeline& timeline = found->second;
    if (const VkResult polled = timeline.Poll(); polled != VK_SUCCESS) return MakeWaitResult(polled);
    if (timeline.completed >= timeline.lastSignaled) return {};
    const GpuWaitResult waited = BoundedWaitSemaphore(
        timeline.device, timeline.semaphore, timeline.lastSignaled, boundNs);
    if (waited.Ok()) (void)timeline.Poll();
    return waited;
}

GpuWaitResult RenderGraph::FlushSubmittedWork(VulkanDevice* device, uint64_t boundNs) {
    // A producer may publish a one-shot readback after the terminal Render() call. The normal
    // frame prologue processes these messages and drains them before the next frame; shutdown has
    // no next frame, so perform the same owner phases explicitly before waiting and retiring.
    ProcessEvents();
    DrainOffGraphSubmits();
    const GpuWaitResult waited = WaitIssuedWork(device, boundNs);
    RetireCompletedSubmissions();
    return waited;
}

void RenderGraph::RetireCompletedSubmissions() {
    for (auto& [queue, timeline] : queueTimelines_) {
        (void)queue;
        if (timeline.Poll() != VK_SUCCESS) continue;  // a lost device is released at teardown
        for (auto& release : timeline.TakeCompleted()) release();
    }
}

void RenderGraph::ReleaseQueueTimelines() {
    for (auto& [queue, timeline] : queueTimelines_) {
        (void)queue;
        for (auto& release : timeline.TakeAll()) release();
        if (timeline.semaphore != VK_NULL_HANDLE && timeline.device != VK_NULL_HANDLE)
            vkDestroySemaphore(timeline.device, timeline.semaphore, nullptr);
    }
    queueTimelines_.clear();
}

// The queue owner (design §2.5): issue every submit published by the nodes that just completed this
// wave, in canonical ordinal order. Runs on the graph caller thread after the wave barrier, so the
// per-slot writes are visible with no lock and the owner state is touched by one thread only. A
// failed submit is recorded as a channel fault (device-loss surfaces through RenderFrame's existing
// deviceLost_ path), replacing each node's former inline throw.
void RenderGraph::DrainSubmitWave(const std::vector<KernelDispatch::TaskId>& wave) {
    if (!submitChannel_.IsConfigured()) return;
    PhaseTiming::ScopedWait drainTimer("queue-owner-drain");
    // Collect the ordinals of the nodes in this wave that published, then drain in ordinal order so
    // the submission sequence is the canonical executionOrder sequence regardless of TBB finish order.
    std::vector<std::size_t> ordinals;
    ordinals.reserve(wave.size());
    for (const auto& taskId : wave) {
        NodeInstance* const node = executionTaskPlan_.FindNode(taskId);
        if (!node) continue;
        const std::size_t ordinal = node->GetSubmitOrdinal();
        if (ordinal < submitChannel_.Size() && submitChannel_.Filled(ordinal)) ordinals.push_back(ordinal);
    }
    if (ordinals.empty()) return;
    std::sort(ordinals.begin(), ordinals.end());

    for (const std::size_t ordinal : ordinals) {
        for (SubmitRecord& rec : submitChannel_.Records(ordinal)) {
            const VkResult r = IssueRecord(rec);
            // VK_SUBOPTIMAL_KHR / OUT_OF_DATE are handled by the swapchain nodes as before; only
            // a hard failure is a channel fault.
            if (r == VK_SUCCESS || (rec.present && (r == VK_SUBOPTIMAL_KHR || r == VK_ERROR_OUT_OF_DATE_KHR)))
                continue;
            submitChannel_.RecordFault(rec.present ? "vkQueuePresentKHR (queue-owner)"
                                                   : "vkQueueSubmit2 (queue-owner)", r);
            ReportGpuFault(rec.present ? "RenderGraph::DrainSubmitWave vkQueuePresentKHR"
                                       : "RenderGraph::DrainSubmitWave vkQueueSubmit2", r);
        }
    }
}

VkResult RenderGraph::ExecuteLoweredFrame() {
    for (auto& task : executionTaskPlan_.tasks) {
        task.state = KernelDispatch::VirtualTaskState::Pending;
        task.errorMessage.clear();
    }

    const int workerCount = GraphWorkerCount();
    // Census measurement 3 (design §9): the wave width the executor is about to run. Every graph
    // node task is a whole-slot row today (no per-item access set), so wholeSlotRows == rows; the
    // number is recorded rather than assumed so later phases can show it falling.
    frameWaveStats_ = {};
    frameWaveStats_.lowered = true;
    frameWaveStats_.workerCount = static_cast<uint32_t>(workerCount);
    frameWaveStats_.waves = static_cast<uint32_t>(executionTaskPlan_.waves.size());
    for (const auto& wave : executionTaskPlan_.waves) {
        const auto width = static_cast<uint32_t>(wave.size());
        frameWaveStats_.rows += width;
        if (width > frameWaveStats_.maxWaveWidth) frameWaveStats_.maxWaveWidth = width;
    }
    frameWaveStats_.wholeSlotRows = frameWaveStats_.rows;

    // Lock-free phase 1: the owner drains published submits per wave, so a frame-path node's
    // SubmitNodeWork publishes only for the duration of the lowered frame. Reset the slots first.
    submitChannel_.BeginFrame();
    submitChannelDraining_ = true;
    struct DrainGuard {
        bool& flag;
        ~DrainGuard() { flag = false; }
    } drainGuard{submitChannelDraining_};

    KernelDispatch::DispatcherProfile profile;
    profile.frameCompute.workerCount = static_cast<uint32_t>(workerCount);
    KernelDispatch::TaskExecutor executor(std::move(profile));
    const auto commitWave = [this](const std::vector<KernelDispatch::TaskId>& wave) {
        // Queue-owner drain (design §2.5): issue this wave's published submits in canonical order,
        // BEFORE the post-node callbacks below (a capture callback must observe a submitted frame).
        DrainSubmitWave(wave);
        // The executor invokes this on the graph caller thread after a wave barrier. This keeps
        // post-node callbacks at their sequential observation point: notably, a capture callback
        // registered on a render node still runs before the later Present task is issued.
        for (const auto& taskId : wave) {
            NodeInstance* const node = executionTaskPlan_.FindNode(taskId);
            const auto* task = executionTaskPlan_.FindTask(taskId);
            if (!node) continue;
            if (!task || (task->state != KernelDispatch::VirtualTaskState::Completed &&
                          task->state != KernelDispatch::VirtualTaskState::Failed)) {
                continue;
            }

            node->SetState(NodeState::Complete);
            if (task->state != KernelDispatch::VirtualTaskState::Completed) continue;

            if (node->HasDeferredRecompile()) {
                node->ClearDeferredRecompile();
                for (size_t i = 0; i < instances.size(); ++i) {
                    if (instances[i].get() == node) {
                        MarkNodeNeedsRecompile({static_cast<uint32_t>(i)});
                        break;
                    }
                }
            }
        }
    };
    const bool succeeded = executor.Run(
        executionTaskPlan_.tasks,
        executionTaskPlan_.waves,
        workerCount,
        GetExecutionStopToken(),
        commitWave);

    if (executor.HasErrors()) {
        const auto& primary = executor.GetErrors().front();
        if (NodeInstance* node = executionTaskPlan_.FindNode(primary.task)) {
            GRAPH_LOG_ERROR("[RenderGraph::ExecuteLoweredFrame] Node '" + node->GetInstanceName() +
                            "' failed during Execute: " + primary.message);
        } else {
            GRAPH_LOG_ERROR("[RenderGraph::ExecuteLoweredFrame] Task failed: " + primary.message);
        }
        return VK_ERROR_UNKNOWN;
    }

    // Lock-free phase 1: a submit/present failure observed by the queue owner (design §2.5) surfaces
    // here, taking the place of each node's former inline throw-on-submit-failure. Treated like an
    // execution failure so RenderFrame's existing deviceLost_/error handling runs.
    if (submitChannel_.HasFault()) {
        GRAPH_LOG_ERROR("[RenderGraph::ExecuteLoweredFrame] Queue-owner submit fault: " +
                        submitChannel_.FaultMessage());
        // ReportGpuFault already latched device loss / the typed VkResult; RenderFrame returns it.
        return (deviceLost_ || frameFault_ != VK_SUCCESS) ? VK_SUCCESS : VK_ERROR_UNKNOWN;
    }

    // AbortCurrentFrame is the existing successful short-circuit used for out-of-date acquire. A
    // device-loss abort is surfaced by RenderFrame's existing deviceLost_ check after cleanup.
    if (!succeeded && !frameAborted_) return VK_ERROR_UNKNOWN;
    return VK_SUCCESS;
}

VkResult RenderGraph::RenderFrame() {
    return RenderFrame(nullptr, {});
}

VkResult RenderGraph::RenderFrame(NodeInstance* input, const std::function<void()>& sampleInput) {
#if defined(VIXEN_FAIL_SCENARIOS) && VIXEN_FAIL_SCENARIOS
    // Fail-scenario migration of the AR#1 Phase-3 harness: VIXEN_SIMULATE_DEVICE_LOSS=<frame> arms a
    // one-shot FenceWait fault, so the synthetic loss is DETECTED by FrameSyncNode's real fence-wait
    // path (NotifyDeviceLost fires from the node, not from here). Compiled out of real builds.
    if (simulateDeviceLossFrame_ == -2) {
        const char* env = VIXEN_DIAGNOSTIC_ENV("VIXEN_SIMULATE_DEVICE_LOSS");
        simulateDeviceLossFrame_ = -1;
        if (env) { int parsed = std::atoi(env); simulateDeviceLossFrame_ = (parsed > 0) ? parsed : 120; }
    }
    if (!deviceLossSimulated_ && simulateDeviceLossFrame_ >= 0 &&
        globalFrameIndex >= static_cast<uint64_t>(simulateDeviceLossFrame_)) {
        deviceLossSimulated_ = true;
        lossIsInjected_ = true;
        GetFaultInjector()->ArmOnce(FailScenario::FaultSite::FenceWait, VK_ERROR_DEVICE_LOST);
    }
#endif

    // AR#1 Phase 3: once the device is lost, every GPU call is invalid. Report it as a distinct status
    // (not Phase 2a's generic VK_ERROR_UNKNOWN) on every subsequent frame so the trigger can route to
    // recovery; do this before any node executes against the dead device.
    if (deviceLost_) {
        return VK_ERROR_DEVICE_LOST;
    }

    // AR#16: after shutdown cleanup the graph's resources are destroyed. Skip cleanly instead of
    // executing nodes that would index freed per-image sync arrays (vector-out-of-range on close).
    if (isCleanedUp) {
        return VK_SUCCESS;
    }

    if (!isCompiled) {
        throw std::runtime_error("Graph must be compiled before rendering");
    }

    // Drive the fixed-timestep loop accumulators (SimLoop 30Hz / PhysicsLoop 60Hz) every frame.
    // This is the sole driver of LoopManager::UpdateLoops — without it LogicStepsDue never owes a step
    // and the embedded sim never ticks (NowTicks frozen at 0). It lived in the since-deleted
    // RenderGraph::Execute(VkCommandBuffer) (removed as a stale duplicate in 864b0aa6, which missed
    // that this call was load-bearing) and was never re-homed into the real RenderFrame() path.
    // Placed BEFORE the renderPaused early-return below so logic loops keep advancing while
    // rendering is paused (minimize / swapchain recreation) — the whole point of decoupling the
    // 30Hz logic cadence from render fps. globalFrameIndex is incremented at frame-end (below), so
    // only SetCurrentFrame is called here, not another increment.
    {
        VIXEN_FRAME_TRACE_SCOPE("graph", "loops-commit");
        loopManager.SetCurrentFrame(globalFrameIndex);
        loopManager.UpdateLoops(frameTimer.GetDeltaTime());

        // Publish completed immutable-snapshot work from the preceding frame in submission order.
        // Multi-rate domains are admitted by their LoopDomainMetadata; no worker may publish directly
        // into live graph state between these graph-owned boundaries.
        if (framePipeline_) framePipeline_->CommitReady(false);
    }

    // Event processing now handled in application's Update() phase
    // This allows updating without rendering and different frame rates

    // Check if rendering should be paused (e.g., during swapchain recreation or window minimization)
    if (renderPaused) {
        if (sampleInput) sampleInput();  // keep pumping restore and close events
        return VK_SUCCESS;
    }

    // ========================================================================
    // Sprint 4 Phase B: Per-frame resource lifecycle management
    // Sprint 6.3 Phase 6: Event-driven systems handle their own lifecycle
    // ========================================================================

    VIXEN_FRAME_TRACE_BEGIN(frameStartTrace, "graph", "frame-start");

    // Process deferred destructions from previous frames
    // When event-driven (autoPressureAdjustment_), handled by FrameStartEvent subscription
    if (!autoPressureAdjustment_) {
        deferredDestruction.ProcessFrame(globalFrameIndex);
    }

    // Begin new frame scope if lifetime manager is configured
    // When event-driven, handled by FrameStartEvent subscription
    if (scopeManager_ && !autoPressureAdjustment_) {
        scopeManager_->BeginFrame();
    }

    // Sprint 6.3 Phase 4: Begin capacity tracking for this frame
    // When event-driven (autoPressureAdjustment_), this is handled by FrameStartEvent subscription
    if (!autoPressureAdjustment_) {
        capacityTracker_.BeginFrame();
    }

    // Publish FrameStartEvent for allocation tracking and other frame-aware systems
    // In event-driven mode, this triggers TimelineCapacityTracker.BeginFrame() via subscription
    if (messageBus) {
        messageBus->Publish(std::make_unique<EventBus::FrameStartEvent>(0, globalFrameIndex));
        messageBus->ProcessMessages();  // Process immediately so listeners capture state
    }
    activeWaitLedgerIndex_ = static_cast<std::size_t>(globalFrameIndex % FrameWaitLedger::kFlightCount);
    frameWaitLedgers_[activeWaitLedgerIndex_].Reset(globalFrameIndex);
    for (auto& [queue, timeline] : queueTimelines_) {
        (void)queue;
        timeline.frameIndex = globalFrameIndex;
        timeline.frameLedger = &frameWaitLedgers_[activeWaitLedgerIndex_];
        timeline.idleWindowFiller = &idleWindowFiller_;
    }
    VIXEN_FRAME_TRACE_END(frameStartTrace);

    // Fresh frame: clear any abort latched by last frame's out-of-date acquire (AbortCurrentFrame).
    frameAborted_ = false;
    frameFault_ = VK_SUCCESS;
    BeginExecutionEpoch();
    framePhase_ = FramePhase::Preparing;
    // Seal partial frames too, including exception paths after a successful submission.
    struct FrameScope {
        RenderGraph& graph;
        bool Seal() {
            bool native = false;
            for (auto& [queue, stream] : graph.queueTimelines_) {
                if (!stream.frameIssued) continue;
                stream.frameIssued = false;
                stream.predecessor = stream.lastSignaled;
                native |= stream.native;
            }
            graph.framePhase_ = FramePhase::Outside;
            return native;
        }
        ~FrameScope() {
            if (graph.framePhase_ != FramePhase::Outside) Seal();
        }
    } scope{*this};

    // On the sequential path all flight-local work ahead of the input dependency can
    // run against the next slot. A lowered wave may run input on a worker, so latch on
    // the owner before releasing any waves. The same applies to graphs without input.
    const bool lowered = UseLoweredGraph();
    bool sampled = false;
    const auto latch = [&] {
        if (OpenFrameGate() != VK_SUCCESS) return false;
        if (sampleInput) sampleInput();
        sampled = true;
        return true;
    };
    if (lowered || !input || !offGraphSubmits_.empty()) latch();

    // R723 fixed queue-owner phase: requests published by workers or caches are issued before this
    // frame's graph work. Queue order therefore preserves producer-before-consumer semantics while
    // no producer needs a queue mutex or a host wait.
    {
        VIXEN_FRAME_TRACE_SCOPE("graph", "drain-offgraph");
        DrainOffGraphSubmits();
    }

    // The render graph orchestrates the frame by calling specialized nodes:
    //
    // 1. SwapChainNode - Acquires next swapchain image (internally manages semaphores)
    // 2. GeometryRenderNode - Records draw commands (internally manages command buffers)
    // 3. PresentNode - Presents to swapchain (internally handles queue submission)
    //
    // Each node owns and manages its own Vulkan resources.
    // The graph just calls Execute() on each node in dependency order.

    // (Former MVP code manually located the SwapChain/Present nodes here to hand-wire them.
    // Node execution is now fully dependency-driven via executionOrder below, so the core no
    // longer special-cases — or #includes — any concrete node type. AR#3/#4 layering.)

    // Phase 2a (AR#1): track a node-execution failure so it surfaces as a return status instead of an
    // exception escaping RenderFrame -- which would propagate to the app loop (process-fatal) and is
    // undefined behaviour across a C# host boundary (UNDERTOW). Frame-end cleanup below still runs.
    VkResult frameResult = VK_SUCCESS;

    // Owner phase, graph thread, before any node runs: release the one-shots the GPU has finished.
    {
        VIXEN_FRAME_TRACE_SCOPE("graph", "retire-completed");
        if (!deviceLost_) RetireCompletedSubmissions();
    }

    // Lock census (phase 0): wall time of the node-execution span, sampled with the per-family
    // counters at frame end. Two clock reads per frame; kept unconditional so the CSV columns
    // mean the same thing in census and non-census builds.
    const auto frameExecuteStart = std::chrono::steady_clock::now();

    // The default path remains the comparison oracle; the opt-in path runs the compiled node DAG
    // through KernelDispatch and commits effects in the same graph order below.
    VIXEN_FRAME_TRACE_BEGIN(executeTrace, "graph", "execute-nodes");
    if (lowered) {
        if (!frameAborted_) frameResult = ExecuteLoweredFrame();
    } else {
        frameWaveStats_ = {};  // sequential path: no waves; rows = nodes executed
        for (NodeInstance* node : executionOrder) {
            // Frame aborted mid-execution (e.g. swapchain OUT_OF_DATE at acquire): stop before the
            // next node — per-image state is invalid until the resize recompile runs. See
            // AbortCurrentFrame(); the skipped nodes' per-node sentinel guards stay as backup.
            if (frameAborted_) {
                GRAPH_LOG_INFO("[RenderGraph::RenderFrame] Frame aborted before node '" +
                               node->GetInstanceName() + "' — skipping the rest of this frame");
                break;
            }

            if (!sampled && node == input && !latch()) break;
            if (node->GetState() == NodeState::Ready ||
                node->GetState() == NodeState::Compiled ||
                node->GetState() == NodeState::Complete) {  // Execute completed nodes again each frame

                node->SetState(NodeState::Executing);
                ++frameWaveStats_.rows;
                ++frameWaveStats_.wholeSlotRows;

                // Phase 2a: catch a node Execute failure here instead of letting the exception
                // propagate out of RenderFrame -> the app loop -> a process-fatal exit (and UB across
                // a C# host). Record it, stop the frame, and return a non-success status to Render().
                const auto executeStart = PhaseTiming::Enabled() ? PhaseTiming::Clock::now()
                                                                 : PhaseTiming::Clock::time_point{};
                try {
                    VIXEN_FRAME_TRACE_SCOPE("node", node->GetInstanceName());
                    node->Execute();  // Pass VK_NULL_HANDLE - nodes manage their own command buffers
                    if (PhaseTiming::Enabled())
                        PhaseTiming::AddExecute(node->GetInstanceName(), PhaseTiming::MsSince(executeStart));
                } catch (const std::exception& e) {
                    GRAPH_LOG_ERROR("[RenderGraph::RenderFrame] Node '" + node->GetInstanceName() +
                                    "' failed during Execute: " + e.what());
                    node->SetState(NodeState::Complete);
                    frameResult = VK_ERROR_UNKNOWN;
                    break;
                } catch (...) {
                    GRAPH_LOG_ERROR("[RenderGraph::RenderFrame] Node '" + node->GetInstanceName() +
                                    "' failed during Execute with a non-std exception");
                    node->SetState(NodeState::Complete);
                    frameResult = VK_ERROR_UNKNOWN;
                    break;
                }

                node->SetState(NodeState::Complete);

                // Check if this node was marked for recompilation during execution
                if (node->HasDeferredRecompile()) {
                    node->ClearDeferredRecompile();
                    // Find the handle and mark as dirty
                    for (size_t i = 0; i < instances.size(); ++i) {
                        if (instances[i].get() == node) {
                            MarkNodeNeedsRecompile({static_cast<uint32_t>(i)});
                            break;
                        }
                    }
                }
            }
        }
    }

    VIXEN_FRAME_TRACE_END(executeTrace);
    // An out-of-date acquire can abort before the input node. Keep pumping window events.
    if (!sampled && !deviceLost_ && framePhase_ != FramePhase::Failed && !isCleanedUp && sampleInput) sampleInput();

    // ========================================================================
    // Sprint 4 Phase B: End frame scope and cleanup
    // ========================================================================

    VIXEN_FRAME_TRACE_BEGIN(frameEndTrace, "graph", "frame-end");

    // Publish FrameEndEvent for allocation tracking and other frame-aware systems
    // In event-driven mode (autoPressureAdjustment_), this triggers:
    // 1. TimelineCapacityTracker.EndFrame() via subscription
    // 2. TimelineCapacityTracker publishes BudgetOverrun/AvailableEvent
    // 3. TaskProfileRegistry receives Budget event and queues pressure adjustment
    if (messageBus) {
        messageBus->Publish(std::make_unique<EventBus::FrameEndEvent>(0, globalFrameIndex));
        messageBus->ProcessMessages();  // Process frame events before cleanup
    }

    // Sprint 6.3: Process deferred pressure adjustments AFTER event dispatch completes
    // This prevents deadlock by ensuring profile modifications happen outside event handlers
    taskProfileRegistry_.ProcessDeferredActions();

    // Sprint 6.5: Process pending profile samples for timely statistics
    taskProfileRegistry_.ProcessAllSamples();

    // Sprint 6.3 Phase 4: End capacity tracking (legacy direct call)
    // When event-driven (autoPressureAdjustment_), this is handled by FrameEndEvent subscription
    // and pressure adjustment happens autonomously via Budget events
    if (!autoPressureAdjustment_) {
        capacityTracker_.EndFrame();
    }

    // End frame scope - releases all frame-scoped resources
    // When event-driven, handled by FrameEndEvent subscription
    if (scopeManager_ && !autoPressureAdjustment_) {
        scopeManager_->EndFrame();
    }

    // Give work that completed during this frame the same deterministic publication boundary. Work
    // that is not ready remains queued for the next frame and can overlap the next admission.
    if (framePipeline_) framePipeline_->CommitReady(false);

    VIXEN_FRAME_TRACE_END(frameEndTrace);

    const bool nativeFrame = scope.Seal();

    // Lock census sample for this frame (no-op unless VIXEN_LOCK_CENSUS). Taken after the frame's
    // own bus dispatch/cleanup so the per-frame deltas include every acquisition the frame caused.
#if VIXEN_LOCK_CENSUS
    frameWaveStats_.frameCpuMs = std::chrono::duration<double, std::milli>(
        std::chrono::steady_clock::now() - frameExecuteStart).count();
    lockCensus_.Sample(globalFrameIndex, frameWaveStats_);
#endif

    // Increment frame counter for next frame
    lastWaitLedgerIndex_ = activeWaitLedgerIndex_;
    globalFrameIndex++;

    // AR#1 Phase 3: if a node latched device-loss mid-frame (e.g. a submit/wait returned
    // VK_ERROR_DEVICE_LOST), surface that distinctly — it outranks a generic node-Execute failure and
    // tells the trigger to route to recovery rather than treat the frame as a one-off error.
    if (deviceLost_) {
        return VK_ERROR_DEVICE_LOST;
    }
    if (frameFault_ != VK_SUCCESS) {
        return frameFault_;
    }

    // Native pacing belongs to the next gate so preparation uses the entire GPU window.
    // CPU-only and translated graphs retain their existing end-of-frame budget.
    if (!nativeFrame && framePacingEnabled_ && frameResult == VK_SUCCESS && !frameAborted_) {
        const auto frameBudget = std::chrono::nanoseconds(
            capacityTracker_.GetConfig().gpuTimeBudgetNs);
#if UNDERSET_NATIVE_BENCHMARK
        const bool traceYield = VIXEN_DIAGNOSTIC_ENV("VIXEN_GPUYIELD_TRACE") != nullptr;
        const auto paceStart = std::chrono::steady_clock::now();
#endif
        {
            PhaseTiming::ScopedWait paceTimer("frame-pace");  // also traced as a "wait" interval
            PaceFrameUntil(frameExecuteStart + frameBudget);
        }
#if UNDERSET_NATIVE_BENCHMARK
        if (traceYield) {
            const auto paceEnd = std::chrono::steady_clock::now();
            const auto ticks = [](auto time) {
                return static_cast<long long>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                    time.time_since_epoch()).count());
            };
            std::fprintf(stderr, "[GPUYIELD_HOST] operation=frame-execute-core start_ns=%lld end_ns=%lld result=0\n",
                ticks(frameExecuteStart), ticks(paceStart));
            std::fprintf(stderr, "[GPUYIELD_HOST] operation=frame-pace start_ns=%lld end_ns=%lld result=0\n",
                ticks(paceStart), ticks(paceEnd));
        }
#endif
    }

    return frameResult;  // Phase 2a: VK_SUCCESS, or the failure recorded if a node's Execute threw
}

NodeInstance* RenderGraph::GetInstance(NodeHandle handle) {
    return GetInstanceInternal(handle);
}

const NodeInstance* RenderGraph::GetInstance(NodeHandle handle) const {
    if (handle.index < instances.size()) {
        return instances[handle.index].get();
    }
    return nullptr;
}

NodeInstance* RenderGraph::GetInstanceByName(const std::string& name) {
    auto it = nameToHandle.find(name);
    if (it != nameToHandle.end()) {
        return GetInstanceInternal(it->second);
    }
    return nullptr;
}

const NodeInstance* RenderGraph::GetInstanceByName(const std::string& name) const {
    auto it = nameToHandle.find(name);
    if (it != nameToHandle.end()) {
        if (it->second.index < instances.size()) {
            return instances[it->second.index].get();
        }
    }
    return nullptr;
}

std::vector<NodeInstance*> RenderGraph::GetInstancesOfType(NodeTypeId typeId) const {
    auto it = instancesByType.find(typeId);
    if (it != instancesByType.end()) {
        return it->second;
    }
    return {};
}

uint32_t RenderGraph::GetInstanceCount(NodeTypeId typeId) const {
    auto it = instancesByType.find(typeId);
    if (it != instancesByType.end()) {
        return static_cast<uint32_t>(it->second.size());
    }
    return 0;
}

bool RenderGraph::Validate(std::string& errorMessage) const {
    // Check topology
    if (!topology.ValidateGraph(errorMessage)) {
        return false;
    }

    // Check all nodes have required inputs
    for (const auto& instance : instances) {
        NodeType* type = instance->GetNodeType();
        const auto& inputSchema = type->GetInputSchema();

        for (size_t i = 0; i < inputSchema.size(); ++i) {
            // Check if slot has at least one resource (array index 0)
            if (!inputSchema[i].nullable && !instance->GetInput(static_cast<uint32_t>(i), 0)) {
                errorMessage = "Node '" + instance->GetInstanceName() + "' (" + type->GetTypeName() +
                             ") missing required input '" + inputSchema[i].name +
                             "' at slot index " + std::to_string(i);
                return false;
            }
        }
    }

    return true;
}

// ====== Private Methods ======

NodeHandle RenderGraph::CreateHandle(uint32_t index) const {
    NodeHandle handle;
    handle.index = index;
    return handle;
}

NodeInstance* RenderGraph::GetInstanceInternal(NodeHandle handle) {
    if (handle.index < instances.size()) {
        return instances[handle.index].get();
    }
    return nullptr;
}

bool RenderGraph::GraphHasTranslatedDevice() const {
    for (const auto& inst : instances) {
        if (!inst) continue;
        const auto* vdev = inst->GetDevice();
        if (vdev && std::strcmp(GpuDeviceClassName(*vdev), "translated") == 0) return true;
    }
    return false;
}

bool RenderGraph::DrainGraphDevicesBounded() {
    std::unordered_set<Vixen::Vulkan::Resources::VulkanDevice*> devices;
    for (const auto& inst : instances) {
        if (!inst) continue;
        auto* vdev = inst->GetDevice();
        if (vdev && vdev->device != VK_NULL_HANDLE && vdev->queue != VK_NULL_HANDLE) devices.insert(vdev);
    }
    for (auto* vdev : devices) {
        BoundedQueueIdle idle;
        const GpuWaitResult drained = idle.Wait(*this, *vdev);
        // DEVICE_LOST (or any hard failure) means no work is running: teardown is safe. Only a wait
        // that outlives the bound leaves the GPU executing work that teardown would destroy.
        if (drained.fault == GpuFaultKind::WatchdogTimeout) {
            GRAPH_LOG_ERROR("[RenderGraph::DrainGraphDevicesBounded] queue still busy after " +
                            std::to_string(GpuWaitBoundNs() / 1'000'000ull) + " ms — GPU wedged");
            return false;
        }
    }
    return true;
}

void RenderGraph::WaitForGraphDevicesIdle(const std::vector<NodeInstance*>& instancesToCheck) {
    // Prefer waiting on device(s) created by DeviceNode instances to avoid
    // accidentally dereferencing dangling or uninitialized VulkanDevice wrappers
    // that some nodes may hold as non-owning pointers.
    std::unordered_set<VkDevice> devicesToWait;

    // First, collect VulkanDevice pointers from explicit Device nodes (trusted owners)
    for (const auto& instPtrUp : instances) {
        if (!instPtrUp) continue;
        NodeInstance* instPtr = instPtrUp.get();
        if (!instPtr) continue;
        NodeType* type = instPtr->GetNodeType();
        if (type && type->GetTypeName() == "Device") {
            auto* vdev = instPtr->GetDevice();
            if (vdev && vdev->device != VK_NULL_HANDLE) {
                devicesToWait.insert(vdev->device);
            }
        }
    }

    // If no Device nodes found, fall back to scanning the provided instances list
    if (devicesToWait.empty()) {
        std::vector<NodeInstance*> nodesToCheck;
        if (instancesToCheck.empty()) {
            nodesToCheck.reserve(instances.size());
            for (const auto& inst : instances)
                nodesToCheck.push_back(inst.get());
        }
        else {
            nodesToCheck = instancesToCheck;
        }

        for (auto* instPtr : nodesToCheck) {
            if (!instPtr) continue;
            auto* vdev = instPtr->GetDevice();
            if (vdev && vdev->device != VK_NULL_HANDLE) {
                devicesToWait.insert(vdev->device);
            }
        }
    }

    WaitForDevicesIdle(devicesToWait);
}

void RenderGraph::WaitForDevicesIdle(const std::unordered_set<VkDevice>& devices) {
    const bool pumpHere = idleWaitPump_ && idleWaitPumpThread_ == std::this_thread::get_id();
    if (!pumpHere) {
        for (VkDevice dev : devices) {
            if (dev != VK_NULL_HANDLE) {
                vkDeviceWaitIdle(dev);
            }
        }
    } else {
        // The drain can take seconds when other processes share the GPU. Block on a worker so this
        // thread keeps pumping OS messages: a window whose thread is stuck in vkDeviceWaitIdle is
        // "Not Responding" and shows its old image at the old size with black beyond it. This thread
        // submits nothing while it waits, so the queues stay externally synchronized.
        std::vector<VkDevice> toWait;
        for (VkDevice dev : devices) {
            if (dev != VK_NULL_HANDLE) toWait.push_back(dev);
        }
        if (!toWait.empty()) {
            auto drained = std::async(std::launch::async, [toWait] {
                for (VkDevice dev : toWait) vkDeviceWaitIdle(dev);
            });
            while (drained.wait_for(std::chrono::milliseconds(16)) != std::future_status::ready) {
                idleWaitPump_();
            }
            drained.get();
        }
    }
    // Idle queues have reached every timeline value: run the pending one-shot releases now, before
    // the recompile/cleanup that follows can destroy the pools they free into.
    RetireCompletedSubmissions();
}

Resource* RenderGraph::CreateResourceForOutput(NodeInstance* node, uint32_t outputIndex) {
    NodeType* type = node->GetNodeType();
    const auto& outputSchema = type->GetOutputSchema();
    
    if (outputIndex >= outputSchema.size()) {
        return nullptr;
    }

    const ResourceDescriptor& resourceDesc = outputSchema[outputIndex];

    // Create empty resource - nodes will populate it during Compile()
    // The variant system allows nodes to set any registered type via SetHandle<T>()
    std::unique_ptr<Resource> resource = std::make_unique<Resource>();
    resource->SetLifetime(resourceDesc.lifetime);
    
    // Store in graph's resource vector for lifetime management
    // The graph owns all resources; nodes access them via raw pointers
    Resource* resourcePtr = resource.get();
    resources.push_back(std::move(resource));
    
    return resourcePtr;
}

void RenderGraph::AnalyzeDependencies() {
    // Topological sort gives us execution order
    executionOrder = topology.TopologicalSort();

    // Assign execution order indices
    for (size_t i = 0; i < executionOrder.size(); ++i) {
        executionOrder[i]->SetExecutionOrder(static_cast<uint32_t>(i));
    }
}

void RenderGraph::AllocateResources() {
    // NOTE: Resource allocation is handled by individual nodes during Compile()
    // This function is reserved for future centralized resource allocation features:
    // - Memory aliasing (reusing GPU memory for non-overlapping resources)
    // - Resource pooling (reducing allocation churn)
    // - Batch allocation (single large allocation for multiple resources)
    
    // VkDevice device = primaryDevice->device;  // Removed - nodes access device directly
    
    // TODO: Implement centralized resource allocation with aliasing
    /*
    for (auto& resource : resources) {
        if (!resource->IsAllocated()) {
            if (resource->GetType() == ResourceType::Image ||
                resource->GetType() == ResourceType::CubeMap ||
                resource->GetType() == ResourceType::Image3D ||
                resource->GetType() == ResourceType::StorageImage) {
                
                const ImageDescription* desc = resource->GetDescription<ImageDescription>();
                if (desc) {
                    // Will need physical device - this is simplified
                    // resource->AllocateImage(device, *desc);
                }
            }
            else if (resource->GetType() == ResourceType::Buffer) {
                const BufferDescription* desc = resource->GetDescription<BufferDescription>();
                if (desc) {
                    // resource->AllocateBuffer(device, *desc);
                }
            }
        }
    }
    */
    
    // Placeholder: Nodes handle their own resource allocation in Compile()
}

void RenderGraph::GeneratePipelines() {
    // Compile nodes in dependency order (executionOrder is topologically sorted)
    GRAPH_LOG_INFO("[GeneratePipelines] Total instances to compile: " + std::to_string(executionOrder.size()));
    for (size_t i = 0; i < executionOrder.size(); ++i) {
        GRAPH_LOG_DEBUG("[GeneratePipelines]   " + std::to_string(i) + ": " + executionOrder[i]->GetInstanceName());
    }

    // Phase 1: GraphCompileSetup - discover dynamic slots before deferred connections
    GRAPH_LOG_INFO("[GeneratePipelines] Phase 1: GraphCompileSetup (discovering dynamic slots)...");
    for (NodeInstance* instance : executionOrder) {
        if (instance->GetState() == NodeState::Compiled) {
            continue;  // Skip already-compiled nodes
        }

        // Check if node implements IGraphCompilable
        if (auto* compilable = dynamic_cast<IGraphCompilable*>(instance)) {
            GRAPH_LOG_DEBUG("[GeneratePipelines] Calling GraphCompileSetup() on: " + instance->GetInstanceName());
            compilable->GraphCompileSetup();
        }
    }

    // Phase 2: ProcessDeferredConnections - resolve ConnectVariadic, ConnectMember, etc.
    // TODO: Implement deferred connection queue
    GRAPH_LOG_INFO("[GeneratePipelines] Phase 2: ProcessDeferredConnections (future implementation)");

    // Phase 3: Setup all nodes first, then compile all nodes
    // This ensures PostSetup hooks can populate resources before any Compile phase begins
    GRAPH_LOG_INFO("[GeneratePipelines] Phase 3a: Setup all nodes...");

    for (NodeInstance* instance : executionOrder) {
        // Skip nodes that are already compiled (e.g., pre-compiled device node)
        if (instance->GetState() == NodeState::Compiled) {
            GRAPH_LOG_DEBUG("[GeneratePipelines] Skipping already-compiled node: " + instance->GetInstanceName());
            continue;
        }

        GRAPH_LOG_DEBUG("[GeneratePipelines] Calling Setup() on node: " + instance->GetInstanceName());
        const auto setupStart = PhaseTiming::Clock::now();
        instance->Setup();
        if (PhaseTiming::Enabled()) {
            std::fprintf(stderr, "[PHASE] stage=node-setup node=%s ms=%.3f\n",
                instance->GetInstanceName().c_str(), PhaseTiming::MsSince(setupStart));
        }
    }

    // Load caches after all Setup() calls but before first Compile()
    // This ensures all cachers are registered and all PostSetup hooks have executed
    GRAPH_LOG_INFO("[GeneratePipelines] Loading persistent caches...");
    if (mainCacher) {
        const std::filesystem::path cacheDir = Vixen::RuntimeCacheDirectory();
        const bool cacheDirExisted = std::filesystem::exists(cacheDir);
        if (cacheDirExisted) {
            GRAPH_LOG_INFO("[RenderGraph] Loading persistent caches from: " + cacheDir.string());
            auto loadFuture = mainCacher->LoadAllAsync(cacheDir);

            bool loadSuccess = loadFuture.get();
            if (loadSuccess) {
                GRAPH_LOG_INFO("[RenderGraph] Persistent caches loaded successfully");
            } else {
                GRAPH_LOG_WARNING("[RenderGraph] WARNING: Some caches failed to load (will recreate)");
            }
        } else {
            GRAPH_LOG_INFO("[RenderGraph] No existing caches found (first run)");
        }
    }

    GRAPH_LOG_INFO("[GeneratePipelines] Phase 3b: Compile all nodes...");

    for (NodeInstance* instance : executionOrder) {
        // Skip nodes that are already compiled
        if (instance->GetState() == NodeState::Compiled) {
            continue;
        }

        GRAPH_LOG_DEBUG("[GeneratePipelines] Calling Compile() on node: " + instance->GetInstanceName());
        const auto compileStart = PhaseTiming::Clock::now();
        Vixen::PrepareCompileProbe::ScopedNode prepareProbe(instance->GetInstanceName().c_str(), true);
        instance->Compile();
        if (PhaseTiming::Enabled()) {
            std::fprintf(stderr, "[PHASE] stage=node-compile node=%s ms=%.3f\n",
                instance->GetInstanceName().c_str(), PhaseTiming::MsSince(compileStart));
        }

        GRAPH_LOG_DEBUG("[GeneratePipelines] Node compiled successfully: " + instance->GetInstanceName());

        // Compile() has fully run, so its outputs are populated: dependents compiled after it
        // (in topological order) read them from their own compile.
        instance->SetState(NodeState::Compiled);
    }

    // The pipelines for the first frame now exist; keep their driver-compiled form on disk so a
    // run that never reaches a clean shutdown still leaves the next launch warm.
    if (mainCacher) {
        const auto persistStart = PhaseTiming::Clock::now();
        mainCacher->PersistWarmState();
        if (PhaseTiming::Enabled()) {
            std::fprintf(stderr, "[PHASE] stage=persist-pipeline-cache ms=%.3f\n", PhaseTiming::MsSince(persistStart));
        }
    }
}

void RenderGraph::BuildExecutionOrder() {
    // Already built in AnalyzeDependencies
    // This phase would handle additional optimizations like:
    // - Batching compatible nodes
    // - Parallel execution groups
    // - GPU timeline optimization
}

void RenderGraph::BuildExecutionTaskPlan() {
    executionTaskPlan_ = GraphTaskLowering::Build(
        topology,
        executionOrder,
        resourceAccessTracker_,
        &GetFrameSyncSchedule());

    GRAPH_LOG_INFO("[RenderGraph::BuildExecutionTaskPlan] Lowered " +
        std::to_string(executionTaskPlan_.tasks.size()) + " node tasks into " +
        std::to_string(executionTaskPlan_.waves.size()) + " waves with " +
        std::to_string(executionTaskPlan_.dependencyGraph.GetEdgeCount()) + " edges");
}

void RenderGraph::ComputeDependentCounts() {
    dependentCounts.clear();
    
    // Initialize all nodes with zero count
    for (const auto& instance : instances) {
        dependentCounts[instance.get()] = 0;
    }
    
    // Count how many nodes depend on each node
    for (const auto& instance : instances) {
        for (NodeInstance* dependency : instance->GetDependencies()) {
            dependentCounts[dependency]++;
        }
    }
}

void RenderGraph::RecursiveCleanup(NodeInstance* node, std::set<NodeInstance*>& cleaned) {
    if (!node || cleaned.count(node) > 0) {
        return; // Already cleaned or invalid
    }

    GRAPH_LOG_DEBUG("[RecursiveCleanup] Checking node: " + node->GetInstanceName());

    // First, recursively clean dependencies that would become orphaned
    for (NodeInstance* dependency : node->GetDependencies()) {
        auto it = dependentCounts.find(dependency);
        if (it != dependentCounts.end()) {
            GRAPH_LOG_DEBUG("[RecursiveCleanup]   Dependency " + dependency->GetInstanceName() +
                          " has refCount=" + std::to_string(it->second));

            // Check if this dependency has refCount == 1 (only current node uses it)
            if (it->second == 1) {
                GRAPH_LOG_DEBUG("[RecursiveCleanup]   -> Will be orphaned, cleaning recursively");
                RecursiveCleanup(dependency, cleaned);
            } else {
                GRAPH_LOG_DEBUG("[RecursiveCleanup]   -> Still has other users, keeping");
            }

            // Decrement count after checking (simulate removing this edge)
            it->second--;
        }
    }

    // Now clean this node
    GRAPH_LOG_DEBUG("[RecursiveCleanup] Cleaning node: " + node->GetInstanceName());

    // Execute cleanup callback via CleanupStack using handle
    cleanupStack.ExecuteFrom(node->GetHandle());
    
    // Mark as cleaned
    cleaned.insert(node);
}

std::string RenderGraph::GetDeviceCleanupNodeName() const {
    // Find first instance with type name "Device" and return its cleanup node name
    for (const auto& instPtr : instances) {
        if (!instPtr) continue;
        NodeType* t = instPtr->GetNodeType();
        if (t && t->GetTypeName() == "Device") {
            return instPtr->GetInstanceName() + std::string("_Cleanup");
        }
    }
    // Legacy fallback used by older code
    return std::string("DeviceNode_Cleanup");
}

size_t RenderGraph::CleanupSubgraph(const std::string& rootNodeName) {
    NodeInstance* rootNode = GetInstanceByName(rootNodeName);
    if (!rootNode) {
        GRAPH_LOG_ERROR("[CleanupSubgraph] Node not found: " + rootNodeName);
        return 0;
    }

    GRAPH_LOG_INFO("[CleanupSubgraph] Starting partial cleanup from: " + rootNodeName);
    
    // Compute which nodes would be cleaned in this subgraph (dry-run)
    std::vector<std::string> scope = GetCleanupScope(rootNodeName);

    // Build list of NodeInstance pointers for the computed subgraph scope
    std::vector<NodeInstance*> instancesToWait;
    instancesToWait.reserve(scope.size());
    for (const std::string& nodeName : scope) {
        NodeInstance* inst = GetInstanceByName(nodeName);
        if (!inst) continue;
        instancesToWait.push_back(inst);
    }

    // Wait only on devices that are used by the subgraph about to be cleaned
    WaitForGraphDevicesIdle(instancesToWait);

    // Compute reference counts
    ComputeDependentCounts();
    
    // Track cleaned nodes
    std::set<NodeInstance*> cleaned;
    
    // Recursively clean
    RecursiveCleanup(rootNode, cleaned);

    GRAPH_LOG_INFO("[CleanupSubgraph] Cleaned " + std::to_string(cleaned.size()) + " nodes");

    return cleaned.size();
}

std::vector<std::string> RenderGraph::GetCleanupScope(const std::string& rootNodeName) const {
    const NodeInstance* rootNode = GetInstanceByName(rootNodeName);
    if (!rootNode) {
        return {};
    }
    
    // Create temporary copy of dependent counts for dry-run
    std::unordered_map<const NodeInstance*, size_t> tempCounts;
    for (const auto& instance : instances) {
        tempCounts[instance.get()] = 0;
    }
    for (const auto& instance : instances) {
        for (NodeInstance* dependency : instance->GetDependencies()) {
            tempCounts[dependency]++;
        }
    }
    
    // Simulate cleanup recursively
    std::vector<std::string> scope;
    std::set<const NodeInstance*> visited;
    
    std::function<void(const NodeInstance*)> simulate = [&](const NodeInstance* node) {
        if (!node || visited.count(node) > 0) {
            return;
        }
        
        visited.insert(node);
        
        // Check dependencies
        for (NodeInstance* dep : node->GetDependencies()) {
            auto it = tempCounts.find(dep);
            if (it != tempCounts.end() && it->second == 1) {
                simulate(dep);
            }
            if (it != tempCounts.end()) {
                it->second--;
            }
        }
        
        // Add to scope
        scope.push_back(node->GetInstanceName());
    };
    
    simulate(rootNode);
    
    return scope;
}

size_t RenderGraph::CleanupByTag(const std::string& tag) {
    GRAPH_LOG_INFO("[CleanupByTag] Cleaning nodes with tag: " + tag);

    // Find all nodes with this tag
    std::vector<NodeInstance*> matchingNodes;
    for (const auto& instance : instances) {
        if (instance->HasTag(tag)) {
            matchingNodes.push_back(instance.get());
        }
    }

    if (matchingNodes.empty()) {
        GRAPH_LOG_INFO("[CleanupByTag] No nodes found with tag: " + tag);
        return 0;
    }
    
    // Ensure devices are idle before performing cleanup
    WaitForGraphDevicesIdle();

    // Compute reference counts
    ComputeDependentCounts();
    
    // Cleanup each matching node
    std::set<NodeInstance*> cleaned;
    for (NodeInstance* node : matchingNodes) {
        RecursiveCleanup(node, cleaned);
    }

    GRAPH_LOG_INFO("[CleanupByTag] Cleaned " + std::to_string(cleaned.size()) + " nodes");
    return cleaned.size();
}

size_t RenderGraph::CleanupByType(const std::string& typeName) {
    GRAPH_LOG_INFO("[CleanupByType] Cleaning nodes of type: " + typeName);

    // Find all nodes of this type
    std::vector<NodeInstance*> matchingNodes;
    for (const auto& instance : instances) {
        if (instance->GetNodeType()->GetTypeName() == typeName) {
            matchingNodes.push_back(instance.get());
        }
    }

    if (matchingNodes.empty()) {
        GRAPH_LOG_INFO("[CleanupByType] No nodes found of type: " + typeName);
        return 0;
    }
    
    // Ensure devices are idle before performing cleanup
    WaitForGraphDevicesIdle();

    // Compute reference counts
    ComputeDependentCounts();
    
    // Cleanup each matching node
    std::set<NodeInstance*> cleaned;
    for (NodeInstance* node : matchingNodes) {
        RecursiveCleanup(node, cleaned);
    }

    GRAPH_LOG_INFO("[CleanupByType] Cleaned " + std::to_string(cleaned.size()) + " nodes");
    return cleaned.size();
}

void RenderGraph::ProcessEvents() {
    if (!messageBus) {
        return;  // No event bus configured
    }

    // Process all queued events
    messageBus->ProcessMessages();
}

void RenderGraph::RecompileDirtyNodes() {
    if (dirtyNodes.empty()) {
        return;  // Nothing to recompile
    }
    // After shutdown cleanup there is no device to compile on; RenderFrame() stops for the same reason.
    if (isCleanedUp) return;

    // Defer recompilation while rendering is paused — UNLESS the pause is for swapchain recreation.
    // In that case THIS recompile IS the recreation (and it publishes the PAUSE_END that resumes
    // rendering), so deferring it would leave the swapchain un-recreated and rendering paused forever
    // (the window-resize freeze).
    if (renderPaused && !pausedForRecreation_) {
        GRAPH_LOG_INFO("[RenderGraph::RecompileDirtyNodes] Deferring recompilation - rendering paused");
        return;
    }

    // Log which nodes triggered recompilation
    GRAPH_LOG_INFO("[RenderGraph::RecompileDirtyNodes] ===== RECOMPILATION TRIGGERED =====");
    GRAPH_LOG_INFO("[RenderGraph::RecompileDirtyNodes] Dirty nodes count: " + std::to_string(dirtyNodes.size()));
    for (NodeHandle handle : dirtyNodes) {
        if (handle.IsValid() && handle.index < instances.size()) {
            NodeInstance* node = instances[handle.index].get();
            if (node) {
                GRAPH_LOG_INFO("[RenderGraph::RecompileDirtyNodes]   - Node '" + node->GetInstanceName() + "' marked dirty");
            }
        }
    }

    // Check if any dirty nodes are currently executing on GPU
    // If so, defer recompilation until they're complete
    std::vector<NodeHandle> deferredNodes;
    for (NodeHandle handle : dirtyNodes) {
        if (handle.IsValid() && handle.index < instances.size()) {
            NodeInstance* node = instances[handle.index].get();
            if (node && node->GetState() == NodeState::Executing) {
                deferredNodes.push_back(handle);
            }
        }
    }

    // Remove deferred nodes from dirty set (they'll be re-added when execution completes)
    for (NodeHandle handle : deferredNodes) {
        dirtyNodes.erase(handle);
    }

    if (dirtyNodes.empty()) {
        if (!deferredNodes.empty()) {
            GRAPH_LOG_INFO("[RenderGraph] Deferring recompilation of " + std::to_string(deferredNodes.size()) +
                         " nodes currently executing on GPU");
        }
        return;  // All dirty nodes are still executing
    }

#if UNDERSET_NATIVE_BENCHMARK
    if (std::getenv("VIXEN_EDITOR_LATENCY_TRACE")) {
        const auto wallUs = std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
        std::fprintf(stderr, "[RECIPE/latency] phase=compile edge=begin wall_us=%lld\n",
            static_cast<long long>(wallUs));
    }
#endif

    // This recompile owns a fresh epoch. Any token retained by work from the previous graph shape
    // is stopped before cleanup begins; compile-time slot tasks below receive the new live token.
    BeginExecutionEpoch();

    // Track if all nodes successfully recompiled
    bool allNodesSucceeded = true;

    // Track which nodes failed during this recompilation
    std::unordered_set<NodeInstance*> failedNodes;

    // Compute the full transitive closure of the dirty wave UP FRONT, then recompile each node
    // exactly once, in topological order. The previous implementation re-derived and re-marked
    // "all dependents" after EVERY node recompile inside a while-loop: a node reachable via two
    // ancestors (the common diamond shape A->B, A->C, B->D, C->D) got marked dirty and recompiled
    // once per incoming path, and deep chains recompiled O(depth) times each -- O(depth^2) total
    // node-recompiles per resize, including the swapchain itself on some paths
    // (Widescreen-Perf-Sweep-Findings-2026-07.md rank 8). Seeding the closure from the ORIGINAL
    // dirty set and expanding via cleanupStack.GetAllDependents (already a transitive-closure query)
    // means every affected node is visited exactly once.
    std::unordered_set<NodeHandle> closure(dirtyNodes.begin(), dirtyNodes.end());
    const std::unordered_set<NodeHandle> markedDirty(dirtyNodes.begin(), dirtyNodes.end());
    for (NodeHandle handle : dirtyNodes) {
        if (!handle.IsValid() || handle.index >= instances.size()) continue;
        for (NodeHandle dep : cleanupStack.GetAllDependents(handle)) {
            closure.insert(dep);
        }
    }
    dirtyNodes.clear();

    GRAPH_LOG_INFO("[RenderGraph] Recompiling " + std::to_string(closure.size())
                  + " nodes in this wave (transitive closure)");

    // Collect nodes to recompile in execution order (respects dependencies), deduped by the set above.
    std::vector<NodeInstance*> nodesToRecompile;
    for (NodeInstance* node : executionOrder) {
        if (!node) continue;
        if (closure.count(node->GetHandle()) > 0) {
            nodesToRecompile.push_back(node);
        }
    }

    // A frame-slot fence/timeline wait protects reuse of that slot. It does not protect command
    // buffers owned by other slots when a dirty-wave cleanup frees the whole per-flight ring.
    // Drain graph devices once after invalidating the prior execution epoch and before any
    // CleanupImpl destroys submitted resources. Recompilation is occasional; this wait is bounded
    // to dirty waves, not frame rendering. WaitForGraphDevicesIdle uses DeviceNode owners, avoiding
    // non-owning node device pointers that may be stale during cleanup.
    {
        VIXEN_FRAME_TRACE_SCOPE("compile", "wave-devices-idle");
        WaitForGraphDevicesIdle({});
    }

    // Recompile each node exactly once, in topological order.
    for (NodeInstance* node : nodesToRecompile) {
        // Benchmark-only span per recompiled node (cleanup + setup + compile), for the swap split.
        VIXEN_FRAME_TRACE_SCOPE("compile", node->GetInstanceName());
        // Check if any input dependencies failed during this recompilation
        bool dependencyFailed = false;
        std::vector<NodeInstance*> dependencies = dependencyTracker.GetDependenciesForNode(node);
        for (NodeInstance* dep : dependencies) {
            if (failedNodes.count(dep) > 0) {
                dependencyFailed = true;
                GRAPH_LOG_WARNING("[RenderGraph] Skipping node '" + node->GetInstanceName() +
                                "' - dependency '" + dep->GetInstanceName() + "' failed to recompile");
                break;
            }
        }

        if (dependencyFailed) {
            // Mark this node as failed and re-add to dirty set for the NEXT RecompileDirtyNodes() call.
            failedNodes.insert(node);
            MarkNodeNeedsRecompile(node->GetHandle());
            allNodesSucceeded = false;
            continue;
        }

        GRAPH_LOG_INFO("[RenderGraph] Recompiling node: " + node->GetInstanceName());

        try {
            // Tell the node why it recompiles, then run the recompile teardown (CleanupImpl only:
            // persistent state such as the OS window or device-scoped pools is kept).
            const RecompileCause cause = markedDirty.count(node->GetHandle()) > 0
                ? node->GetPendingRecompileCause()
                : RecompileCause::UpstreamRecompiled;
            node->BeginRecompile(cause);

            // Ensure node has a chance to recreate transient objects (e.g., swapchain wrapper)
            // Some nodes may not have device inputs available immediately; if Setup/Compile
            // fails we'll catch and defer the recompilation to a later safe point.
            node->Setup();

            // Recompile (create new resources)
            // Reset per-input "used in compile" markers so the Compile() pass
            // can record which inputs are actually used during compilation.
            node->ResetInputsUsedInCompile();
            node->Compile();

            // Clear recompilation flag - node is now compiled
            node->ClearNeedsRecompile();

            // Reset cleanup flag so node can be cleaned up again on next recompilation
            node->ResetCleanupFlag();

            // Reset the CleanupStack's executed flag for this node
            cleanupStack.ResetExecuted(node->GetHandle());

            // Dependents were already folded into the closure above (and will recompile later in
            // this same pass, since executionOrder is topological) -- no per-node re-marking needed.
        } catch (const std::exception& e) {
            GRAPH_LOG_ERROR("[RenderGraph] Failed to recompile node '" + node->GetInstanceName() +
                          "' - deferring. Error: " + std::string(e.what()));

            // Re-add to dirty set to retry on the next RecompileDirtyNodes() call.
            MarkNodeNeedsRecompile(node->GetHandle());

            // Mark that at least one node failed
            failedNodes.insert(node);
            allNodesSucceeded = false;
        }
    } // End for (NodeInstance* node : nodesToRecompile)

    // Update graph compiled state
    if (allNodesSucceeded && dirtyNodes.empty()) {
        // All nodes successfully recompiled and no new dirty nodes were added
        isCompiled = true;
        GRAPH_LOG_INFO("[RenderGraph] All nodes successfully recompiled - graph is compiled");
    } else {
        InvalidateExecutionEpoch();
        // Some nodes failed or new dirty nodes were added during recompilation
        isCompiled = false;
        if (!allNodesSucceeded) {
            GRAPH_LOG_WARNING("[RenderGraph] Some nodes failed to recompile - graph remains uncompiled");
        }
    }
#if UNDERSET_NATIVE_BENCHMARK
    if (std::getenv("VIXEN_EDITOR_LATENCY_TRACE")) {
        const auto wallUs = std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
        std::fprintf(stderr, "[RECIPE/latency] phase=compile edge=end wall_us=%lld\n",
            static_cast<long long>(wallUs));
    }
#endif
}

void RenderGraph::MarkNodeNeedsRecompile(NodeHandle nodeHandle) {
    if (nodeHandle.IsValid()) {
        dirtyNodes.insert(nodeHandle);
    }
}

void RenderGraph::HandleCleanupRequest(const EventTypes::CleanupRequestedMessage& msg) {
    GRAPH_LOG_INFO("[RenderGraph] Received cleanup request (ID: " + std::to_string(msg.requestId) + ")");

    // NOTE: CleanupRequestedMessage should NOT trigger full ExecuteCleanup during runtime
    // Recompilation handles selective cleanup via node->Cleanup() for dirty nodes only
    // Full ExecuteCleanup is ONLY for application shutdown (via Cleanup() or WindowCloseEvent)

    // Legacy behavior was: ExecuteCleanup() -> destroy entire graph including VkInstance/VkDevice
    // New behavior: Do nothing - let recompilation handle selective cleanup
    GRAPH_LOG_INFO("[RenderGraph] CleanupRequest ignored - recompilation handles selective cleanup");

    // Still publish completion for backward compatibility
    if (messageBus) {
        auto completionMsg = std::make_unique<EventTypes::CleanupCompletedMessage>(0, 0);
        messageBus->Publish(std::move(completionMsg));
    }
}

void RenderGraph::HandleRenderPause(const EventTypes::RenderPauseEvent& msg) {
    GRAPH_LOG_INFO("[RenderGraph] Render pause event: " +
                 std::string(msg.pauseAction == EventTypes::RenderPauseEvent::Action::PAUSE_START ? "START" : "END") +
                 " (reason: " + std::to_string(static_cast<int>(msg.pauseReason)) + ")");

    renderPaused = (msg.pauseAction == EventTypes::RenderPauseEvent::Action::PAUSE_START);
    // This event is only published for swapchain recreation, so a pause from here means the recompile
    // (which recreates the swapchain and then sends PAUSE_END) must be allowed to run while paused.
    pausedForRecreation_ = renderPaused &&
        (msg.pauseReason == EventTypes::RenderPauseEvent::Reason::SwapChainRecreation);

    if (renderPaused) {
        GRAPH_LOG_INFO("[RenderGraph] Rendering paused - continuing with event processing only");
    } else {
        GRAPH_LOG_INFO("[RenderGraph] Rendering resumed");
    }
}

void RenderGraph::HandleWindowResize(const EventTypes::WindowResizedMessage& msg) {
    GRAPH_LOG_INFO("[RenderGraph] Window resized: " + std::to_string(msg.newWidth) + "x" + std::to_string(msg.newHeight));
    // Note: Nodes that need to respond to window resize (e.g., SwapChainNode)
    // subscribe to WindowResizedMessage and mark themselves dirty.
    // Downstream consumers (DepthBufferNode, FramebufferNode, etc.) are automatically
    // marked dirty by the recompilation system when their dependencies change.
    // The new resolution changes every command's cost: the learned window margins are warm-up again.
    for (auto& [queue, timeline] : queueTimelines_) {
        (void)queue;
        timeline.ResetPredictionHistory();
    }
}

void RenderGraph::HandleWindowStateChange(const EventBus::WindowStateChangeEvent& msg) {
    std::string stateStr;

    switch (msg.newState) {
        case EventBus::WindowStateChangeEvent::State::Minimized:
            stateStr = "MINIMIZED - pausing rendering, continuing updates";
            renderPaused = true;
            break;
        case EventBus::WindowStateChangeEvent::State::Maximized:
            stateStr = "MAXIMIZED - resuming rendering";
            renderPaused = false;
            break;
        case EventBus::WindowStateChangeEvent::State::Restored:
            stateStr = "RESTORED - resuming rendering";
            renderPaused = false;
            break;
        case EventBus::WindowStateChangeEvent::State::Focused:
            stateStr = "FOCUSED";
            break;
        case EventBus::WindowStateChangeEvent::State::Unfocused:
            stateStr = "UNFOCUSED";
            break;
    }
    GRAPH_LOG_INFO("[RenderGraph] Window state changed: " + stateStr);
}

void RenderGraph::HandleDeviceSyncRequest(const EventTypes::DeviceSyncRequestedMessage& msg) {
    auto startTime = std::chrono::steady_clock::now();

    std::unordered_set<VkDevice> devicesToWait;
    size_t deviceCount = 0;

    switch (msg.scope) {
        case EventTypes::DeviceSyncRequestedMessage::Scope::AllDevices:
            {
                // Wait for all devices referenced by graph instances
                WaitForGraphDevicesIdle({});

                // Count unique devices for statistics
                for (const auto& instPtr : instances) {
                    if (!instPtr) continue;
                    auto* vdev = instPtr->GetDevice();
                    if (vdev && vdev->device != VK_NULL_HANDLE) {
                        devicesToWait.insert(vdev->device);
                    }
                }
                deviceCount = devicesToWait.size();

                std::string logMsg = "[RenderGraph] Device sync completed for all devices (" +
                                    std::to_string(deviceCount) + " devices)";
                if (!msg.reason.empty()) {
                    logMsg += " - Reason: " + msg.reason;
                }
                GRAPH_LOG_INFO(logMsg);
            }
            break;

        case EventTypes::DeviceSyncRequestedMessage::Scope::SpecificNodes:
            {
                // Collect instances for specific nodes
                std::vector<NodeInstance*> nodesToSync;
                for (const auto& nodeName : msg.nodeNames) {
                    NodeInstance* node = GetInstanceByName(nodeName);
                    if (node) {
                        nodesToSync.push_back(node);
                    } else {
                        GRAPH_LOG_WARNING("[RenderGraph] Warning: Node not found for sync: " + nodeName);
                    }
                }

                if (!nodesToSync.empty()) {
                    WaitForGraphDevicesIdle(nodesToSync);

                    // Count unique devices
                    for (NodeInstance* node : nodesToSync) {
                        auto* vdev = node->GetDevice();
                        if (vdev && vdev->device != VK_NULL_HANDLE) {
                            devicesToWait.insert(vdev->device);
                        }
                    }
                    deviceCount = devicesToWait.size();

                    std::string logMsg = "[RenderGraph] Device sync completed for " +
                                        std::to_string(nodesToSync.size()) + " nodes (" +
                                        std::to_string(deviceCount) + " devices)";
                    if (!msg.reason.empty()) {
                        logMsg += " - Reason: " + msg.reason;
                    }
                    GRAPH_LOG_INFO(logMsg);
                }
            }
            break;

        case EventTypes::DeviceSyncRequestedMessage::Scope::SpecificDevices:
            {
                // Wait for specific VkDevice handles
                devicesToWait.insert(msg.devices.begin(), msg.devices.end());
                WaitForDevicesIdle(devicesToWait);
                deviceCount = devicesToWait.size();

                std::string logMsg = "[RenderGraph] Device sync completed for " +
                                    std::to_string(deviceCount) + " specific devices";
                if (!msg.reason.empty()) {
                    logMsg += " - Reason: " + msg.reason;
                }
                GRAPH_LOG_INFO(logMsg);
            }
            break;
    }

    auto duration = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - startTime
    );

    // Publish completion event
    if (messageBus) {
        auto completionMsg = std::make_unique<EventTypes::DeviceSyncCompletedMessage>(
            0,
            deviceCount,
            duration
        );
        messageBus->Publish(std::move(completionMsg));
    }

    GRAPH_LOG_INFO("[RenderGraph] Device sync took " + std::to_string(duration.count()) + "ms");
}

void RenderGraph::RegisterResourceProducer(Resource* resource, NodeInstance* producer, size_t outputIndex) {
    dependencyTracker.RegisterResourceProducer(resource, producer, static_cast<uint32_t>(outputIndex));
}

NodeInstance* RenderGraph::GetNodeByName(const std::string& name) const {
    auto it = nameToHandle.find(name);
    if (it == nameToHandle.end()) {
        return nullptr;
    }
    NodeHandle handle = it->second;
    if (handle.index >= instances.size()) {
        return nullptr;
    }
    return instances[handle.index].get();
}

// ============================================================================
// Pre-Allocation (Sprint 5.5)
// ============================================================================

void RenderGraph::PreAllocateEventBus(size_t eventsPerNode) {
    if (!messageBus) {
        return;  // No message bus configured
    }

    // Calculate expected events based on node count
    // Heuristic: each node typically generates ~3 events per frame
    // (setup, execution, cleanup phases)
    size_t nodeCount = instances.size();
    size_t expectedEvents = nodeCount * eventsPerNode;

    // Ensure minimum capacity
    constexpr size_t MIN_CAPACITY = 256;
    expectedEvents = std::max(expectedEvents, MIN_CAPACITY);

    // Pre-allocate the queue
    messageBus->Reserve(expectedEvents);

    GRAPH_LOG_INFO("[RenderGraph] EventBus pre-allocated for " +
        std::to_string(expectedEvents) + " messages (" +
        std::to_string(nodeCount) + " nodes × " +
        std::to_string(eventsPerNode) + " events/node, min " +
        std::to_string(MIN_CAPACITY) + ")");
}

void RenderGraph::PreAllocateResources() {
    // Aggregate pre-allocation requirements from all nodes
    NodeInstance::PreAllocationRequirements totalRequirements{};

    for (const auto& instance : instances) {
        auto nodeReqs = instance->GetPreAllocationRequirements();
        totalRequirements += nodeReqs;
    }

    GRAPH_LOG_INFO("[RenderGraph] Aggregated pre-allocation requirements: " +
        std::to_string(totalRequirements.commandBufferCount) + " command buffers, " +
        std::to_string(totalRequirements.descriptorSetCount) + " descriptor sets");

    // Ask the first command-buffer-preallocating node to reserve them. CommandPoolNode
    // implements ICommandBufferPreallocator; the core dispatches through that capability
    // interface so it stays decoupled from the concrete node type (AR#3/#4).
    if (totalRequirements.commandBufferCount > 0) {
        for (const auto& instance : instances) {
            auto* preallocator = dynamic_cast<ICommandBufferPreallocator*>(instance.get());
            if (preallocator) {
                // For now, allocate all requirements to the first pool found.
                // Future: distribute based on queue family or usage hints.
                preallocator->PreAllocateCommandBuffers(totalRequirements.commandBufferCount, 0);

                GRAPH_LOG_INFO("[RenderGraph] Pre-allocated " +
                    std::to_string(totalRequirements.commandBufferCount) +
                    " command buffers in pool '" + instance->GetInstanceName() + "'");

                // Only pre-allocate in the first pool; multi-pool support would require
                // tracking which nodes use which pool.
                break;
            }
        }
    }

    // Pre-allocate deferred destruction queue
    // Heuristic: nodeCount * 5 resources per node * 3 frames in flight
    constexpr size_t RESOURCES_PER_NODE = 5;
    constexpr size_t FRAMES_IN_FLIGHT = 3;
    size_t deferredCapacity = instances.size() * RESOURCES_PER_NODE * FRAMES_IN_FLIGHT;
    constexpr size_t MIN_DEFERRED_CAPACITY = 64;  // Reasonable minimum

    deferredCapacity = std::max(deferredCapacity, MIN_DEFERRED_CAPACITY);
    deferredDestruction.PreReserve(deferredCapacity);

    GRAPH_LOG_INFO("[RenderGraph] Pre-reserved deferred destruction queue: " +
        std::to_string(deferredCapacity) + " slots (" +
        std::to_string(instances.size()) + " nodes × " +
        std::to_string(RESOURCES_PER_NODE) + " resources × " +
        std::to_string(FRAMES_IN_FLIGHT) + " frames, min " +
        std::to_string(MIN_DEFERRED_CAPACITY) + ")");
}

// =============================================================================
// Event-Driven Architecture (Sprint 6.3 Option A)
// =============================================================================

void RenderGraph::SetAutoPressureAdjustment(bool enable) {
    if (enable && !autoPressureAdjustment_) {
        // Enabling: wire up event subscriptions
        InitializeEventDrivenSystems();
    } else if (!enable && autoPressureAdjustment_) {
        // Disabling: unsubscribe from events
        capacityTracker_.UnsubscribeFromFrameEvents();
        taskProfileRegistry_.UnsubscribeFromBudgetEvents();

        // Sprint 6.3 Phase 6: Unsubscribe additional event-driven systems
        deferredDestruction.UnsubscribeFromFrameEvents();
        if (scopeManager_) {
            scopeManager_->UnsubscribeFromFrameEvents();
        }
    }
    autoPressureAdjustment_ = enable;
}

void RenderGraph::InitializeEventDrivenSystems() {
    if (!messageBus) {
        GRAPH_LOG_WARNING("[RenderGraph] Cannot initialize event-driven systems: no MessageBus");
        return;
    }

    // TimelineCapacityTracker: subscribes to FrameStart/End, publishes Budget events
    capacityTracker_.SubscribeToFrameEvents(messageBus);
    GRAPH_LOG_DEBUG("[RenderGraph] TimelineCapacityTracker subscribed to frame events");

    // TaskProfileRegistry: subscribes to Budget events for autonomous pressure adjustment
    taskProfileRegistry_.SubscribeToBudgetEvents(messageBus);
    GRAPH_LOG_DEBUG("[RenderGraph] TaskProfileRegistry subscribed to budget events");

    // Sprint 6.3 Phase 6: Additional event-driven systems

    // DeferredDestructionQueue: processes destructions at frame start
    deferredDestruction.SubscribeToFrameEvents(messageBus);
    GRAPH_LOG_DEBUG("[RenderGraph] DeferredDestructionQueue subscribed to frame events");

    // LifetimeScopeManager: manages frame scope lifecycle
    if (scopeManager_) {
        scopeManager_->SubscribeToFrameEvents(messageBus);
        GRAPH_LOG_DEBUG("[RenderGraph] LifetimeScopeManager subscribed to frame events");
    }

    GRAPH_LOG_INFO("[RenderGraph] Event-driven systems initialized (Sprint 6.3 Phase 6)");
}

} // namespace Vixen::RenderGraph
