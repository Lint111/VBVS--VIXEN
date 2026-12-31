#pragma once

#include "KernelDispatch/TaskExecutor.h"
#include "Ui/UiDocumentMounts.h"

#include <memory>
#include <vector>

namespace Vixen::RenderGraph {

// One outstanding batch. The blocking lane owns only copies of file lists and stamps, so
// releasing a device or destroying a node never has to wait for filesystem operations.
class UiDocumentPoll {
    using Handle = IUiCompositionHost::MountHandle;
    static constexpr Handle kPrimary = IUiCompositionHost::kPrimaryDocument;
    struct Sample {
        Handle handle = 0;
        UiDocumentWatch watch;
        bool changed = false;
    };
    struct Batch {
        std::vector<Sample> documents;
        UiFileSamples files;
    };
    std::shared_ptr<Batch> batch_ = std::make_shared<Batch>();
    KernelDispatch::CompletionHandle pending_;
    unsigned ticks_ = 0;

public:
    // Called before recording. A late poll coalesces missed intervals into one fresh scan.
    template<class Reload>
    void Tick(KernelDispatch::TaskExecutor& io, const UiDocumentWatch* primary, UiDocumentMounts& mounts,
              decltype(&UiDocumentReloader::Changed) changed, Reload reload) {
        constexpr unsigned interval = 15;
        if (ticks_ < interval) ++ticks_;
        if (pending_.IsValid()) {
            if (!pending_.IsReady()) return;
            const bool ok = pending_.Result().Succeeded();
            pending_ = {};
            batch_->files.clear();  // release borrowed paths before any snapshot changes
            if (ok) {
                for (const auto& sample : batch_->documents) {
                    if (!sample.changed) continue;
                    const auto* live = primary;
                    if (sample.handle != kPrimary) {
                        const auto* mount = mounts.Find(sample.handle);
                        live = mount && mount->doc ? &mount->watch : nullptr;
                    }
                    if (live && live->revision == sample.watch.revision) reload(sample.handle);
                }
            }
        }
        if (ticks_ < interval) return;
        ticks_ = 0;

        // Reuse the owned paths until a load or restamp changes this slot.
        auto& documents = batch_->documents;
        size_t count = 0;
        auto add = [&](Handle handle, const UiDocumentWatch& watch) {
            if (count == documents.size()) documents.emplace_back();
            auto& slot = documents[count++];
            if (slot.handle != handle || slot.watch.revision != watch.revision)
                slot = {handle, watch};
        };
        if (primary) add(kPrimary, *primary);
        for (const auto& [handle, mount] : mounts.Entries())
            if (mount.doc) add(handle, mount.watch);
        documents.resize(count);
        if (count == 0) return;
        pending_ = io.SubmitBlocking([batch = batch_, changed] {
            for (auto& sample : batch->documents) sample.changed = changed(sample.watch, &batch->files);
            return true;
        });
    }
};

}  // namespace Vixen::RenderGraph
