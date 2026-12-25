#pragma once
#include "Ui/IView.h"
#include "Ui/UiDocumentReloader.h"

#include <RmlUi/Core/DataModelHandle.h>

#include <map>
#include <string>

namespace Rml { class Context; class ElementDocument; }

namespace Vixen::RenderGraph {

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

    /// Registers the view's data model, loads the document and checks that it has a size. Returns false and leaves
    /// nothing behind when the model's name is taken or the document cannot be shown. A view that is mounted already
    /// shares its model with the new document (R766). `primary` is the host's primary view, whose model name is taken.
    bool Mount(Rml::Context& context, MountHandle handle, IView& view, const std::string& documentPath,
               const IView* primary);

    /// Unloads the document; the model goes with the view's last document. An unknown handle is a no-op.
    void Unmount(Rml::Context& context, MountHandle handle);

    [[nodiscard]] Entry* Find(MountHandle handle);
    [[nodiscard]] const Entry* Find(MountHandle handle) const;
    [[nodiscard]] std::map<MountHandle, Entry>& Entries() { return entries_; }

private:
    UiDocumentReloader& reloader_;
    std::map<MountHandle, Entry> entries_;
};

} // namespace Vixen::RenderGraph
