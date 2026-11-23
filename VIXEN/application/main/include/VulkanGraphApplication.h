#pragma once

#include "VulkanApplicationBase.h"
#include "Core/RenderGraph.h"
#include "graph/UpscalerContract.h"
#include "Data/ReconstructionJitter.h"
#include "Core/EngineContext.h"  // AR#7: instantiable engine aggregate
#include "RuntimeCachePaths.h"
#include "Core/NodeTypeRegistry.h"
#include "Core/TypedConnection.h"
#include "Core/CalibrationStore.h"  // Sprint 6.3: Persistence
#include "error/VulkanError.h"
#include "Time/EngineTime.h"
#include "MessageBus.h"
#include "graph/HudViewBridge.h"  // HudFactionIn/HudEventIn (gaia-free) + Make/Wire/PushHudView seam
#include "graph/BuildingInspectorBridge.h"  // step-6 M-ui: Make/Push/BuildingInspectorAsView seam (gaia-free)
#include "Ui/PanelDockHost.h"  // R766: the app's docked panels (RmlUi-free header)
#include "PerfCsvWriter.h"  // Inc1 M4 Task 6b: always-available perf-CSV recorder (no-op unless VIXEN_PERF_CSV set)
#include "RecipePreviewFence.h"  // editor recipe-edit serial -> GPU-fence completion
#include "Connection/SdiHazardCensus.h"  // Semantic-wiring S3: derived-hazard observer (VIXEN_SDI_HAZARD_REPORT)
#include "RecipeBucketDataCacher.h"  // Row A: persistent frame-indexed dirty-range publication state
#include "Nodes/GeneratedSystemStage.h"  // renderbridge S1: generated GPU systems instantiated from the composition manifest
#include <chrono>
#include <atomic>
#include <cstdint>
#include <filesystem>
#include <future>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <stdexcept>
#include <unordered_map>  // Inc4 M3: recipeSpecializedPipelineCache_
#include <utility>
#include <vector>
#include <glm/glm.hpp>
#include <glm/gtc/matrix_transform.hpp>

// Forward declarations
class VulkanRenderer;
class VulkanSwapChain;
struct GLFWwindow;  // cross-platform window handle (GLFW); real include only in the .cpp
namespace Vixen::RenderGraph { class UIRenderNode; }  // composite HUD node; real include only in the .cpp
namespace Vixen::RenderGraph { class UISelectionProviderNode; }  // UI hit-test provider; real include only in the .cpp
namespace Vixen::RenderGraph { class BodyOctreeSceneNode; }  // M-wire: sparse shell octree upload node; real include in .cpp
namespace Vixen::RenderGraph { class CameraNode; }  // Sparse-Mip ESVO LOD Inc1 M4c: live camera-state readback for the residency trigger
namespace Vixen::RenderGraph { class PhotonCellTableNode; }
namespace Vixen::RenderGraph { class PhotonCellParamsConfigNode; }
namespace Vixen::RenderGraph::Debug { struct PendingRenderTargetPngCapture; }
namespace Vixen::SVO { struct BodyInstanceGpu; }  // M-wire: per-body GPU instance record (64 bytes)
namespace Vixen::SVO { struct BodyInstanceRowDelta; }  // RE5: one edited row of the staged instance list
namespace Vixen::SVO { struct ConcatenatedOctrees; }  // Spec B I3: boot-baked recipe pool (SetRecipePool)
#include "Recipe/RecipeRegistry.h"  // Lazy-Procedural-Delta-Baseline Inc0 M5: zero-bake uber-shader recipes.
// Real include (not forward-declared like the two lines above) -- RecipeEntry is a NESTED type of
// RecipeRegistry, and RegisterProceduralRecipe below takes one by value; a forward-declared class
// cannot name its own nested type. Safe here: RecipeRegistry.h's own include chain (SdfInstruction.h,
// RecipeStack.h, glm) never touches gaia.h/robin_hood.h, so it doesn't trip this file's documented
// HudView ODR hazard (see the comment above HudView's own forward declaration).
// View Contract Inc-2: HudView.h's real include lives ONLY in HudViewBridge.cpp (gaia-free) and
// HudView.cpp itself -- NEVER in this header or in VulkanGraphApplication.cpp/BuildRenderGraph.cpp,
// both of which transitively include BodyOctreeSceneNode.h's gaia.h. Root cause (not a style
// preference): gaia vendors its OWN, DIFFERENT-VERSION copy of RmlUi's bundled robin_hood.h under
// the SAME include guard (ROBIN_HOOD_H_INCLUDED) -- whichever copy a TU sees first silently wins
// for that whole TU, so a TU seeing gaia's copy first compiles RmlUi's inline data-model template
// code (RegisterStruct/RegisterDefinition) against the WRONG struct layout, an ODR/ABI mismatch
// against the object RmlUi's own .cpp constructed (confirmed: 64 vs 56 bytes for the identical
// robin_hood::unordered_flat_map<FamilyId,...> instantiation) -- manifesting as a null-pointer
// access violation the instant that mismatched code touches the type registry. Held by a raw
// pointer (constructed via MakeHudView(), an opaque factory in HudViewBridge.h) so this header
// needs only the forward declaration -- see hudView_ below for why it isn't std::unique_ptr.
namespace Vixen::App { class HudView; }
// Building-inspector view (step-6 M-ui) — same forward-decl/opaque-factory pattern as HudView for the
// same robin_hood ODR reason; constructed via MakeBuildingInspectorView() (BuildingInspectorBridge.h).
namespace Vixen::App { class BuildingInspectorView; struct BuildingInspectorIn; }
namespace Vixen::Profiler { class FrameCapture; }

using namespace Vixen::Vulkan::Resources;
using namespace Vixen::RenderGraph;

/**
 * @brief Graph-based Vulkan application using RenderGraph architecture
 * 
 * Uses RenderGraph for declarative, node-based rendering pipeline.
 * Supports advanced features like:
 * - Automatic resource management
 * - Frame graph optimization
 * - Multi-GPU rendering
 * - Dynamic pipeline reconfiguration
 */
class VulkanGraphApplication : public VulkanApplicationBase {
public:
    enum class PresentationTarget { Window, Offscreen };
    enum class UpscalerKind { None, Linear, Fsr1, Fsr3 };
    struct RenderPathConfig {
        float renderScale = 1.0f;
        UpscalerKind upscaler = UpscalerKind::None;
        // Requested anti-aliasing provider id (AntiAliasingModule.h); selection falls back to
        // the `none` pass-through wherever the pass or the frame does not admit it.
        std::string_view antiAliasing = "taa";
        // The TAA history-weight ceiling: the blend ramps 1/N and stops at this weight.
        float antiAliasingHistoryWeight = 0.9f;
        bool temporalJitter = false;
        Vixen::RenderGraph::ReconstructionSamplingPath samplingPath =
            Vixen::RenderGraph::ReconstructionSamplingPath::CanonicalCapture;
        // R860.2/.7 shell tolerance in pixels: a recipe's certified shell (RL1) is marched once its
        // certified error projects under this many pixels (times its toleranceScale, R892.28).
        // 0 is the exact preset: no shell is registered or selected (native captures, R892.4).
        // The application starts at kRealtimeShellTolerancePx; VIXEN_SHELL_TOLERANCE_PX overrides it,
        // capped at that value until the certificate bounds crease shading (STOP 1 of opus-rl0).
        float shellTolerancePx = 0.0f;
    };
    // R860 RL0 / R892.27: the real-time shell tolerance, witnessed invisible by the band-switch
    // pairs (LookdevCapture.LodSwitch.T0p125) and by the lockstep load scenario (same 11 frame
    // hashes as the exact preset).
    static constexpr float kRealtimeShellTolerancePx = 0.125f;
    // Instantiable (AR#7): the former singleton (GetInstance + once_flag) is gone — a host
    // constructs and owns the application directly. Only main.cpp ever created it, and no
    // library code reached for the global instance, so there is nothing else to re-thread.
    VulkanGraphApplication();
    ~VulkanGraphApplication() override;

    // Each application graph owns one viewport's reconstruction resources.
    // Hosts call these for semantic cuts and viewport activation, never ordinary motion.
    void NotifyReconstructionCameraCut();
    void SetReconstructionViewportActive(bool active);

    // ====== Lifecycle Methods ======
    
    void Initialize() override;
    void DeInitialize() override;
    void Prepare() override;
    void Update() override;
    bool Render() override;
    // View Contract Inc-2 Task 5: parses VIXEN_HUD_SCRIPT/VIXEN_HUD_CAPTURE_FRAMES/
    // VIXEN_HUD_CAPTURE_DIR once and injects the scripted HUD payload due this tick (mirrors
    // EditorApplication::PreTick's scripted-action injector — this app has no subclass, so the
    // harness attaches here directly). Capture itself happens at the end of Update() (below the
    // dirty_-equivalent point where the frame's render target is guaranteed populated).
    void PreTick() override;
    // Inc1 M4 Task 6b: records this tick's perf-CSV row (CPU frame time, per-pass GPU
    // dispatch ms, cumulative bytes-uploaded). Runs AFTER Render() (VulkanApplicationBase::
    // Tick(): PreTick -> Update -> Render -> PostTick), so GetLastDispatchMs() reflects the
    // frame that just completed. No-op unless VIXEN_PERF_CSV is set.
    void PostTick() override;

    // ====== Graph Management ======

    /**
     * @brief Get the render graph
     */
    inline RenderGraph* GetRenderGraph() const { return renderGraph; }

    /**
     * @brief Get the node type registry
     */
    inline NodeTypeRegistry* GetNodeTypeRegistry() const { return nodeRegistry; }

    /**
     * @brief Enable logging for a specific node (by handle)
     * @param handle Node handle
     * @param enableTerminal If true, also prints logs to console in real-time
     */
    void EnableNodeLogger(NodeHandle handle, bool enableTerminal = true);

    /**
     * @brief Enable logging for a specific node (by instance name)
     * @param nodeName Name of the node instance
     * @param enableTerminal If true, also prints logs to console in real-time
     */
    void EnableNodeLogger(const std::string& nodeName, bool enableTerminal = true);

    /**
     * @brief Build the render graph
     *
     * Override this method to construct your specific render graph.
     * Called during Prepare() phase.
     */
    virtual void BuildRenderGraph();

    // Editor documents keep one material-capable procedural shader variant alive from the
    // first graph build, so assigning a layer material only updates the recipe operand tape.
    virtual bool ForceProceduralMaterialVariant() const { return false; }

    // Production graph construction is split by graph family.  These seams keep the
    // registration order in BuildRenderGraph while letting the expensive recipe/SVO
    // scene authoring compile independently from the driver and lighting wiring.
    void BuildRecipeSvoGraph(NodeHandle cameraNode,
                             NodeHandle voxelGridNode,
                             NodeHandle bodyOctreeSceneNode,
                             NodeHandle lightTreeBufferNode,
                             NodeHandle lightingConfigNode,
                             float raymarchCameraFovDegrees);
    void ConfigureRenderGraphDiagnostics(NodeHandle voxelGridNode,
                                         NodeHandle descriptorGatherer,
                                         NodeHandle computeDispatch,
                                         NodeHandle pushConstantGatherer,
                                         NodeHandle debugCaptureNode,
                                         bool debugCaptureEnabled);
    void BuildPresentationGraph(NodeHandle computeDispatch,
                                bool skyProjectionFixtureEnabled,
                                NodeHandle skyProjectionRenderPassNode,
                                NodeHandle skyProjectionFramebufferNode,
                                NodeHandle uiRenderPassNode,
                                NodeHandle uiFramebufferNode,
                                NodeHandle uiCompositeNode,
                                bool usesWsi);
    void ConfigureLightingShadowDispatches(NodeHandle probeGatherNode,
                                           NodeHandle shadowRayTraceNode,
                                           NodeHandle probeApplyNode,
                                           NodeHandle shadowRayRequestBuffer,
                                           NodeHandle shadowRayResultBuffer,
                                           NodeHandle probeRayPayloadBuffer,
                                           uint32_t shadowRaySlotCount,
                                           uint32_t shadowRayRequestStrideBytes,
                                           uint32_t shadowRayResultStrideBytes,
                                           uint32_t probeRayPayloadStrideBytes);
    void FinalizeLightingShadowDispatches(NodeHandle directLightingNode,
                                          NodeHandle probeGatherNode,
                                          NodeHandle shadowRayTraceNode,
                                          NodeHandle probeApplyNode);

    /**
     * @brief Build a UI-only RmlUi demo graph (S0). Gated by the VIXEN_UI_DEMO env var.
     */
    void BuildUIGraph();
    // Select before Prepare(): the UI graph uses either a window/swapchain/present chain or an
    // offscreen render-target/readback chain.
    void SetPresentationTarget(PresentationTarget target) { presentationTarget_ = target; }
    PresentationTarget GetPresentationTarget() const { return presentationTarget_; }
    void SetRenderPathConfig(RenderPathConfig config) {
        if (!(config.renderScale > 0.0f) || config.renderScale > 1.0f) {
            throw std::invalid_argument("Render-path scale must be in (0, 1]");
        }
        renderPathConfig_ = config;
    }
    const RenderPathConfig& GetRenderPathConfig() const { return renderPathConfig_; }

    /**
     * @brief Build an isolated instanced-cube raster demo graph (AR#31). Gated by the
     *        VIXEN_INSTANCING_DEMO env var. Renders N = gridDim^2 cubes from one mesh via
     *        a per-instance model-matrix SSBO (InstanceBufferNode) indexed by gl_InstanceIndex.
     */
    void BuildInstancingDemoGraph();

    /**
     * @brief Build an isolated auto-sync FrameGraph demo graph (AR#21 P4). Gated by the
     *        VIXEN_AUTOSYNC_DEMO env var. Proves buffer-hazard auto-synchronization:
     *        compute(fill SSBO) -> compute(in-place RAW) -> render(fullscreen frag reads
     *        SSBO) -> present, all in ONE command buffer via PassGroupNode, with the
     *        intra-pass barriers auto-baked by BuildPassGroupSchedule.
     */
    void BuildAutoSyncDemoGraph();

    /**
     * @brief Build an isolated multi-submit fan-in demo graph (AR#21 P5b M2). Gated by
     *        the VIXEN_FANIN_DEMO env var. Proves TIMELINE-ONLY ordering across SEPARATE
     *        compute submits: compute(A) + compute(B) each write a distinct storage
     *        buffer (each its OWN submit/group), a consumer compute submit waits BOTH via
     *        2 baked timeline edges (NO binary handoff between them) and writes the
     *        swapchain → present. The genuine 2-wait fan-in the 1-edge composite can't
     *        isolate. Uses the generic ComputeStageNode.
     */
    void BuildFanInDemoGraph();

    /**
     * @brief Compile the render graph
     * 
     * Validates, optimizes, and prepares the graph for execution.
     */
    void CompileRenderGraph();

protected:
    /**
     * @brief Record the native provider as the compiled upscaler for a graph that builds no
     *        upscaler module (the isolated demo graphs), so Prepare()'s post-compile
     *        candidate check sees the same state the production graph reports for native.
     */
    void SelectNativeUpscalerForModulelessGraph();

    /**
     * @brief Handle shutdown request from user (X button clicked)
     */
    void HandleShutdownRequest();

    /**
     * @brief Handle shutdown acknowledgment from a system
     */
    void HandleShutdownAck(const std::string& systemName);

    /**
     * @brief Complete shutdown after all systems acknowledged
     */
    void CompleteShutdown();

    // graph.Run() consolidation: expose the two facts the base Tick() classifies on.
    bool IsShutdownRequested() const override { return shutdownRequested; }
    bool IsDeviceLostState()   const override { return renderGraph && renderGraph->IsDeviceLost(); }

    // Editor Brick-Residency Fix (2026-07): lets a subclass opt its body OUT of the
    // per-frame frustum/resolvability heuristic below (VIXEN_TIER_ZOOM_DEMO's own env-knob
    // early-return is the established precedent for "one subsystem takes deliberate, exclusive
    // control of residency"; this generalizes that to a host, not a demo flag). EditorApplication
    // overrides this to true: its single document body is unconditionally resident (see
    // ApplyDocumentToScene), and a static editor camera would otherwise never satisfy the
    // orbit-tuned heuristic, silently stomping the grant back to false every tick.
    virtual bool SkipResidencyHeuristic() const { return false; }

    // R766: the app's panels. BuildRenderGraph mounts exactly what an app declares here through the
    // panel dock (PanelDockHost), so per-app mounting is the declarations: the game declares its HUD
    // (the UI node's primary document) and the building inspector as overlay panels; EditorApplication
    // declares its own panels and no HUD. The layout persists per app under PanelLayoutName().
    virtual void DeclarePanels(Vixen::RenderGraph::PanelDock& dock);
    virtual std::string PanelLayoutName() const { return "game"; }
    Vixen::RenderGraph::PanelDockHost& Panels() { return *panelDock_; }
    const Vixen::RenderGraph::PanelDockHost& Panels() const { return *panelDock_; }

    /**
     * @brief Sparse-Mip ESVO LOD Inc1 M4c: re-evaluate the brick-residency trigger against
     *        the live camera state and re-sort instances front-to-back for the GPU per-ray
     *        occlusion reject.
     *
     * Called every Update() tick (cheap: a live GetInstance lookup + a few dot products,
     * no GPU work unless the gate actually flips) — mirrors SetBodyInstances'/
     * SetRecipePool's live-uncached-pointer discipline. Combines M4a's minResolvableLevel
     * + M4b's frustum containment (with hysteresis) into RequestBrickResidency's single
     * trigger, re-checked whenever camera distance, FOV, OR orientation changes materially
     * since the last check (a fixed per-frame re-evaluation would also work — the
     * change-detection here only exists to avoid needless SortInstancesFrontToBack calls
     * on a static camera, not because re-checking is expensive).
     */
    void UpdateBodySceneResidency();

private:
    struct UpdateEnvironmentFlags {
        long resizeAtFrame = 0;
        int resizeWidth = 2560;
        int resizeHeight = 1440;

        bool restirGateDemo = false;
        bool m5ShadeGateDemo = false;
        bool ddgiLeakGateDemo = false;
        bool ddgiAmortizationProbeLog = false;
        bool ddgiEditLoopDemo = false;
        bool ddgiCornellBakedDemo = false;
        bool ddgiCornellVirtualDemo = false;
        bool ddgiCornellHybridDemo = false;
        bool ddgiCornellMixedDemo = false;
        bool cornellSeamWindow = false;
        bool cornellNormalDump = false;
        bool shadowDbgPxSet = false;
        bool shadowDbgPySet = false;
        int shadowDbgPx = 0;
        int shadowDbgPy = 0;
        bool residencyGateDemo = false;
        bool residencyGateStatic = false;
        bool restirOrbitDemo = false;
        bool lookTargetDemo = false;
        bool tierZoomDemo = false;
        bool storedSdfDemo = false;
        bool bootLazyGateDemo = false;
        bool tierEarthDemo = false;
        bool tierEarthZoomDemo = false;
        bool tierEarthZoomScript = false;
        bool tierObservableDemo = false;
        bool tierObservableZoomDemo = false;
        bool tierObservableZoomScript = false;
        bool tierObservablePlateauDemo = false;
        bool tierObservableShowcaseDemo = false;
        bool tierM8EarthDemo = false;
        bool tierM8EarthZoomDemo = false;
        bool tierM8EarthZoomScript = false;
        bool tierM8FlightDemo = false;
        bool tierM8FlightDebugZDir = false;
        bool tierM8FlightDebugZPosOctantAim = false;
        bool tierM8FlightAimOffsetSet = false;
        glm::vec3 tierM8FlightAimOffset{0.0f};

        bool IsRestirGateDemoEnabled() const noexcept { return restirGateDemo; }
        bool IsM5ShadeGateDemoEnabled() const noexcept { return m5ShadeGateDemo; }
        bool IsDdgiLeakGateDemoEnabled() const noexcept { return ddgiLeakGateDemo; }
        bool IsDdgiAmortizationProbeLogEnabled() const noexcept { return ddgiAmortizationProbeLog; }
        bool IsDdgiEditLoopDemoEnabled() const noexcept { return ddgiEditLoopDemo; }
        bool IsDdgiCornellBakedDemoEnabled() const noexcept { return ddgiCornellBakedDemo; }
        bool IsDdgiCornellDemoEnabled() const noexcept {
            return ddgiCornellBakedDemo || ddgiCornellVirtualDemo ||
                ddgiCornellHybridDemo || ddgiCornellMixedDemo;
        }
        bool IsCornellSeamWindowEnabled() const noexcept { return cornellSeamWindow; }
        bool IsCornellNormalDumpEnabled() const noexcept { return cornellNormalDump; }
        bool HasShadowDebugPixel() const noexcept { return shadowDbgPxSet && shadowDbgPySet; }
        bool IsResidencyGateDemoEnabled() const noexcept { return residencyGateDemo; }
        bool IsResidencyGateStaticEnabled() const noexcept { return residencyGateStatic; }
        bool IsRestirOrbitDemoEnabled() const noexcept { return restirOrbitDemo; }
        bool IsLookTargetDemoEnabled() const noexcept { return lookTargetDemo; }
        bool IsTierZoomDemoEnabled() const noexcept { return tierZoomDemo; }
        bool IsStoredSdfDemoEnabled() const noexcept { return storedSdfDemo; }
        bool IsBootLazyGateDemoEnabled() const noexcept { return bootLazyGateDemo; }
        bool IsTierEarthDemoEnabled() const noexcept { return tierEarthDemo; }
        bool IsTierEarthZoomDemoEnabled() const noexcept { return tierEarthZoomDemo; }
        bool IsTierEarthZoomScriptEnabled() const noexcept { return tierEarthZoomScript; }
        bool IsTierObservableDemoEnabled() const noexcept { return tierObservableDemo; }
        bool IsTierObservableZoomDemoEnabled() const noexcept { return tierObservableZoomDemo; }
        bool IsTierObservableZoomScriptEnabled() const noexcept { return tierObservableZoomScript; }
        bool IsTierObservablePlateauDemoEnabled() const noexcept { return tierObservablePlateauDemo; }
        bool IsTierObservableShowcaseDemoEnabled() const noexcept { return tierObservableShowcaseDemo; }
        bool IsTierM8EarthDemoEnabled() const noexcept { return tierM8EarthDemo; }
        bool IsTierM8EarthZoomDemoEnabled() const noexcept { return tierM8EarthZoomDemo; }
        bool IsTierM8EarthZoomScriptEnabled() const noexcept { return tierM8EarthZoomScript; }
        bool IsTierM8FlightDemoEnabled() const noexcept { return tierM8FlightDemo; }
        bool IsTierM8FlightDebugZDirEnabled() const noexcept { return tierM8FlightDebugZDir; }
        bool IsTierM8FlightDebugZPosOctantAimEnabled() const noexcept {
            return tierM8FlightDebugZPosOctantAim;
        }
        bool HasTierM8FlightAimOffset() const noexcept { return tierM8FlightAimOffsetSet; }
    };

    static UpdateEnvironmentFlags ReadUpdateEnvironmentFlags();

    void CreateEngineContext();
    // Prepare()'s provider-fallback loop. Prepare() clears the failure list first; a mid-run
    // demotion re-enters here with the faulted provider already recorded.
    void PrepareWithUpscalerFallback();
    // Destroys the EngineContext as a unit and creates a fresh one for the next graph build.
    void ResetEngineContextForRetry();

    // Recipe-Live-App-Bucketed-Dispatch Inc4 M3: per-frame orchestration for the opt-in
    // bucketed-dispatch path, called from PreTick() only when recipeBucketedDispatchEnabled_
    // is true. See its own definition (VulkanGraphApplication.cpp) for the full account.
    void RunRecipeBucketedDispatchPreTick();

    // R877 L3: generated catalogue dispatch over the existing per-recipe render
    // buckets. This remains a consumer-side Vulkan binding operation; the body
    // and output writer are kernel-generated.
    void RunGeneratedRenderSystemDispatchPreTick();
    std::string RecordGeneratedRenderSystemDispatch(VkCommandBuffer commandBuffer,
                                                    uint32_t frameIndex,
                                                    VkImageView outputView,
                                                    VkImage outputImage);

    // Raster-proxy B1 M4: per-frame push-constant feed for the occlusion-cull pass, called
    // from PreTick() only when b1OcclusionCullEnabled_ is true. Feeds LAST frame's
    // viewProj/cameraPos (the cull reprojects against last frame's depth) + the live
    // instance count, then stashes this frame's values for next frame.
    void RunB1OcclusionCullPreTick();

    // ====== Engine (AR#7) ======
    // EngineContext OWNS the core graph subsystems (registry, bus, graph, and the autonomous
    // CalibrationStore). The app keeps non-owning views named as before so the existing call
    // sites are unchanged; they point into engine_ and are valid for its lifetime.
    std::unique_ptr<Vixen::RenderGraph::EngineContext> engine_;
    std::unique_ptr<Vixen::Profiler::FrameCapture> frameCapture_;
    std::string pendingFrameCapturePath_;
    NodeTypeRegistry* nodeRegistry = nullptr;             // view: &engine_->Registry()
    RenderGraph* renderGraph = nullptr;                   // view: &engine_->Graph()
    Vixen::EventBus::MessageBus* messageBus = nullptr;    // view: &engine_->Bus()
    // Providers that failed their real context initialization during this Prepare() are skipped
    // when the graph is rebuilt for the next candidate.
    std::vector<std::string> upscalerInitializationFailures_;
    std::vector<RenderModuleProviderCandidate> upscalerCandidatesForCompile_;
    std::string selectedUpscalerProviderId_;
    bool selectedUpscalerHasRealContext_ = false;
    std::string selectedAntiAliasingProviderId_ = "none";
    // Set by the selected provider's context initialization during CompileRenderGraph; Prepare()
    // reads it to decide whether to fall back. Cleared before every graph build.
    std::optional<RenderModuleProviderInitializationResult> reportedUpscalerInitialization_;

    // ====== Application State ======
    uint32_t currentFrame;                           // Current frame index
    Vixen::Core::EngineTime time;                    // Time management
    bool graphCompiled;                              // Graph compilation state
    int width, height;                               // Window dimensions
    UpdateEnvironmentFlags updateEnvironmentFlags_{}; // Update() demo gates, captured at startup
    PresentationTarget presentationTarget_ = PresentationTarget::Window;
    RenderPathConfig renderPathConfig_{};

    // ====== Shutdown Management ======
    bool shutdownRequested = false;                  // User requested shutdown
    std::unordered_set<std::string> shutdownAcksPending;  // Systems that need to acknowledge
    bool deinitialized = false;                      // Prevent double DeInitialize

    // ====== Phase 0.4: Loop System ======
    uint32_t physicsLoopID = 0;                      // Physics loop at 60Hz
    uint32_t simLoopID = 0;                          // Logic loop for the embedded sim (fixed cadence)
    NodeHandle voxelGridNode_{};                     // dense debug-buffer node (still in graph; no longer the render source)
    NodeHandle bodyOctreeSceneNode_{};               // M-wire: sparse shell octree node (bindings 1/2/3/5/10)
    NodeHandle cameraNode_{};                        // Sparse-Mip ESVO LOD Inc1 M4c: live camera-state lookup for the residency trigger
    NodeHandle skyProjectionNode_{};                 // Tiered ESVO Inc1 M3: address-derived sky-point composite pass (stored for potential live lookup)

    // Tiered-ESVO Inc3 M8 Task 17: world positions of the two tier-crossing octants in the
    // true Earth-scale (childScale=2^-10/hop) demo (VIXEN_TIER_M8_EARTH_DEMO), set once at
    // scene-build time in BuildRenderGraph.cpp. The scripted zoom (VulkanGraphApplication.cpp)
    // reads these to retarget CameraNode::SetLookTargetForTest at the currently-active
    // crossing, since at 1024x-per-hop the two crossings cannot both be framed by a single
    // fixed look-at-body-center camera (see M6/M7's R-invariance findings) -- retargeting the
    // look direction at the crossing itself is the M8 capability this demo exercises.
    glm::vec3 m8EarthHop0OctantWorld_{0.0f};         // T0's marked leaf world center (T0->T1 crossing)
    glm::vec3 m8EarthHop1OctantWorld_{0.0f};         // T1's marked leaf world center (T1->T2 crossing)

    // Sampled Lighting Inc4 M4: DDGI leak-test gate (VIXEN_DDGI_LEAK_GATE_DEMO) scene
    // parameters set once at scene-build time in BuildRenderGraph.cpp, read every tick by
    // VulkanGraphApplication.cpp's readback hook to populate the DDGILeakGateDebug SSBO
    // (ProbeUpdate.comp binding 31) before each dispatch and to interpret the GPU-written
    // gatheredLuma result after readback.
    uint32_t  ddgiLeakGateNearProbeIndex_ = 0;   // flat probe index of the lit/near probe (irradiance source)
    uint32_t  ddgiLeakGateFarProbeIndex_  = 0;   // flat probe index of the occluded/far probe (performs the gather)
    glm::vec3 ddgiLeakGateFarShadingPos_{0.0f};  // world-space point on the far/occluded side the gather shades

    // Sampled Lighting Inc4 M6: edit-loop responsiveness gate (VIXEN_DDGI_EDIT_LOOP_DEMO) --
    // one-shot flag so the light-tree cut is flipped from empty (source "off") to the real,
    // stashed cut (g_ddgiEditLoopWorldCut) exactly once, at the configured tick.
    bool      ddgiEditLoopContentAdded_ = false;

    // Sparse-Mip ESVO LOD Inc1 M4c: last camera state the residency trigger was evaluated
    // against — change-detection only (avoids re-sorting/re-requesting every single frame
    // on a static camera); NOT part of the trigger formula itself (that's stateless, per
    // M4a/M4b). Default-constructed (all zero) so the FIRST Update() tick always evaluates
    // (a zero cameraPos/cameraDir "changed" trivially from any real camera state).
    glm::vec3 lastResidencyCheckCameraPos_{0.0f};
    glm::vec3 lastResidencyCheckCameraDir_{0.0f};
    float     lastResidencyCheckFovDegrees_ = 0.0f;
    bool      residencyTriggerEverEvaluated_ = false;

    // Sparse-Mip ESVO LOD Inc2 M3: whether the LAST residency re-check granted brick
    // residency to this BodyOctreeSceneNode's shared pool — the CPU-side occlusion
    // gate's "already brick-resident" input (Inc1 M4b's deferred spec: occlusion is
    // tested against trees resident BEFORE this frame's own re-decision, not against
    // whatever this frame is about to decide). Starts false (nothing resident pre-first-check).
    bool      lastResidencyGranted_ = false;
    // Lazy-Procedural-Delta-Baseline Inc0 M5: zero-bake procedural recipes, spliced into
    // BodyInstanceRayMarch.comp's evalRecipeField() switch by the compute-shader builder
    // lambda (BuildRenderGraph.cpp) every time it runs. Registration is independent of graph
    // compile state (v1: register-before-Compile, OR register-then-RecompileProceduralShader
    // for a live re-apply — see that method). NOT a NodeHandle-owned resource: the registry
    // itself has no GPU footprint; only its SPLICED TEXT (baked into the compute shader
    // source at build time) does. Kept as a real (not pointer) member for the same reason
    // perfCsvWriter_ above is -- always-valid, no null-check needed at any call site.
    Vixen::SVO::RecipeRegistry proceduralRecipes_;
    NodeHandle computeShaderLibNode_{};              // stored so RecompileProceduralShader can MarkNodeNeedsRecompile
    // Registered source families share the recipe registry and its live invalidation.
    std::vector<NodeHandle> proceduralShaderLibNodes_;
    bool lockstepProceduralRecompile_ = false;
    bool proceduralSwapPending_ = false;             // precompiles running; swap at the next update tick when done
    void MarkProceduralShaderLibsDirty();            // drain GPU, then mark the libraries for recompile
    void PollProceduralShaderSwap();                 // per update tick: swap when every precompile finished

    // Ready-fence state: an edit serial is covered only after analysis and the worker-side shader
    // swap have settled. The serial is then attached to the next submitted frame and published
    // when that frame's ordinary in-flight fence signals.
    struct PendingRecipePreviewFrame {
        VulkanDevice* device = nullptr;
        VkFence fence = VK_NULL_HANDLE;
        uint64_t serial = 0;
        uint64_t frame = 0;
    };
    uint64_t recipeEditSerial_ = 0;
    uint64_t recipeEditCoveredSerial_ = 0;
    uint64_t recipeCompilePendingSerial_ = 0;
    bool recipeCompileFailureForced_ = false;
    std::vector<PendingRecipePreviewFrame> pendingRecipePreviewFrames_;
    RecipePreviewFence recipePreviewFence_;
    std::atomic<uint64_t> recipePreviewFrame_{0};
    void AdvanceRecipeEditSerial();
    void PollRecipePreviewFences();
    void StampRecipePreviewFrame();
    void PublishRecipeCompileFailure();

    // RE8: bound/occupancy analysis of a runtime recipe edit runs on a worker. The registry holds a
    // provisional entry (old analysis fields) at once; the analysed entry is published on the frame
    // thread when ready, and the shader precompile starts only after the last publish.
    struct PendingRecipeAnalysis {
        uint64_t generation = 0;
        std::future<Vixen::SVO::RecipeRegistry::RecipeEntry> analysed;
    };
    std::unordered_map<uint32_t, PendingRecipeAnalysis> pendingRecipeAnalyses_;
    uint64_t recipeAnalysisGeneration_ = 0;
    bool recompileAfterAnalysis_ = false;
    Vixen::SVO::RecipeRegistry::RegisterResult SubmitRecipeMutation(
        uint32_t recipeId, Vixen::SVO::RecipeRegistry::RecipeEntry entry, bool replace);
    void RegisterRecipeContent(uint32_t recipeId, const Vixen::SVO::RecipeRegistry::RecipeEntry& entry);
    void PublishReadyRecipeAnalyses(bool wait);      // frame thread: apply finished analyses
    void StartProceduralPrecompile();

    // Recipe-Live-App-Bucketed-Dispatch Inc4 M3: live orchestration state for the opt-in
    // VIXEN_RECIPE_BUCKETED_DISPATCH gate. Node handles are default-constructed/invalid when
    // the flag is unset (BuildRenderGraph.cpp never creates these nodes in that case) --
    // PreTick's orchestration hook (VulkanGraphApplication.cpp) checks
    // recipeBucketedDispatchEnabled_ FIRST and is a complete no-op when false, so touching an
    // invalid NodeHandle never happens on the default path.
    // Matches shaders/RecipeInstanceBucketing.comp's own push-constant caps exactly -- BOTH
    // BuildRenderGraph.cpp (SSBO sizing) and VulkanGraphApplication.cpp's PreTick (per-frame
    // orchestration/readback indexing) must agree on these, so they're declared once here
    // rather than duplicated as file-local constants in each .cpp.
    static constexpr uint32_t kRecipeBucketingMaxBuckets = 256;
    static constexpr uint32_t kRecipeBucketingMaxMembersPerBucket = 64;
    // Inc2 M3's own placeholder hotness threshold (test_recipe_multi_bucket_compositing.cpp) --
    // NOT tuned/benchmarked, explicitly a stand-in for a future real usage-history tracker (see
    // that test file's own comment) -- reused here verbatim rather than inventing a second
    // placeholder policy for the same not-yet-real decision.
    static constexpr uint32_t kRecipeBucketingHotnessThreshold = 4;

    bool recipeBucketedDispatchEnabled_ = false;
    NodeHandle renderSystemDispatch_{};
    NodeHandle recipeBucketCountBuffer_{};
    NodeHandle recipeBucketIndicesBuffer_{};
    NodeHandle recipeBucketCoverageMinXBuffer_{};
    NodeHandle recipeBucketCoverageMinYBuffer_{};
    NodeHandle recipeBucketCoverageMaxXBuffer_{};
    NodeHandle recipeBucketCoverageMaxYBuffer_{};
    NodeHandle recipeBucketIndirectCommandBuffer_{};
    // Load-Tier Contract M2 (precision tier): the precision sub-bucket pair, additive to the
    // recipe-only bucket above (bindings 9-10, RecipeInstanceBucketing.comp).
    NodeHandle recipePrecisionBucketCountBuffer_{};
    NodeHandle recipePrecisionBucketIndicesBuffer_{};
    NodeHandle recipeBoundSphereBuffer_{};
    NodeHandle recipeBucketMetaBuffer_{};
    NodeHandle recipeSpecializedDispatch_{};
    NodeHandle recipeBucketingViewProjConstant_{};  // ConstantNode PreTick refreshes every frame (see .cpp)
    NodeHandle instanceSkipMaskBuffer_{};             // Inc4 M1's placeholder buffer, populated live by PreTick when Inc4 M3's flag is set

    // Raster-proxy B1 M4 (VIXEN_B1_OCCLUSION_CULL): occlusion-probe chain state. PreTick feeds
    // the cull's push constants ONE-FRAME-DELAYED (the cull reprojects against last frame's
    // depth, so it needs last frame's camera) plus the live instance count; complete no-op when
    // the flag is unset (handles stay invalid, guarded like the bucketing path above).
    bool b1OcclusionCullEnabled_ = false;

    // Semantic-wiring S3 sub-slice 2: hazard census over the synthesized
    // stages (filled at their synthesis sites in BuildRenderGraph). OBSERVER
    // only — VIXEN_SDI_HAZARD_REPORT=1 diffs derived edges against the baked
    // FrameSyncSchedule after compile; never feeds the graph.
    Vixen::RenderGraph::SdiHazardCensus sdiHazardCensus_;
    NodeHandle b1CullPrevViewProjConstant_{};
    NodeHandle b1CullPrevCamPosConstant_{};
    NodeHandle b1CullDimsConstant_{};
    glm::mat4 b1PrevViewProj_{1.0f};
    glm::vec3 b1PrevCamPos_{0.0f};
    uint32_t b1SrcWidth_ = 0;    // depth/tile extents fixed at graph build (render-scale applied)
    uint32_t b1SrcHeight_ = 0;

    // Per-recipeId compiled specialized pipeline cache (Inc4 M3): avoids recompiling the same
    // recipe's shader every frame it stays hot. Key = recipeId; value = the compiled
    // VkPipeline/VkPipelineLayout/VkDescriptorSet triple (owned here, outliving any single
    // frame) plus the VkShaderModule/VkDescriptorPool/VkDescriptorSetLayout needed to destroy
    // it cleanly at shutdown. Populated by PreTick's orchestration hook on first promotion of
    // a given recipeId; never evicted this milestone (GPU-LRU eviction is explicitly deferred
    // to a future increment per the plan doc's own scope boundary).
    struct SpecializedRecipePipeline {
        VkShaderModule        shaderModule = VK_NULL_HANDLE;
        VkDescriptorSetLayout descriptorSetLayout = VK_NULL_HANDLE;
        VkDescriptorPool      descriptorPool = VK_NULL_HANDLE;
        VkDescriptorSet       descriptorSet = VK_NULL_HANDLE;
        std::vector<VkDescriptorSet> descriptorSets; // one immutable set per frame-in-flight slot
        VkPipelineLayout      pipelineLayout = VK_NULL_HANDLE;
        VkPipeline            pipeline = VK_NULL_HANDLE;
        uint32_t tileOriginOffset = 0;
        uint32_t pushSize = 0;

        VkDescriptorSet DescriptorSetForFrame(uint32_t frameIndex) const {
            if (!descriptorSets.empty()) return descriptorSets[frameIndex % descriptorSets.size()];
            return descriptorSet;
        }
    };
    std::unordered_map<uint32_t, SpecializedRecipePipeline> recipeSpecializedPipelineCache_;

    // Row A: CashSystem's generation-keyed canonical snapshot plus persistent dirty-range state per
    // frame slot. A slot reused with the same generation performs zero writes; a slot catching up
    // after rotation consumes the ranges it retained until publication succeeds.
    std::shared_ptr<const CashSystem::RecipeBucketSnapshot> recipeBucketLastSnapshot_;
    std::vector<CashSystem::RecipeBucketFrameState> recipeBucketFrameStates_;
    std::vector<uint32_t> recipeBucketLastInstanceRecipes_;
    uint64_t recipeBucketInstanceGeneration_ = 0;
    VkBuffer recipeBucketLastSkipMaskBuffer_ = VK_NULL_HANDLE;
    VkBuffer recipeBucketLastBoundSphereBuffer_ = VK_NULL_HANDLE;
    VkBuffer recipeBucketLastMetaBuffer_ = VK_NULL_HANDLE;
    // W2c (wavefront epoch, VIXEN_BUCKETED_SHADE opt-in, requires the bucketed-dispatch
    // flag): per-recipe MATERIAL (bucket-shade) kernels — the W2b identity skeleton
    // grown into the real traversal/shade split. The march kernels compile LEAN (no
    // gradient taps) and each hot recipeId gets a specialized shade pipeline
    // (EmitSpecializedRecipeShadeShader), queued on the SAME
    // recipe_specialized_dispatch node AFTER the march passes (autoBarriers_
    // serializes same-HitRecord passes — ordering inherited, zero graph changes).
    bool bucketedShadeEnabled_ = false;
    std::unordered_map<uint32_t, SpecializedRecipePipeline> bucketShadePipelineCache_;
    // R877 L3: one generated catalogue dispatch pipeline. Its descriptor rows
    // are populated from RenderSystemProviderTable and selected per recipe
    // bucket; no consumer-side system switch or instruction walk.
    bool renderSystemPipelineReady_ = false;
    SpecializedRecipePipeline renderSystemPipeline_;
    std::vector<uint32_t> generatedRenderSystemRecipeIds_;
    uint32_t generatedRenderSystemIndex_ = 0;
    uint32_t generatedRenderSystemWidth_ = 0;
    uint32_t generatedRenderSystemHeight_ = 0;
    glm::vec3 generatedRenderSystemCameraPosition_{};
    glm::vec3 generatedRenderSystemCameraDirection_{0.0f, 0.0f, -1.0f};
    // W3b (wavefront epoch, hit_accumulation_settings.enabled opt-in): the (recipeId, cell@mip)
    // accumulation pass. Capacity MUST equal HitAccumulationCommon.glsl's
    // kHitAccumTableCapacity (sync comment there; the diag readback's occupancy
    // scan catches a mismatch loudly, not silently). Entry stride = 12 words.
    static constexpr uint32_t kHitAccumTableCapacity   = 65536u;
    static constexpr uint32_t kHitAccumEntryBytes      = 56u;  // 14 words (two-word key rev 2 + W3c-2 repInstIdx)
    static constexpr float    kHitAccumDetailSize0     = 0.5f;  // engagement threshold (world units at mip 0)
    // R859: the render settings revision the current graph was built from. A later apply of a settings
    // record (Vixen::RenderGraph::ApplyRenderSettingsRecord) is picked up at the next frame boundary
    // (PreTick) by rebuilding the graph, the same teardown/rebuild Prepare() uses for a provider retry.
    uint64_t builtRenderSettingsRevision_ = 0;
    bool hitAccumEnabled_ = false;
    bool hitAccumResolveEnabled_ = false;      // W3c-2: hit_accumulation_settings.resolve (requires hit_accumulation_settings.enabled)
    float hitAccumDetailSize0_ = kHitAccumDetailSize0;  // resolved (env-overridable) engagement threshold
    float hitAccumTemporalAlpha_ = 0.25f;      // W3c-3: cell-radiance EMA alpha (hit_accumulation_settings.temporal_alpha; 1 = off)
    bool hitAccumLeanEnabled_ = false;         // W-LEAN L1: hit_accumulation_settings.lean (requires RESOLVE) — skip per-pixel traces for w==1 pixels
    NodeHandle hitAccumParamsBuffer_{};        // 48-byte host-written per-frame params (epoch/cone/detail/camera; W3c-1)
    NodeHandle hitAccumCellRadianceBuffer_{};  // W3c-2: vec4 per table slot (the cell shade's output)
    uint32_t hitAccumFrameEpoch_ = 0;
    // W3b diag (VIXEN_HIT_ACCUM_PROBE_LOG): runs at SHUTDOWN, after the last
    // frame — an in-loop readback races the flight ring (waitIdle also waits
    // the NEXT frame's already-submitted CLEAR, so the map reads a zeroed
    // table; found live at the rev-2 gate: CPU 36826 vs GPU 0).
    // sampleFrame: the frame number this call is happening at (frameCounter_'s
    // value), threaded through purely for the [HitAccumDiag] print — B2
    // determinism slice (see the plan ledger's "Batch 6 result"). 0 = the
    // shutdown call site (unlabeled, matches the pre-existing print exactly).
    void RunHitAccumDiagReadback(uint64_t sampleFrame = 0);
    // HDR2: opt-in observation only; the GPU meter remains the authoritative metering path.
    void RunHdrMeterDebugReadback();
    // B2 determinism slice: VIXEN_HIT_ACCUM_DIAG_FRAME=<n> samples the SAME
    // readback mid-run, right after frame n's vkDeviceWaitIdle-equivalent
    // settle point (PostTick, every tick unconditionally), instead of at
    // shutdown. Frame count is already exact (VulkanApplicationBase::Tick is
    // a hard integer loop, not wall-clock-gated) -- fixing the SAMPLE POINT
    // to a specific frame number makes repeat boots compare apples to apples
    // even if a boot's real-world pacing differs. 0 = disabled (env unset).
    uint64_t hitAccumDiagFrame_ = 0;
    bool hitAccumDiagFrameFired_ = false;  // one-shot latch (PostTick runs every tick)
    // B2 third layer (batch-24): a fixed FRAME still doesn't pin a fixed EPOCH --
    // PostTick fires with up to MAX_FRAMES_IN_FLIGHT-1 unretired frames whose
    // PreTicks already ++'d hitAccumFrameEpoch_ past the sampled frame's value.
    // Capture the epoch AT PreTick, the instant it's assigned to the target frame
    // (frameCounter_+1 == hitAccumDiagFrame_), and scan for THAT captured value --
    // then defer the actual readback trigger by MAX_FRAMES_IN_FLIGHT frames so
    // every frame sharing that epoch's ring slot has retired (vkDeviceWaitIdle
    // alone doesn't order writes from frames still in flight at the sample point).
    uint32_t diagSampledEpoch_ = 0;
    NodeHandle hitAccumTableBuffer_{};     // mapped by the VIXEN_HIT_ACCUM_PROBE_LOG diag readback

    // C0/C1: photon behavior is owned by RenderGraph photon nodes.  The app
    // retains only composition handles so its lifecycle hooks can invoke the
    // node-owned frame publisher and optional diagnostic readback.
    NodeHandle photonCellParamsBuffer_{};
    NodeHandle photonCellTableBuffer_{};
    void RunPhotonCellDiagReadback(uint64_t sampleFrame = 0);
    void WritePhotonCellDebugViews(uint64_t sampleFrame);

    NodeHandle windowNode_{};                        // stored so GetWindowHandle() can query the WindowNode live
    NodeHandle inputNode_{};                         // stored so Update() can drain InputNode's event queue live (input-rework slice 1)
    NodeHandle offscreenTargetNode_{};               // selected graph target used by the public PNG readback path
    NodeHandle offscreenDeviceNode_{};               // device paired with offscreenTargetNode_
    NodeHandle uiRenderNode_{};                      // stored so GetUiRenderNode() can query the composite UI node live
    NodeHandle uiSelectionProviderNode_{};           // stored so GetUiSelectionProviderNode() can drain HUD clicks live

    // View Contract Inc-2: the app's native IView, set on the UI node via SetView (BuildRenderGraph).
    // Owned here (not by the node) — the node only holds a non-owning aliased shared_ptr, since
    // hudView_ (a VulkanGraphApplication member) already outlives the graph it is wired into.
    // Raw pointer, NOT std::unique_ptr<HudView> -- this header only forward-declares HudView (see
    // above), and std::unique_ptr's implicit destructor needs the complete type at the point it is
    // itself instantiated (this class's own destructor, defined in the gaia-touching
    // VulkanGraphApplication.cpp) -- an incomplete-type-delete compile error. Constructed via
    // MakeHudView() (ctor) and destroyed via DestroyHudView() (dtor), both HudViewBridge.h seams
    // whose bodies live in HudViewBridge.cpp, the one gaia-free TU where HudView is complete.
    Vixen::App::HudView* hudView_ = nullptr;

    // Step-6 M-ui: the building-inspector view, mounted as a SECOND document on the composite UI node
    // through its panel declaration (R766, DeclarePanels). Owned here (raw pointer, same
    // incomplete-type/ODR reason as hudView_); the mount stores a borrowed pointer.
    Vixen::App::BuildingInspectorView* buildingInspectorView_ = nullptr;

    // R766: the panel dock. Declared panels are mounted on the composite UI node in BuildRenderGraph;
    // Update() re-places them when the layout or window size changes.
    std::unique_ptr<Vixen::RenderGraph::PanelDockHost> panelDock_ = std::make_unique<Vixen::RenderGraph::PanelDockHost>();

    // Inc1 M4 Task 6b: perf-CSV recorder. The type is empty when the benchmark keyword is
    // off, so normal builds have no CSV state or environment read.
    PerfCsvWriter perfCsvWriter_;
    // Render-path modules publish their timed passes through the module build contract, so the
    // per-frame recorder never looks up a module's private graph members by name.
    struct UpscalerPassMetric {
        std::string columnName;
        Vixen::RenderGraph::NodeHandle node;
    };
    std::vector<UpscalerPassMetric> upscalerPerfPasses_;
    // The vixen: composition's generated GPU systems (BuildRenderGraph); each stage is a perf column.
    Vixen::RenderGraph::GeneratedSystemStages generatedSystems_;
#if UNDERSET_NATIVE_BENCHMARK
    std::chrono::steady_clock::time_point lastPostTickTime_ = std::chrono::steady_clock::now();
#endif

    // Task 5: scripted HUD-inject + byte-exact capture harness (modelled on the capture harness the editor used before its
    // AppFlow channel replaced its env script (R468.4) — this app has no subclass, so it
    // attaches directly here). All zero-cost/inert when VIXEN_HUD_* env vars are unset.
    long hudUpdateTick_ = 0;               // local tick counter, independent of other counters in Update()
    bool hudScriptParsed_ = false;         // guards the one-time env parse in PreTick()
    std::vector<std::pair<long, char>> hudScript_;  // (frame, 'A'|'B') parsed from VIXEN_HUD_SCRIPT
    std::vector<long> hudCaptureFrames_;   // parsed from VIXEN_HUD_CAPTURE_FRAMES
    std::string hudCaptureDir_ = Vixen::ProcessTemporaryDirectory("main").string();

    // Captures main_swapchain including the HUD composite for the base app's Update() harness.
    bool CaptureHudFrameToPng(const std::string& path, std::string& err);
    void PollPendingCaptures();
    std::shared_ptr<Vixen::RenderGraph::Debug::PendingRenderTargetPngCapture> pendingHudCapture_;
    std::string pendingHudCapturePath_;
    struct PendingOffscreenCapture {
        std::shared_ptr<Vixen::RenderGraph::Debug::PendingRenderTargetPngCapture> request;
        std::string path;
    };
    std::vector<PendingOffscreenCapture> pendingOffscreenCaptures_;

    // NOTE: Command buffers, semaphores, and all Vulkan resources
    // are managed by the render graph nodes, not the application

public:
    // --- Embedded-sim driver seams (host-driven; VIXEN-agnostic) -----------------------------------
    // True when the SimLoop's fixed timestep is due this frame; outDt = that fixed timestep (seconds).
    bool ShouldStepLogic(double& outDt);
    // Mark the dense voxel scene for regeneration (kept for legacy/demo callers; not called by the
    // body render path post M-wire — bodies are pushed via SetBodyInstances instead).
    void MarkVoxelSceneDirty();
    // M-wire: push the current per-body instance list into BodyOctreeSceneNode so it re-uploads the
    // SSBO on the next compile tick. Replaces the StarSystemGenerator + MarkVoxelSceneDirty flow.
    void SetBodyInstances(std::vector<Vixen::SVO::BodyInstanceGpu> instances);
    // RE5: update only the listed rows of the staged instance list (parameter/transform/material
    // edits). Returns false when the rows do not fit the staged list; the caller then uses
    // SetBodyInstances. The TLAS epoch moves only when a row's geometry (transform/provider) changed.
    // Diagnostic: the RT-query TLAS instance epoch (moves once per requested TLAS rebuild).
    uint64_t BodyInstanceEpoch() const;
    bool UpdateBodyInstanceRows(std::span<const Vixen::SVO::BodyInstanceRowDelta> rows);
    // Instances the host last asked for / the march loop actually iterates (0 when the body node is
    // absent). The loop count is the requested count after the paired stream-capacity clamp.
    int32_t RequestedBodyInstanceCount() const;
    int32_t MarchedBodyInstanceCount() const;
    // R802.1 external scene seam: drive the existing ray-march camera from a facade camera row.
    void SetSessionCamera(glm::vec3 eye, glm::vec3 target, glm::vec3 up, float verticalFov);
    // Spec B I3/Task 6 (= main's I4.1 passthrough — both lines converged on this API): push a
    // boot-baked recipe pool (RecipeBootIngest -> BakeRegistryToPool) into BodyOctreeSceneNode,
    // which then serves octree slots 0..N-1 for the render_recipe blob ids the bridge resolves in
    // ToBodyInstanceGpu. Mirrors SetBodyInstances above — same live GetInstance lookup, same
    // null-guard; a host that owns document/recipe authoring (e.g. vixen_editor) uses this to
    // swap the render source without hand-rolling a NodeTypeRegistry lookup.
    void SetRecipePool(Vixen::SVO::ConcatenatedOctrees pool);
    void SetRecipePoolProducer(std::function<Vixen::SVO::ConcatenatedOctrees()> producer);
    // Push the pack-owned material SSBO without rebuilding any shader pipeline. The node
    // replaces the persistent binding at its next Execute safe point.
    void SetMaterialTable(std::vector<std::uint8_t> tableBytes);
    // Lazy-Procedural-Delta-Baseline Inc0 M5 Task 11: register a zero-bake procedural recipe
    // by id. Fills any unset bounds/occupancy metadata through the kernel recipe analysis
    // service before registering. Safe to call BEFORE the graph's first
    // Compile() (the common case -- the shader builder lambda reads proceduralRecipes_ live
    // when it runs) OR AFTER (a live scene addition) -- in the latter case the caller MUST
    // also call RecompileProceduralShader() to force the spliced source to regenerate and the
    // pipeline to rebuild; registering alone does not retroactively touch an already-built
    // pipeline. Returns the registry's own RegisterResult (Ok / DuplicateId / BadOpCode / ...).
    Vixen::SVO::RecipeRegistry::RegisterResult RegisterProceduralRecipe(
        uint32_t recipeId, Vixen::SVO::RecipeRegistry::RecipeEntry entry);
    // The registry the shader builders read: the entries as registered (bounds, occupancy grid,
    // glyph rows). Read-only; diagnostics replay a ray on the CPU against the same data.
    const Vixen::SVO::RecipeRegistry& ProceduralRecipes() const { return proceduralRecipes_; }
    // R860 RL0: registers a recipe's derived shells (digest-keyed, registry-allocated keys) and
    // records them as its LOD variants. Called after the recipe registered, when a shell tolerance is set.
    void RegisterDerivedShells(uint32_t recipeId, const Vixen::SVO::RecipeRegistry::RecipeEntry& recipe);
    // Replaces a registered program under the same id; callers must recompile the procedural
    // shader after a successful bytecode change. Runtime parameter edits stay in recipeParams.
    Vixen::SVO::RecipeRegistry::RegisterResult ReplaceProceduralRecipe(
        uint32_t recipeId, Vixen::SVO::RecipeRegistry::RecipeEntry entry);
    // Refreshes the generated recipe tape SSBO after a material-only edit. This path deliberately
    // does not mark any shader library dirty: MaterialRef data is runtime operand data.
    void RefreshProceduralRecipeOperands();
    // Forces BodyInstanceRayMarch.comp to be re-spliced from the CURRENT proceduralRecipes_
    // contents and recompiled (MarkNodeNeedsRecompile on the stored compute_shader_lib node
    // handle). No-op (logs a warning) if the graph hasn't been compiled yet -- there is
    // nothing to mark dirty before the first Compile(), which will pick up whatever is
    // registered at that point anyway.
    // The shader compile runs OFF the frame thread: the call starts the compile of every procedural
    // shader library on worker threads (filling the shader cache) and returns; the old pipelines
    // keep rendering. The first update tick after all compiles have finished marks the libraries
    // dirty and the graph rebuilds them in one frame-boundary swap (a cache hit). A capture request
    // (CaptureFrameToPng and friends) first completes a pending swap, so captures are deterministic.
    void RecompileProceduralShader();
    // Finishes a pending procedural shader swap now (waits for the compiles, swaps, recompiles).
    // No-op when none is pending. Capture entry points call it; hosts may too.
    void FlushProceduralShaderSwap();
    // Lockstep: RecompileProceduralShader waits for the compile and marks the libraries dirty at once,
    // so the swap lands on a fixed frame (the pre-async behaviour). For deterministic captures/replays.
    void SetLockstepProceduralRecompile(bool lockstep) { lockstepProceduralRecompile_ = lockstep; }
    // True while an off-thread procedural shader compile is running and its swap has not happened yet.
    [[nodiscard]] bool IsProceduralShaderSwapPending() const { return proceduralSwapPending_; }
    // Ready-fence channel API. Wait is bounded and may be called by non-frame hosts; the editor
    // channel itself uses the same serial as a non-blocking request so it never stalls rendering.
    [[nodiscard]] uint64_t RecipeEditSerial() const noexcept { return recipeEditSerial_; }
    [[nodiscard]] uint64_t RecipePreviewSerial() const noexcept { return recipePreviewFence_.PublishedSerial(); }
    [[nodiscard]] uint64_t RecipePreviewFrame() const noexcept {
        return recipePreviewFrame_.load(std::memory_order_acquire);
    }
    [[nodiscard]] bool WaitRecipePreview(uint64_t serial, std::chrono::milliseconds timeout) const {
        return recipePreviewFence_.Wait(serial, timeout);
    }
    [[nodiscard]] bool RecipePreviewSucceeded(uint64_t serial) const noexcept {
        return recipePreviewFence_.Succeeded(serial);
    }
    // Editor Brick-Residency Fix: forwards to BodyOctreeSceneNode::RequestBrickResidency (stash-only,
    // dirty-flag pattern -- safe to call any time, including right after SetRecipePool/SetBodyInstances;
    // ExecuteImpl performs the actual upload next frame). Mirrors SetRecipePool's passthrough above --
    // same live GetInstance lookup, same null-guard. A host that needs its body unconditionally
    // resident (e.g. vixen_editor's single always-in-view document body) calls this instead of
    // relying on UpdateBodySceneResidency's camera-driven heuristic.
    void RequestBodyBrickResidency(bool resident);
    // Host-facing HUD push: forwards into the app-owned HudView (hudView_, bound as the composite UI
    // node's primary document through the "hud" panel declaration). Replaces the pre-Inc-2 host call
    // UIRenderNode::SetHudView — the projection now lives on HudView, which this app owns, so hosts
    // push through the app instead of the node. No-op before Prepare() (hudView_ wired but the UI
    // node absent on no-composite-UI graphs is fine — the view just holds the latest push).
    void PushHudView(int tick, int bodyCount, int activeLens, int activeLensCount,
                     std::span<const Vixen::App::HudFactionIn> factions,
                     std::span<const Vixen::App::HudEventIn> events);
    // T1 inspect: forward the selected-entity detail to the HUD (see PushHudView's bridge rationale).
    // The trailing diplomacy fields (maxGrievance/strength/topRelName/topRelSig) are RESTORED detail.
    void PushHudInspect(bool selected, const char* name, const char* cause,
                        float maxGrievance = 0.0f, float strength = 0.0f,
                        const char* topRelName = nullptr, float topRelSig = 0.0f);
    // Step-6 M-ui: push the selected building's three-channel data into the mounted building-inspector
    // fragment (same bridge rationale as PushHudView). No-op before Prepare() / when nothing is mounted.
    void PushBuildingInspector(const Vixen::App::BuildingInspectorIn& in);
    // Host sim-speed readout: forward the current speed multiplier to the HUD clock line (same bridge
    // rationale as PushHudView). The host reads it from ut_speed each frame.
    void PushHudSpeed(double speed);
    // Expose the GLFW window handle so the host can poll input (e.g. Space/period for pause/step).
    // Queries the WindowNode LIVE each call (the node owns the window post-de-own refactor + persists
    // across recompiles) — no cached handle, so no dangling-pointer window-capture bug.
    GLFWwindow* GetWindowHandle() const;
    // Window (and therefore swapchain) aspect, width / height, for hosts that frame content before the graph compiles.
    float GetWindowAspect() const { return height > 0 ? static_cast<float>(width) / static_cast<float>(height) : 1.0f; }
    // Expose the composite HUD node so the host can push live sim data (SetHudData) each frame. LIVE
    // lookup (like GetWindowHandle) — the node persists across recompiles; returns nullptr if unset
    // (e.g. the VIXEN_UI_DEMO path, which has no composite UI node).
    Vixen::RenderGraph::UIRenderNode* GetUiRenderNode() const;
    // Expose the UI selection provider node so the host can drain HUD clicks (DrainClickedElementId) each
    // frame and forward the clicked element id into the feedback slice. LIVE lookup (like GetUiRenderNode);
    // returns nullptr if unset (e.g. a graph without the selection provider).
    Vixen::RenderGraph::UISelectionProviderNode* GetUiSelectionProviderNode() const;

    // M4b: queue the swapchain image just presented for a next-frame PNG result. Call AFTER a
    // Render() call (so a real presented frame exists). The request is retired and encoded from
    // PostTick; a true return means the owner accepted the request, not that the file is complete.
    bool CaptureFrameToPng(const std::string& path);
    // Offscreen captures use the same next-frame contract and may queue more than one path from
    // a single rendered frame; completion is drained from PostTick.
    bool CaptureOffscreenFrameToPng(const std::string& path, std::string& err);

    // M4b-fix (capture-on-aborted-frame): true only when main_swapchain currently holds a VALID
    // acquired image (currentImageIndex in range). A frame that was aborted mid-flight — e.g. a
    // swapchain recreation from the WSL launch focus toggle — leaves currentImageIndex == UINT32_MAX,
    // and CaptureFrameToPng on that frame fails deep inside FrameCapture ("Image index out of range").
    // The host polls this so it captures on a good frame instead of blindly at frame N. Returns false
    // if the swapchain node/vars aren't ready yet.
    bool SwapchainImageIsValid() const;
};
