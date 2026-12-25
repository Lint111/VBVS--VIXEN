#include "Ui/UiDocumentMounts.h"

#include <RmlUi/Core/Context.h>
#include <RmlUi/Core/DataModelHandle.h>
#include <RmlUi/Core/ElementDocument.h>

#include <algorithm>
#include <cstdio>
#include <vector>

namespace Vixen::RenderGraph {

bool UiDocumentMounts::Mount(Rml::Context& context, MountHandle handle, IView& view, const std::string& documentPath,
                             const IView* primary) {
    // Validate BEFORE mutating any state so a failed mount leaves nothing partial (spike §4: RmlUi silently renders
    // nothing on these — we catch them).
    const char* modelName = view.ModelName();
    if (!modelName || !*modelName) {
        std::fprintf(stderr, "[ui-host] mount rejected: empty model name\n");
        return false;
    }
    // Namespace-collision check: the primary model and every already-mounted model own their names; a second
    // CreateDataModel(name) with a live name would fail inside RmlUi and leave a half-mounted document. Reject up
    // front — unless it is the SAME view mounting another panel document (R766), which shares the live model.
    if (primary && primary->ModelName() && std::string(modelName) == primary->ModelName()) {
        std::fprintf(stderr, "[ui-host] mount rejected: model '%s' collides with the primary document\n", modelName);
        return false;
    }
    const Entry* shared = nullptr;
    for (const auto& [h, m] : entries_) {
        if (!m.view || !m.view->ModelName() || std::string(modelName) != m.view->ModelName()) continue;
        if (m.view != &view) {
            std::fprintf(stderr, "[ui-host] mount rejected: model '%s' already mounted (handle %u)\n", modelName, h);
            return false;
        }
        shared = &m;
    }

    Rml::DataModelHandle model;
    if (shared) {
        model = shared->model;
    } else if (Rml::DataModelConstructor c = context.CreateDataModel(modelName)) {
        view.Register(c);
        model = c.GetModelHandle();
    } else {
        std::fprintf(stderr, "[ui-host] mount failed: CreateDataModel('%s') returned null\n", modelName);
        return false;
    }

    UiDocumentWatch watch;
    std::vector<std::string> loadErrors;
    Rml::ElementDocument* doc = reloader_.Load(context, documentPath, watch, loadErrors);
    if (!doc) {
        std::fprintf(stderr, "[ui-host] mount failed: LoadDocument('%s') returned null\n", documentPath.c_str());
        if (!shared) context.RemoveDataModel(modelName);   // undo the half-mount
        return false;
    }
    doc->Show();

    // Degenerate-layout validation (spike §4): a body with only out-of-flow children collapses to 0×0
    // and every anchored child lands off-screen — RmlUi renders nothing, no warning. The document must
    // stretch to the context. Show() forced an initial layout; the body's border-box (offset) size is
    // the reliable "did it stretch" signal (the content box can read 0 even for a correct stretched
    // body whose children are all absolutely positioned).
    const float w = doc->GetOffsetWidth();
    const float h = doc->GetOffsetHeight();
    if (w <= 0.0f || h <= 0.0f) {
        std::fprintf(stderr,
            "[ui-host] mount rejected: document '%s' has a degenerate %gx%g layout "
            "(stretch its body top/left/right/bottom:0 like hud.rcss)\n",
            documentPath.c_str(), w, h);
        context.UnloadDocument(doc);
        if (!shared) context.RemoveDataModel(modelName);
        return false;
    }

    const bool sharesModel = shared != nullptr;
    entries_[handle] = Entry{&view, doc, model, documentPath, std::move(watch)};
    std::fprintf(stderr, "[ui-host] mounted '%s' as '%s' (handle %u, %gx%g%s)\n", modelName, documentPath.c_str(),
                 handle, w, h, sharesModel ? ", shared model" : "");
    return true;
}

void UiDocumentMounts::Unmount(Rml::Context& context, MountHandle handle) {
    const auto it = entries_.find(handle);
    if (it == entries_.end()) return;
    IView* view = it->second.view;
    if (it->second.doc) context.UnloadDocument(it->second.doc);
    entries_.erase(it);
    // The model goes with its last document (R766 panels may share one view's model).
    const bool stillShared = std::any_of(entries_.begin(), entries_.end(),
                                         [view](const auto& entry) { return entry.second.view == view; });
    if (view && view->ModelName() && !stillShared) context.RemoveDataModel(view->ModelName());
}

UiDocumentMounts::Entry* UiDocumentMounts::Find(MountHandle handle) {
    const auto it = entries_.find(handle);
    return it == entries_.end() ? nullptr : &it->second;
}

const UiDocumentMounts::Entry* UiDocumentMounts::Find(MountHandle handle) const {
    const auto it = entries_.find(handle);
    return it == entries_.end() ? nullptr : &it->second;
}

} // namespace Vixen::RenderGraph
