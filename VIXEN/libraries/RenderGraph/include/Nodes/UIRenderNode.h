#pragma once
#include "LockCensus.h"
#include "Core/TypedNodeInstance.h"
#include "Core/NodeType.h"
#include "Core/GPUPerformanceLogger.h"
#include "Data/Nodes/UIRenderNodeConfig.h"
#include "Ui/BlobView.h"
#include "Ui/IView.h"
#include "Ui/UiDocumentReloader.h"
#include "Ui/UiKit.h"
#include "Ui/UiInputForwarder.h"
#include "Ui/ViewBlobFile.h"
#include "Ui/VixenRmlRenderInterface.h"
#include "Ui/VixenRmlSystemInterface.h"

#include <RmlUi/Core/DataModelHandle.h>

#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

struct SwapChainPublicVariables;  // global (VulkanSwapChain.h); full include in the .cpp
namespace Rml { class Context; class ElementDocument; }
namespace Vixen::Text { class RmlFontEngine; class RmlTextElementRegistry; class TextResolver; }

namespace Vixen::RenderGraph {

/**
 * @brief Node type for rendering an RmlUi document (data-driven UI) into the swapchain.
 */
class UIRenderNode;

class UIRenderNodeType : public TypedNodeType<UIRenderNodeConfig, UIRenderNode> {
public:
    UIRenderNodeType(const std::string& typeName = "UIRender")
        : TypedNodeType<UIRenderNodeConfig, UIRenderNode>(typeName) {}
    ~UIRenderNodeType() override = default;

};

/**
 * @brief Node instance that owns an Rml::Context and renders it through VixenRmlRenderInterface.
 *
 * Mirrors GeometryRenderNode: consumes RENDER_PASS (from RenderPassNode) + FRAMEBUFFERS (from
 * FramebufferNode) built off the swapchain, and re-records every frame (RmlUi replays draws via
 * Render()). The swapchain-derived resources are owned + recreated-on-resize by those nodes, not
 * here; this node owns only its one-time RmlUi pipeline/context/document + per-image command buffers.
 */
class UIRenderNode : public TypedNode<UIRenderNodeConfig>, public IUiCompositionHost {
public:
    UIRenderNode(const std::string& instanceName, NodeType* nodeType);
    ~UIRenderNode() override;

    /// Renderer-agnostic view seam: the consumer hands in its view; the node hosts its data model
    /// (CreateDataModel(view->ModelName()) -> view->Register(c) -> LoadDocument(view->DocumentPath()))
    /// without knowing any field. Call before the first compile.
    void SetView(std::shared_ptr<IView> view);

    /// R874.3: "<model>.<field>" for every field the active described (blob) view DECLARES that no producer has written.
    /// Those fields are inert (type default). The host reports them once as `view.unfed` after its producers had a frame.
    /// Empty for a typed (generated) view, which cannot declare a field without its bind function.
    std::vector<std::string> UnfedViewFields() const;

    /// Poll the opt-in HUD .viewblob source and transactionally re-register its RmlUi model.
    /// Hosts call this once at the top of their update tick, before rendering begins.
    void PollHudHotReload();

    /// Realize one queued panel document after a completed RenderFrame and before the next one.
    /// RmlUi document loading performs layout and must stay outside render-node execution/recording.
    bool RealizePendingMountBetweenFrames();

    /// Panel documents queued by Mount() before the UI context existed and not yet realized (one is realized per
    /// completed frame). A host that must capture a settled frame renders until this reaches zero.
    [[nodiscard]] std::size_t PendingMountCount() const { return pendingMounts_.size(); }

    /// One document reload (watched edit or forced): which mount, the files involved, and the outcome. A failed
    /// reload keeps the old document; its `files` hold the located error.
    struct DocumentReloadReport {
        MountHandle handle = 0;
        std::string document;
        bool ok = true;
        bool forced = false;
        std::vector<UiReloadFileResult> files;
    };

    /// Live reload of the UI documents (R772, R838.11): polls the mtime of every file each mounted (and the
    /// primary) document pulled in, at a low cadence and without allocating, and reloads a changed document in
    /// place. Hosts call this before RenderFrame; no flag, because the steady state is a stat per file per 15 ticks.
    void PollDocumentReload();

    /// Forces a reload now. `handle` 0 reloads every document, otherwise that mount (kPrimaryDocument = the
    /// primary). `results` gets one entry per file (ok) or the located error. Returns true when every
    /// selected document reloaded (or none matched: `results` is then empty).
    bool ReloadDocuments(MountHandle handle, std::vector<UiReloadFileResult>& results);

    /// Reloads since the last drain, oldest first (the host turns them into status line + channel events).
    [[nodiscard]] std::vector<DocumentReloadReport> DrainDocumentReloads() { return std::move(reloadReports_); }

    /// Supply the generated TextRef resolver before the first compile. The node registers the
    /// <ut-text> factory element with this resolver when RmlUi is initialised.
    void SetTextResolver(std::shared_ptr<const Vixen::Text::TextResolver> resolver);

    // --- IUiCompositionHost (relational-vertical-slice M-ui) ---
    // A second-document mount lifecycle over this node's one shared Rml::Context, beside the primary
    // (HUD) document_. Mounts are stored in mounts_ keyed by handle. See IView.h for the contract.
    MountHandle Mount(IView& view) override;
    MountHandle Mount(IView& view, const char* documentPath) override;
    void BindPrimary(IView& view) override;
    void Place(MountHandle handle, const PanelRect& rect, bool visible, int z) override;
    bool Extent(float& width, float& height) const override;
    bool ElementRect(const std::string& elementId, PanelRect& out) const override;
    void Unmount(MountHandle handle) override;
    void MarkMountedDirty(MountHandle handle, const char* field) override;
    [[nodiscard]] bool IsMounted(MountHandle handle) const override;

    /// Dirty a bound variable after the consumer mutated its storage (forwards to DataModelHandle).
    void MarkViewDirty(const char* field);

    /// Selection seam (additive): expose the owned Rml::Context so a selection provider
    /// (UISelectionProviderNode) can hit-test the HUD on a click. The context is created in
    /// CompileImpl and lives for this node's lifetime (RmlUi is reclaimed at process exit), so the
    /// pointer is stable after the first compile and null before it. READ-ONLY — the provider only
    /// calls Context::GetElementAtPoint; it never mutates the context, the GPU sync objects, the
    /// composite pass, or the live-reload state. Returns nullptr if the context failed to create.
    [[nodiscard]] Rml::Context* GetUiContext() const { return context_; }

    /// Test/capture seam: suppress the composite HUD without consulting a runtime diagnostic environment
    /// variable. Release product code keeps the diagnostic getenv path compiled out; capture tests set this
    /// explicitly after constructing their graph when their CTest environment requests HUD suppression.
    void SetHudSuppressedForCapture(bool suppressed) { hudSuppressedForCapture_ = suppressed; }

    /// Keyboard / pointer ownership, as of the last Execute. The host consults these before it turns raw
    /// input into actions: a focused text control owns the keyboard (no chords, no camera keys), and a
    /// pointer over (or dragging from) a UI element is not also a camera drag.
    [[nodiscard]] bool WantsKeyboard() const { return inputForwarder_.WantsKeyboard(); }
    [[nodiscard]] bool WantsPointer() const { return inputForwarder_.WantsPointer(); }
    /// An Escape press no text control consumed since the last call (the generic cancel: a host closes its
    /// dismissible panel on it). Draining clears it.
    [[nodiscard]] bool DrainCancelRequested() { return inputForwarder_.DrainCancel(); }

    /// Typed values committed by text controls since the last drain; the host dispatches each `selector`
    /// through the runtime (see UiInputForwarder.h) exactly as it dispatches a drained click.
    [[nodiscard]] std::vector<UiInputForwarder::Commit> DrainCommittedInputs() { return inputForwarder_.DrainCommits(); }

    /// Get GPU performance logger for external metrics extraction (M5.1; mirrors ComputeDispatchNode).
    /// @return Pointer to GPUPerformanceLogger, or nullptr if not initialized.
    [[nodiscard]] GPUPerformanceLogger* GetGPUPerformanceLogger() const { return gpuPerfLogger_.get(); }

protected:
    void TypedSetupImpl(TypedSetupContext& ctx) override;
    void TypedCompileImpl(TypedCompileContext& ctx) override;
    void TypedExecuteImpl(TypedExecuteContext& ctx) override;
    void TypedDeviceReleaseImpl(TypedCleanupContext& ctx) override;

private:
    void FreeCommandBuffers();  // free the per-image command buffers (no device wait)
    void DestroyCompositeSemaphores();  // destroy the owned per-image "ui complete" semaphores
    void RecordFrame(VkCommandBuffer cmd, VkFramebuffer framebuffer, uint32_t frameIndex);
    void DrawTextShaderCapture(float timeSeconds);
    void ConfigureHudHotReload();
    bool RebindPrimaryView(const std::shared_ptr<IView>& candidate);
    bool RestorePrimaryView(const std::shared_ptr<IView>& previous);

    bool initialized_ = false;
    uint64_t renderedFrameCounter_ = 0;
    VkDevice device_ = VK_NULL_HANDLE;
    VkQueue queue_ = VK_NULL_HANDLE;
    PFN_vkQueueSubmit2KHR fpQueueSubmit2_ = nullptr;  // cached from VulkanDevice each compile
    VkCommandPool commandPool_ = VK_NULL_HANDLE;
    VkRenderPass renderPass_ = VK_NULL_HANDLE;   // consumed from RenderPassNode (not owned)
    VkExtent2D extent_{};
    std::vector<VkCommandBuffer> commandBuffers_;  // one per swapchain image (owned)
    bool syncUsesWsi_ = false; // capability of the currently allocated sync objects
    uint32_t syncImageCount_ = 0;  // image count the owned cmd buffers + composite semaphores were sized to

    // Composite mode (compositing over the voxel compute): layered over an upstream producer. The
    // node waits on the per-IMAGE compute→UI handoff and signals its own per-image semaphore (so the
    // present-wait semaphore is distinct from the handoff — a binary semaphore is one-signal/one-wait).
    bool composite_ = false;
    bool hudSuppressedForCapture_ = false;
    std::vector<VkSemaphore> uiCompleteSemaphores_;  // one per swapchain image (owned; composite only)

    Vixen::Ui::VixenRmlSystemInterface systemInterface_;
    Vixen::Ui::VixenRmlRenderInterface renderInterface_;
    std::unique_ptr<Vixen::Text::RmlFontEngine> fontEngine_;
    std::shared_ptr<const Vixen::Text::TextResolver> textResolver_;
    std::unique_ptr<Vixen::Text::RmlTextElementRegistry> textElementRegistry_;
    std::unique_ptr<UiKit::Registry> uiKit_;  // R874: the foundation elements, registered once for every app
    Rml::Context* context_ = nullptr;
    Rml::ElementDocument* document_ = nullptr;

    // Live document reload: the resolved primary document path (the mounts keep their own). The swap is
    // CPU-side only (never touching the persistent GPU sync objects).
    std::string resolvedDocPath_;
    UiDocumentWatch primaryWatch_;   // files the primary document pulled in (live reload)

    // Renderer-agnostic view seam (Inc-2): the node hosts whatever IView the consumer sets, knowing
    // no field name. configuredView_ is the consumer's native/fallback view; view_ is the active view
    // registered into viewModel_. In the opt-in HUD blob path, view_ is a BlobView while configuredView_
    // remains available for a failed parse or failed transactional rebind.
    std::shared_ptr<IView> configuredView_;
    std::shared_ptr<IView>  view_;
    Rml::DataModelHandle    viewModel_;

    // T1.0: runtime HUD view-blob reload state. The file and BlobView are shared separately because
    // BlobView stores a reference to ViewBlob's backing storage; both must survive the registered model.
    bool hudHotReloadEnabled_ = false;
    uint32_t hotReloadPollTicks_ = 0;
    uint32_t registeredViewVersion_ = 0;
    bool hotReloadHasWriteTime_ = false;
    std::string hotReloadBlobPath_;
    std::filesystem::file_time_type hotReloadLastWriteTime_{};
    std::shared_ptr<ViewBlobFile> hotReloadBlobFile_;
    std::shared_ptr<BlobView> hotReloadView_;

    // --- IUiCompositionHost mounts (M-ui) ---
    // A live mounted fragment: its second document + its own isolated data model, in the shared
    // context_. Keyed by an increasing MountHandle. Kept beside document_/viewModel_ (the primary
    // HUD), never replacing them — the HUD document is byte-untouched when nothing is mounted.
    struct Mount_ {
        IView*               view = nullptr;   // borrowed (owned by the caller, like the HUD view)
        Rml::ElementDocument* doc = nullptr;
        Rml::DataModelHandle  model;
        std::string           documentPath;   // resolved path the document was loaded from (live reload)
        UiDocumentWatch       watch;          // the files RmlUi opened to load it
    };
    std::map<MountHandle, Mount_> mounts_;
    MountHandle nextMountHandle_ = 1;   // 0 is the invalid sentinel
    // Mount() can be called before the first CompileImpl (context_ still null); such requests park
    // here and are realized one at a time by TypedExecuteImpl before frame recording. The first
    // frame leaves them queued so the AppFlow channel gets its initial update.
    struct PendingMount_ {
        MountHandle handle = 0;
        IView* view = nullptr;
        std::string documentPath;
        bool reported = false;
    };
    std::vector<PendingMount_> pendingMounts_;
    uint64_t lastRealizedMountFrame_ = 0;
    // Names each queued document once when frames go by and the host mounts none: nothing else would show it.
    void ReportStuckMounts();
    // Do the actual RmlUi CreateDataModel + LoadDocument + validation for one view; returns false
    // (leaving no partial state) on a namespace/degenerate-layout failure. Requires context_ != null.
    // A view already mounted by another panel shares that panel's model (R766).
    bool MountNow(MountHandle handle, IView& view, const std::string& documentPath);
    void RealizeNextPendingMount(); // realize at most one queued document between completed frames

    // R766 dock placements, keyed by mount handle (kPrimaryDocument for the primary document). Applied
    // to the document body before Context::Update() whenever a placement changed or its document appeared.
    struct Placement_ {
        PanelRect rect;
        bool visible = true;
        int z = 0;
        bool dirty = true;
        bool afterReload = false;   // re-applied because the document was reloaded in place: shown without taking focus
        Rml::ElementDocument* appliedTo = nullptr;  // re-apply when the document is (re)loaded
    };
    std::map<MountHandle, Placement_> placements_;
    void ApplyPlacements();

    // GPU timing (M5.1, mirrors ComputeDispatchNode's gpuPerfLogger_): times the render-pass
    // recording (BeginRenderPass..EndRenderPass) so a p99 hitch can be attributed to the UI pass
    // vs. the compute dispatch vs. neither (CPU/present).
    std::shared_ptr<GPUPerformanceLogger> gpuPerfLogger_;

    // Input forwarding (INPUT_STATE slot) + the text-control commit queue.
    UiInputForwarder inputForwarder_;

    // Live document reload (UiDocumentReloader): the tracking file interface and log capture it needs are
    // installed at RmlUi init; per-document watches live on the mounts and primaryWatch_.
    UiDocumentReloader reloader_{systemInterface_};
    struct PendingRestore_ { MountHandle handle = 0; UiDocumentState state; };
    std::vector<PendingRestore_> pendingRestores_;   // state to re-apply after the next Context::Update
    std::vector<DocumentReloadReport> reloadReports_;
    uint32_t documentPollTicks_ = 0;
    bool ReloadOne(MountHandle handle, bool forced, std::vector<UiReloadFileResult>& results);
    void ApplyPendingRestores();
    void ForwardInput(const InputState& input);
    void DirtyAllViewVariables();  // re-evaluate every bound value so a refused edit snaps back to the model
};

} // namespace Vixen::RenderGraph
