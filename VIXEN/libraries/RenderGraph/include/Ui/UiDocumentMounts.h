#pragma once
#include "Ui/IView.h"
#include "Ui/UiDocumentReloader.h"

#include <RmlUi/Core/DataModelHandle.h>

#include <map>
#include <string>
#include <vector>

namespace Rml { class Context; class ElementDocument; }

namespace Vixen::RenderGraph {

/// Why a document is not shown. The host goes on without it.
struct UiDocumentRefusal {
    std::string document;   // resolved path
    std::string model;      // the view's model name, empty for a document without a view
    std::string cause;
    std::string fix;

    friend bool operator==(const UiDocumentRefusal&, const UiDocumentRefusal&) = default;
};

/// The documents mounted beside a host's primary document in one Rml::Context, each with the data model of its view.
/// CPU-side only: UIRenderNode owns one, and a test drives it over a bare context.
class UiDocumentMounts {
public:
    using MountHandle = IUiCompositionHost::MountHandle;

    struct Entry {
        IView* view = nullptr;   // borrowed (owned by the caller)
        Rml::ElementDocument* doc = nullptr;
        Rml::DataModelHandle model;
        std::string documentPath;   // resolved path the document was loaded from (live reload)
        UiDocumentWatch watch;      // the files RmlUi opened to load it
    };

    explicit UiDocumentMounts(UiDocumentReloader& reloader) : reloader_(reloader) {}

    /// Registers the view's data model, loads the document and checks that it has a size. When the model's name is taken
    /// or the document cannot be shown it returns false, leaves nothing behind (the view is told that its model goes)
    /// and adds the reason to Refusals(). A view that is mounted already
    /// shares its model with the new document (R766). `primary` is the host's primary view, whose model name is taken.
    bool Mount(Rml::Context& context, MountHandle handle, IView& view, const std::string& documentPath,
               const IView* primary);

    /// The same for the host's primary document, which the host keeps itself: its document, or null when refused.
    /// It lies behind every other document of its z-index. `view` may be null (a document without data) and
    /// `documentPath` empty (a model without a document).
    Rml::ElementDocument* LoadPrimary(Rml::Context& context, IView* view, const std::string& documentPath,
                                      UiDocumentWatch& watch, Rml::DataModelHandle& model);

    /// Removes the view's data model; the view is told first. Every removal goes through here.
    static void RemoveModel(Rml::Context& context, IView& view);

    /// The context is about to go with every model in it: tells each mounted view once and forgets the mounts.
    void ReleaseAll();

    /// Unloads the document; the model goes with the view's last document. An unknown handle is a no-op.
    void Unmount(Rml::Context& context, MountHandle handle);

    [[nodiscard]] Entry* Find(MountHandle handle);
    [[nodiscard]] const Entry* Find(MountHandle handle) const;
    [[nodiscard]] std::map<MountHandle, Entry>& Entries() { return entries_; }

    /// Each document that is not shown, once, with its latest reason. Mounting it successfully takes it out again.
    [[nodiscard]] const std::vector<UiDocumentRefusal>& Refusals() const { return refusals_; }

private:
    // Loads the document and checks that it has a size; null after adding the reason to refusals_.
    Rml::ElementDocument* Show(Rml::Context& context, const std::string& model, const std::string& documentPath,
                               UiDocumentWatch& watch);
    void Refuse(UiDocumentRefusal refusal);   // logs it once

    UiDocumentReloader& reloader_;
    std::map<MountHandle, Entry> entries_;
    std::vector<UiDocumentRefusal> refusals_;
};

} // namespace Vixen::RenderGraph
