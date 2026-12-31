#pragma once
// EditorApplication — Inc1 vixen_editor: loads a VoxelDocument, live-renders it through
// the shared body-octree/recipe and virtual-provider paths, and supports rule editing
// (UI selector -> headless document operation -> preview refresh) plus save/reopen. Reuses VulkanGraphApplication's
// whole graph (window, body-octree scene, UI composite HUD) unmodified; BuildRenderGraph
// calls the base implementation (which mounts the editor's declared panels, R766), and the one
// default body instance is replaced by a procedural instance using the document's registered
// bytecode and the same input snapshot consumed by the CPU bake.
//
// Inc-4 reframe (design D10/D15, R5): the editor is a PURE CONSUMER of the AppFlow registry
// -- it names zero triggers/actions in code. It registers one self-contained handler per
// action (each handler decides for itself whether to go through Stack() (undoable), a
// service, or a bare side effect -- the framework knows none of this) and dispatches
// exclusively via rt_.DispatchBySelector()/DispatchByKey(): UI clicks resolve through
// DispatchBySelector(clickedId); keys resolve through DispatchByKey via KeyMap.h's
// GLFW-keycode -> KeyId map. Update() drains the UI selection provider's clicked-element-id
// each frame (S4 pattern, DrainClickedElementId) and re-flattens/re-uploads on the next tick
// after a toggle (mirrors BodyOctreeSceneNode::SetRecipePool's post-Compile dirty-flag/
// in-Execute re-materialize — no MarkNeedsRecompile).
#include "VulkanGraphApplication.h"
#include "EditorDocumentModel.h"
#include "EditorDocumentFraming.h"
#include "RuntimeMaterialTable.h"
#include "PackRecipeSource.h"
#include "AppFlowChannel.h"
#include "KeyMap.h"
#include <glm/vec3.hpp>
#include "AppFlowReadback.h"
#include "AppFlowRuntime.h"
#include "AppFlowBlobFile.h"
#include "RuntimeCachePaths.h"
#include "KernelDispatch/TaskExecutor.h"
#include "GaiaLayerViewDataProvider.h"  // Inc-B: Gaia-backed IViewDataProvider (was LayerControllerViewDataProvider)
#include "ViewReconcileNode.h"         // Inc-B: per-frame .changed<LayerMask>() reconcile
#include "EditorLayersViewBridge.h"  // Inc-A2: gaia/robin_hood ODR isolation seam -- see its file header
#include <Logger.h>
#include <nlohmann/json_fwd.hpp>

#include <memory>
#include <array>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <future>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>
#include <optional>

// Forward-declared only -- see EditorLayersViewBridge.h's file header for why this TU (which
// transitively sees gaia.h via Recipe/RecipeBaker.h below) never includes EditorLayersView.h itself.
namespace Vixen::App { class EditorLayersView; }
namespace Vixen::RenderGraph { class CameraNode; }
namespace Vixen::RenderGraph::Debug { struct PendingRenderTargetPngCapture; }

// A read-only projection of the material-id output captured during the latest stored bake.
// Keeping the counts beside the bake result means the Outputs row is measured from the same
// VRC1-side data that drives the stored instance, rather than from authored references or a
// second approximation. `revision` is the accepted document revision, not the internal request
// token used to discard an older worker result.
struct EditorMaterialCoverageSnapshot {
    std::unordered_map<uint32_t, uint64_t> counts;
    std::unordered_map<uint32_t, std::string> layerSources;
    uint64_t totalSurfaceSamples = 0;
    uint64_t revision = 0;
    bool stale = false;
};

class EditorApplication : public VulkanGraphApplication {
public:
    // documentPath: .vxd to load. Empty = caller must call LoadDocument() before Prepare().
    explicit EditorApplication(std::string documentPath);
    // Explicit (not defaulted): layersView_ is a raw pointer to a forward-declared-only
    // EditorLayersView (see EditorLayersViewBridge.h) -- the destructor body must call
    // DestroyEditorLayersView() through a complete-type call site, defined in
    // EditorApplication.cpp, not implicitly generated here where the type is incomplete.
    ~EditorApplication() override;

    void BuildRenderGraph() override;
    bool ForceProceduralMaterialVariant() const override { return true; }
    void DeInitialize() override;  // frees the channel's readback ring before the device goes
    void PreTick() override;   // attaches the event bus; parses the capture-fixture env once
    void Update() override;
    void PostTick() override;  // captures scripted frames after this tick's Render()

    // Loads (or reloads) the document. Must be called before Prepare()/BuildRenderGraph()
    // for the initial load; safe to no-op-check via LastError() on failure.
    bool LoadDocument(const std::string& path);

    // R765: browse a pack's render-recipe documents. packRoot holds manifest.utdl; schemaPath is the
    // generated pack schema (schemas.json) that declares the render_recipe asset directory/extension.
    bool ConfigurePack(const std::string& packRoot, const std::string& schemaPath);
    const Vixen::Editor::PackRecipeSource& Pack() const { return pack_; }
    // The id of the open pack recipe, empty when the editor edits a loose file.
    const std::string& OpenRecipeId() const { return openRecipeId_; }
    // Opens a listed pack recipe: loads its layered document, resets undo history, refreshes the view
    // and reframes the camera. Called before Prepare() for the first document, and from Update() for an
    // OpenRecipe action (deferred out of the AppFlow dispatch that requested it).
    bool OpenPackRecipe(const std::string& recipeId);

    // Reconstructs the document from the headless model's current state. A pack recipe is written back
    // into the pack (its layered document, replaced atomically); a loose file is written to
    // "<input-path-without-extension>.edited.vxd". Returns false (see LastEditorError()) on failure.
    bool SaveDocument();
    // Saves the open document as a new recipe of the open pack, and opens that recipe. The recipe that was open keeps
    // its last saved text.
    bool SaveRecipeAs(const std::string& name);
    bool ReopenSavedDocument();

    const Vixen::Editor::EditorDocumentModel& DocumentModel() const { return doc_; }
    const std::string& LastEditorError() const { return lastEditorError_; }
    // True until a frame has taken the result, also when the work itself has ended.
    bool IsTextSaveRunning() const { return textSave_.valid(); }
    bool IsTextCompileRunning() const { return textCompile_.valid(); }
    // Whether a picture that was asked for through the channel is still being made or sent.
    [[nodiscard]] bool IsReadbackRunning() const {
        return !channelReadbacks_.empty() || (appFlowChannel_ && appFlowChannel_->HasUnsentAnswer());
    }

    // Captures one document revision and effective-parameter snapshot, bakes that entry into a
    // fresh CPU pool, and updates the shared virtual recipe instance. Returns false
    // (lastEditorError_ set) on flatten, registry, or bake failure.
    bool ApplyDocumentToScene(bool reframeCamera = false);

    const Vixen::Editor::DocumentBakeSnapshot& LastBakeSnapshot() const { return lastBakeSnapshot_; }
    const std::vector<float>& LastPreviewParameterValues() const { return lastPreviewParameterValues_; }

    // Editor Brick-Residency Fix (2026-07): the editor's one document body is the object being
    // directly edited and is always in view — it must render the fine SDF march (where the layer
    // mask lives), not the mask-invariant coarse mip-fallback the main app's camera-driven
    // heuristic would otherwise leave it on for a static session. Opts the body out of
    // VulkanGraphApplication::UpdateBodySceneResidency entirely (see ApplyDocumentToScene, which
    // grants residency unconditionally instead).
    bool SkipResidencyHeuristic() const override { return true; }

    // Escape only ever cancels here: one press too many must not close a document with unsaved edits.
    bool EscapeQuits() const override { return false; }
    bool MayCloseWindow() override { return MayDiscardChanges("close the window"); }

    // R766/R765: the editor's own panels in the three-region layout — outliner and layers (left),
    // inspector (right), status line (bottom) — all bound to the EditorLayers View. No game HUD or
    // building inspector is declared, so neither is mounted. The layout persists as "editor".
    void DeclarePanels(Vixen::RenderGraph::PanelDock& dock) override;
    std::string PanelLayoutName() const override { return "editor"; }

    // Reads the current completed scene image to PNG. Call after Render() so it contains the
    // scene output before the HUD covers part of the viewport. Scripted captures are scheduled
    // in Update() and performed in PostTick().
    bool CaptureFrameToPng(const std::string& path, std::string& err);

private:
    std::optional<std::string> HandleAppFlowRequest(const std::string& request);
    void PumpAppFlowChannel();
    void RecordAppFlowEvent(const std::string& type);
    void RecordAppFlowEvent(const std::string& type, nlohmann::json detail);
    // E15: one place records a diagnostic -- lastEditorError_ (status line), the diagnostic code, a
    // log line and a channel event. Plain-string failures use the "EditorError" code.
    void ReportEditorDiagnostic(const Vixen::Editor::DocumentDiagnostic& diagnostic);
    void ReportEditorError(std::string message, std::string code = "EditorError");
    void ClearEditorError();
    // E15: gives the AppFlow runtime the engine's event bus and mirrors its events into the channel log.
    void AttachAppFlowEventBus();
    // JSON text of a picture, or the reason why there is none. The text can have megabytes, so nothing parses it again.
    struct ReadbackAnswer {
        std::string json;
        std::string error;
    };
    void StartPendingReadbacks();
    // The JSON text of a finished picture, or nothing while it is not finished. Throws when it failed.
    std::optional<std::string> TakeReadback(const std::string& key);
    // The same for a picture that belongs to an answer which waited for it: that answer with a "readback" member.
    std::optional<std::string> TakeDeferredAnswer(const std::string& key);
    static ReadbackAnswer EncodeReadback(const AppFlowReadbackRing::Result& completed, const std::string& request,
                                         VkExtent2D extent, std::chrono::steady_clock::time_point requestedAt);

    // Replays the consumer-owned handler wiring after AppFlowRuntime replaces its primitives.
    void RegisterAppFlowHandlers();

    // Polls the external AppFlow artifact at a bounded cadence. The swap is called from Update()
    // before input dispatch, which is the editor's between-tick point.
    void PollAppFlowFile();
    // Loads the external AppFlow artifact into the running runtime (shape-hash and validation gated; the last
    // good state stays on any failure, `error` says why). Shared by the poll and the `appflow.reload` verb.
    bool ReloadAppFlowData(std::string& error);
    // Turns the UI node's document reloads since the last call into `ui.reloaded` events and the status line.
    void ReportUiReloads();

    // Inc-A2: re-derives layersView_'s bound "layers" array from doc_'s per-layer name/op and
    // enabled mask. Shared by the initial population (LoadDocument)
    // and the ToggleLayer handler's same-frame echo (the SAME ApplyFn body Undo()/Redo() re-run,
    // so one call site here covers toggle, undo, and redo alike).
    void RefreshLayersView();

    // Inc-B (View-Model-Binding-Inc-B-Plan-2026-07.md, design §4/§4a): runs the per-frame
    // .changed<LayerMask>() reconcile against the Gaia layer entity. Model->view for changes NOT
    // driven by the editor's own input (the ToggleLayer handler's same-frame echo above already
    // covers that case) -- e.g. a deterministic external write to gaiaLayerEntity_'s LayerMask
    // component, bypassing WriteU32 entirely. Called from Update(), AFTER input dispatch, so
    // cross-view/external propagation lands same-frame where possible (design §4a). Valid Gaia
    // writes are applied through EditorDocumentModel, then mirrored to the runtime projection.
    void ReconcileLayersView();
    void SyncAfterDocumentMutation();
    void RefreshRecipesView();
    // R872.1: the picker rows are published once (the catalogue never changes at run time).
    bool primitivesPublished_ = false;
    // sn-editorpicker1: the Add flyout is a declared Floating panel (DeclarePanels); its text field writes the
    // filter into the View and the editor republishes the ranked primitive rows when it changes.
    static constexpr const char* kPickerPanelId = "picker";
    void PublishPickerPrimitives();
    void PublishNodePickerChoices();
    bool PickerOpen() const;
    void ClosePicker();
    void StepPicker();
    // sn-editordock2: the dock's pointer gestures and the generic cancel, stepped once per Update. A drag emits the
    // FloatPanel / ResizeRegion verbs on release; an Escape no text field consumed closes the dismissible panel
    // through ClosePanel.
    void StepDock();
    bool dockPointerCaptured_ = false;
    // The element the last UI click came from (cleared after its dispatch): where an OpenPanel anchors a flyout.
    std::string clickAnchorElementId_;
    std::string publishedPickerFilter_;
    uint32_t nodePickerLayer_ = 0;
    uint32_t nodePickerNode_ = 0;
    bool nodePickerActive_ = false;
    // R766: the status-line panel (document, flow state, undo depth, last message).
    void RefreshStatusView();
    // R766: applies one panel verb's result: persists the layout and records a channel event.
    void AfterPanelVerb(const char* verb, Vixen::RenderGraph::DockResult result);
    std::string statusMessage_;
    void ReplaceDocument(Vixen::Editor::EditorDocumentModel candidate);
    // Replaces doc_ with an accepted candidate: AppFlow runtime reload (fresh undo history), handlers,
    // view and render resync. Shared by the reopen witness and OpenPackRecipe.
    bool AdoptDocument(Vixen::Editor::EditorDocumentModel candidate);
    // The program that every preview consumer reads: the open document flattened, its materials as runtime rows, the
    // recipes it calls written out, and its bounds.
    bool FlattenOpenDocument(Vixen::SVO::RecipeRegistry::RecipeEntry& entry,
                             const Vixen::Editor::DocumentBakeSnapshot& snapshot,
                             Vixen::Editor::DocumentDiagnostic& diagnostic);
    struct PackReferenceState {
        uint8_t status = 0u;       // 1: being registered, 2: ready, 3: unavailable
        uint32_t callDepth = 0u;   // the longest chain of calls, one inside another, that starts in this recipe
    };
    bool RegisterPackRecipeReferences(Vixen::Editor::EditorDocumentModel& document);
    bool RegisterPackRecipeRecursive(const std::string& id,
                                     std::unordered_map<std::string, PackReferenceState>& state,
                                     std::string& diagnostic);
    Vixen::Editor::EditorDocumentModel::RecipeReferenceResolver RecipeResolver() const;
    Vixen::Editor::EditorDocumentModel::MaterialReferenceResolver MaterialResolver() const;
    bool ConvertMaterialHandlesToRuntimeRows(Vixen::SVO::RecipeRegistry::RecipeEntry& entry,
                                             uint32_t& defaultMaterial,
                                             std::string& error) const;


    std::string documentPath_;
    Vixen::Editor::EditorDocumentModel doc_;
    Vixen::Editor::PackRecipeSource pack_;
    std::string openRecipeId_;
    std::optional<std::string> pendingOpenRecipe_;  // OpenRecipe request, applied in Update()
    std::optional<std::string> pendingSaveRecipeAs_;  // SaveRecipeAs request, applied in Update()
    bool pendingReopenSaved_ = false;               // ReopenSaved request, applied in Update() (reloads the runtime)
    uint32_t selectedLayer_ = 0;                    // SelectLayer: whose placement the inspector shows (view state)
    uint32_t expandedNode_ = 0;                     // ExpandNode: the one visible graph row body (view state)
    bool reframePending_ = false;                    // next re-apply reframes the camera (new document)
    // Inc-2b: the editor owns an AppFlowRuntime (bus=nullptr — Publish no-ops; the editor
    // doesn't consume the events yet) so toggle/undo/redo route through the ActionStack. The
    // runtime's LayerController is a projection for AppFlow snapshots; EditorDocumentModel owns
    // the accepted document mask and applies every layer mutation.
    Vixen::AppFlow::AppFlowRuntime rt_{nullptr, /*sender*/0};
    // Inc-B: the editor's own Gaia world (Task 1 finding -- vixen_editor previously only pulled
    // gaia.h TRANSITIVELY via SVO's ShellOctree/LaineKarrasOctree; nothing instantiated a
    // GaiaVoxelWorld. A live world here is cheap -- GaiaVoxelWorld wraps one gaia::ecs::World
    // member plus caches, exactly what libraries/GaiaVoxelWorld/tests construct per-test -- so
    // Inc-B gives the editor a real one rather than reaching for the plan's headless-gtest
    // fallback (see the Inc-B report for the full Task-1 writeup)). Owns exactly one entity
    // (gaiaLayerEntity_) carrying the LayerMask component; nothing else in the editor touches
    // this world.
    Vixen::GaiaVoxel::GaiaVoxelWorld gaiaWorld_;
    // A bare entity (no MortonKey/spatial identity -- LayerMask is the only component it carries).
    // Constructed via a helper (MakeGaiaLayerEntity, EditorApplication.cpp) rather than a default
    // member initializer referencing gaiaWorld_ -- member initializers run in DECLARATION order
    // (gaiaWorld_ first, so this is technically safe), but the helper keeps the "what does this
    // entity look like" logic out of the header, same rationale as layersView_'s bridge factory.
    Vixen::GaiaVoxel::GaiaVoxelWorld::EntityID gaiaLayerEntity_ = Vixen::App::MakeGaiaLayerEntity(gaiaWorld_);
    // Inc-A: the view->model seam's provider (design View-Data-Provider-Seam-Design-2026-07.md).
    // Accepted document state is projected through this provider; external writes are validated
    // and applied through EditorDocumentModel during ReconcileLayersView().
    // Inc-B swaps the direct-field LayerControllerViewDataProvider for this Gaia-backed one --
    // same seam, same handler body, only this one construction changed (GaiaLayerViewDataProvider.h).
    // Binds gaiaWorld_/gaiaLayerEntity_, both declared above -- default member initializers run in
    // declaration order, so both are already constructed here.
    Vixen::App::GaiaLayerViewDataProvider layerProvider_{gaiaWorld_, gaiaLayerEntity_};
    // Inc-B: owns the persistent per-frame .changed<LayerMask>() query (design §4/§4b). Binds
    // gaiaWorld_ (declared above -- same declaration-order argument as layerProvider_).
    Vixen::App::ViewReconcileNode viewReconcile_{gaiaWorld_};
    // Inc-A2: the editor layer view's data-model host (design View-Model-Binding-Inc-A2-Plan-
    // 2026-07.md). Owned here (mirrors HudView's hudView_ ownership in VulkanGraphApplication --
    // same raw-pointer-via-bridge-factory pattern, same rationale: forward-declared-only type),
    // bound by the editor's panel declarations (DeclarePanels, R766), and populated from
    // doc_ at LoadDocument time -- the first model->view path anywhere in the editor.
    Vixen::App::EditorLayersView* layersView_ = Vixen::App::MakeEditorLayersView();
    bool dirty_ = false;  // set on toggle; drives the next-tick re-flatten (was doc_.ConsumeDirty())
    std::string lastEditorError_;
    std::string lastEditorDiagnosticCode_;
    uint32_t lastLayerDiagnosticId_ = 0;
    std::string lastLayerDiagnostic_;
    Vixen::EventBus::MessageBus* appFlowBus_ = nullptr;
    // A save of a text recipe runs in the background. Returns false, and reports why, when it failed.
    struct TextSave { std::string recipeId; std::string error; };
    std::future<TextSave> textSave_;
    bool FinishTextSave(bool wait);
    // Texts that another program changed are compiled in the background and then shown, at the same cadence as
    // PollAppFlowFile. FinishTextCompile takes the result; Update shows it, because that can reload the AppFlow
    // runtime and must not happen inside the runtime's own dispatch.
    struct TextScan {
        Vixen::Editor::PackRecipeSource source;
        Vixen::Editor::PackRecipeSource::Compile compile;
    };
    std::future<TextScan> textScan_;
    bool discardTextScan_ = false;
    std::future<Vixen::Editor::PackRecipeSource::Compile> textCompile_;
    std::unordered_set<std::string> changedRecipes_;   // compiled, and not shown yet
    bool showChangedRecipes_ = false;                  // a compile finished since they were last tried
    std::unordered_set<std::string> openReferences_;   // the pack recipes that the open document is made of
    void PollRecipeTexts();
    void FinishTextCompile(bool wait);
    void ShowChangedRecipes();
    // Loads the document of a pack recipe and makes it the open document.
    bool AdoptPackRecipe(const Vixen::Editor::PackRecipe& recipe);
    // Whether the document may be left by `action`. With unsaved changes the first request is refused with a
    // message in the status line; the same request again, with no edit in between, discards the changes.
    bool MayDiscardChanges(const std::string& action);
    std::optional<std::pair<std::string, uint64_t>> discardWarning_;   // the refused action, and the revision it would lose
    std::string lastSavedPath_;
    std::vector<Yeroket::Sdf::Generated::SdfInstruction> lastSavedProgram_;
    std::vector<float> lastSavedParameters_{};
    uint32_t lastSavedMask_ = 0;
    std::string lastSavedDefaultMaterial_;
    Vixen::Editor::DocumentBakeSnapshot lastBakeSnapshot_{};
    std::vector<float> lastPreviewParameterValues_{};
    std::vector<Yeroket::Sdf::Generated::SdfInstruction> lastProceduralProgram_;
    uint32_t lastProceduralMaterialDefault_ = 0;
    bool proceduralPreviewRegistered_ = false;
    uint64_t previewRevisionRequested_ = 0;
    uint64_t previewRevisionSerial_ = 0;
    uint64_t previewRevisionPresented_ = 0;
    // The document's body as the renderer gets it: no instance when nothing is drawable, and the bounds of its field.
    struct BodyView {
        std::vector<Vixen::SVO::BodyInstanceGpu> instances;
        std::vector<float> values;  // the recipe input values that the instances name
        glm::vec3 boundCenter{0.0f};
        float boundRadius = 0.0f;
    };
    // The body and the camera of a recipe whose picture is not live yet. Until then the view shows the previous
    // recipe, which keeps its own.
    struct HeldView {
        BodyView body;
        std::optional<Vixen::Editor::EditorCameraFrame> camera;
    };
    BodyView shownBody_;
    std::optional<HeldView> heldView_;
    void ShowBody(BodyView body);
    void ShowHeldView();   // once the picture is live
    std::string StatusMessage() const;
    struct MaterialRow {
        uint32_t slot = 0;
        std::string name;
        uint32_t srgbColor = 0x808080u;
    };
    // Pack material rows are the read-only content projection used by the layer row, picker, and
    // document-default controls. They remain pack-owned; authored layer references are stored by
    // EditorDocumentModel and resolve through this table at flatten time.
    std::vector<MaterialRow> materialRows_;
    Vixen::SVO::RuntimeMaterialTable materialTable_;
    std::shared_ptr<const EditorMaterialCoverageSnapshot> materialCoverage_;
    std::atomic<uint64_t> materialCoverageRevision_{0};
    std::atomic<uint64_t> materialCoverageGeneration_{0};
    uint64_t materialCoverageUiGeneration_ = 0;
    std::unordered_map<std::string, uint32_t> packRecipeRegistryIds_;
    // The recipes that the open one calls, each ready to be written into its caller.
    Vixen::SVO::RecipeRegistry packRecipes_;
    std::unordered_set<std::string> unavailablePackReferences_;
    std::string pendingReferenceDiagnostic_;
    // Rising-edge detector over every mapped key; each press resolves its chord through the runtime's
    // InputProfile, so the declared [FlowKeyDefault] table (not host code) decides what a key does.
    Vixen::Editor::KeyEdgeTracker keyEdges_;
    // Camera control: host translation of raw mouse/axis input into AppFlow camera dispatches (the AppFlow
    // gap: InputProfile binds chords, not axes/drags), and the framing FrameAsset restores.
    void TranslateCameraInput();
    Vixen::RenderGraph::CameraNode* EditorCamera();   // live lookup, never cached across recompiles
    void SetViewAngle(uint32_t index);
    void SetLookdevStateIndex(uint32_t index);
    uint32_t lookdevState_ = 0;
    uint32_t viewAngle_ = 0;
    // The one parameter-edit path: clamp to the declared range, one ActionStack entry (nothing when unchanged).
    void CommitParameter(Vixen::AppFlow::Generated::FlowActionId actionId, uint32_t index, float value);
    void SetCameraFrame(const Vixen::Editor::EditorCameraFrame& frame);   // frames new bounds, with a held view later
    void ApplyCameraFrame();                                              // the same bounds in the current viewport
    void StepParameterScrub();         // ScrubParameter drag: SetParameter per frame inside one undo group
    glm::vec3 framedCenter_{0.0f};
    float framedDistance_ = 0.0f;
    Vixen::Editor::EditorCameraFrame frame_;
    bool hasFrame_ = false;
    bool cameraPlacedByUser_ = false;  // panned or zoomed since the last automatic frame
    Vixen::RenderGraph::PanelRect lastFramedViewport_{};
    struct ParameterScrub {
        bool active = false;
        uint32_t index = 0;
        float startValue = 0.0f;
        float startCursorX = 0.0f;
        bool grouped = false;  // an undo group is open for this gesture
    } scrub_;
    uint32_t nextUndoGroup_ = 1;
    std::string appFlowPath_;
    // The last good reloaded AppFlow data file, kept only so `appflow.list` reports the triggers and chords the
    // running runtime actually uses (the runtime deep-owns what it needs; the compiled-in tables are the fallback).
    std::optional<Vixen::AppFlow::AppFlowBlobFile> appFlowBlob_;
    std::string uiReloadFailedDocument_;  // the document whose failed reload set the UiReload diagnostic
    struct FlowStamp {
        std::filesystem::file_time_type previous, sampled;
        std::error_code error;
    };
    std::future<FlowStamp> flowScan_;
    std::filesystem::file_time_type appFlowMtime_{};
    bool appFlowMtimeInitialized_ = false;

    // Inc-2b Task 3/4: capture harness state, inert when the two VIXEN_EDITOR_* env
    // knobs are unset (see BuildRenderGraph + Update). CaptureFrameToPng reads the existing
    // compute_render_target so UI overlays cannot satisfy a scene-render assertion.
    std::string pendingCapturePath_;  // one capture is scheduled by Update() for PostTick()
    std::shared_ptr<Vixen::RenderGraph::Debug::PendingRenderTargetPngCapture> pendingCapture_;
    long updateTick_ = 0;  // editor-local Update tick counter, independent of the base app's own counters

    std::vector<long> captureFrames_;               // parsed once from VIXEN_EDITOR_CAPTURE_FRAMES
    std::string captureDir_ = Vixen::ProcessTemporaryDirectory("editor").string();
    bool captureEnvParsed_ = false;                 // guards the one-time capture env parse in PreTick()

    std::unique_ptr<AppFlowChannel> appFlowChannel_;
    bool channelPaused_ = false;
    uint32_t channelStepBudget_ = 0;
    uint64_t channelEventSequence_ = 0;
    std::vector<std::string> channelEvents_;
    std::unordered_map<std::string, uint64_t> channelActionFrames_;
    uint32_t channelObservedMask_ = 0;
    uint64_t channelPresentedFrame_ = 0;
    // E6b: Update() calls that ran to their end (View reconcile, status refresh and scene re-apply
    // included). A dispatched action is reflected once a later Update has finished; the first frame
    // presented after that is the frame that shows it.
    uint64_t channelUpdateSerial_ = 0;
    std::unordered_map<std::string, uint64_t> channelActionPending_;  // action key -> required serial
    // E18: one open undo group at a time, opened and closed through the channel.
    bool channelGroupOpen_ = false;
    uint32_t channelGroupSerial_ = 0;
    std::string channelGroupLabel_;
    struct PendingReadback {
        std::string spec;
        uint64_t frame = 0;
        uint64_t requiredSerial = 0;  // dispatch-attached: the Update serial that reflects the action
        std::chrono::steady_clock::time_point requestedAt{};
        bool enqueued = false;
        // Set once the pixels are here: a worker turns them into the answer, which may be read when `encoding` is ready.
        std::shared_ptr<ReadbackAnswer> answer;
        Vixen::KernelDispatch::CompletionHandle encoding;
    };
    std::unique_ptr<AppFlowReadbackRing> appFlowReadback_;
    std::unordered_map<std::string, PendingReadback> channelReadbacks_;
    std::unordered_map<std::string, ReadbackAnswer> channelReadbackResults_;
    std::unordered_map<std::string, std::string> channelDeferredDispatchResults_;
    std::shared_ptr<Vixen::Log::Logger> logger_;
};
