#include "Ui/UiDocumentMounts.h"

#include <RmlUi/Core/Context.h>
#include <RmlUi/Core/DataModelHandle.h>
#include <RmlUi/Core/ElementDocument.h>

#include <algorithm>
#include <cstdio>
#include <vector>

namespace Vixen::RenderGraph {

namespace {
constexpr const char* kOwnName = "give the view a model name that no other view uses";
} // namespace

bool UiDocumentMounts::Mount(Rml::Context& context, MountHandle handle, IView& view, const std::string& documentPath,
                             const IView* primary) {
    // Validate BEFORE mutating any state so a failed mount leaves nothing partial (spike §4: RmlUi silently renders
    // nothing on these — we catch them).
    const std::string modelName = view.ModelName() ? view.ModelName() : "";
    if (modelName.empty()) {
        Refuse({documentPath, modelName, "its view has no model name", kOwnName});
        return false;
    }
    // Namespace-collision check: the primary model and every already-mounted model own their names; a second
    // CreateDataModel(name) with a live name would fail inside RmlUi and leave a half-mounted document. Reject up
    // front — unless it is the SAME view mounting another panel document (R766), which shares the live model.
    if (primary && primary->ModelName() && modelName == primary->ModelName()) {
        Refuse({documentPath, modelName, "the primary document has a model of this name", kOwnName});
        return false;
    }
    const Entry* shared = nullptr;
    for (const auto& [h, m] : entries_) {
        if (!m.view || !m.view->ModelName() || modelName != m.view->ModelName()) continue;
        if (m.view != &view) {
            Refuse({documentPath, modelName, "the document '" + m.documentPath + "' has a model of this name", kOwnName});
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
        Refuse({documentPath, modelName, "RmlUi could not make its data model", kOwnName});
        return false;
    }

    UiDocumentWatch watch;
    Rml::ElementDocument* doc = Show(context, modelName, documentPath, watch);
    if (!doc) {
        if (!shared) RemoveModel(context, view);   // undo the half-mount
        return false;
    }
    std::fprintf(stderr, "[ui-host] mounted '%s' as '%s' (handle %u, %gx%g%s)\n", modelName.c_str(), documentPath.c_str(),
                 handle, doc->GetOffsetWidth(), doc->GetOffsetHeight(), shared ? ", shared model" : "");
    entries_[handle] = Entry{&view, doc, model, documentPath, std::move(watch)};
    return true;
}

Rml::ElementDocument* UiDocumentMounts::LoadPrimary(Rml::Context& context, IView* view, const std::string& documentPath,
                                                    UiDocumentWatch& watch, Rml::DataModelHandle& model) {
    model = {};
    const std::string modelName = view && view->ModelName() ? view->ModelName() : "";
    if (view) {
        if (Rml::DataModelConstructor c = context.CreateDataModel(modelName)) {
            view->Register(c);
            model = c.GetModelHandle();
        } else {
            Refuse({documentPath, modelName, "RmlUi could not make its data model", kOwnName});
            return nullptr;
        }
    }
    if (documentPath.empty()) return nullptr;
    watch.staysBehind = true;
    Rml::ElementDocument* doc = Show(context, modelName, documentPath, watch);
    if (doc) {
        doc->PushToBack();   // behind the mounted documents, also when the host loads it again after them
    } else if (view) {
        RemoveModel(context, *view);
        model = {};
    }
    return doc;
}

Rml::ElementDocument* UiDocumentMounts::Show(Rml::Context& context, const std::string& model,
                                             const std::string& documentPath, UiDocumentWatch& watch) {
    std::vector<std::string> loadErrors;
    Rml::ElementDocument* doc = reloader_.Load(context, documentPath, watch, loadErrors);
    if (!doc) {
        Refuse({documentPath, model, "RmlUi could not load it" + (loadErrors.empty() ? "" : ": " + loadErrors.front()),
                "check that the file is there and is valid RML"});
        return nullptr;
    }
    doc->Show();

    // Degenerate-layout validation (spike §4): a body with only out-of-flow children collapses to 0×0
    // and every anchored child lands off-screen — RmlUi renders nothing, no warning. The document must
    // stretch to the context. Show() forced an initial layout; the body's border-box (offset) size is
    // the reliable "did it stretch" signal (the content box can read 0 even for a correct stretched
    // body whose children are all absolutely positioned).
    if (doc->GetOffsetWidth() <= 0.0f || doc->GetOffsetHeight() <= 0.0f) {
        context.UnloadDocument(doc);
        Refuse({documentPath, model, "its body has no size, so nothing in it can be seen",
                "stretch the body: position: absolute; top: 0; left: 0; right: 0; bottom: 0;"});
        return nullptr;
    }
    std::erase_if(refusals_, [&](const auto& refusal) { return refusal.document == documentPath && refusal.model == model; });
    return doc;
}

void UiDocumentMounts::Refuse(UiDocumentRefusal refusal) {
    const auto known = std::find_if(refusals_.begin(), refusals_.end(), [&](const auto& other) {
        return other.document == refusal.document && other.model == refusal.model;
    });
    if (known != refusals_.end() && *known == refusal) return;
    std::fprintf(stderr, "[ui-host] document '%s' (model '%s') is not shown: %s. Fix: %s\n", refusal.document.c_str(),
                 refusal.model.c_str(), refusal.cause.c_str(), refusal.fix.c_str());
    if (known != refusals_.end()) *known = std::move(refusal);
    else refusals_.push_back(std::move(refusal));
}

void UiDocumentMounts::RemoveModel(Rml::Context& context, IView& view) {
    if (!view.ModelName()) return;
    view.ModelRemoved();
    context.RemoveDataModel(view.ModelName());
}

void UiDocumentMounts::ReleaseAll() {
    std::vector<IView*> told;
    for (const auto& [handle, entry] : entries_) {
        if (!entry.view || std::find(told.begin(), told.end(), entry.view) != told.end()) continue;
        told.push_back(entry.view);
        entry.view->ModelRemoved();
    }
    entries_.clear();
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
    if (view && !stillShared) RemoveModel(context, *view);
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
