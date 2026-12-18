// Copyright (C) 2025 Lior Yanai (eLiorg). Licensed under the MIT License.
#include "Core/FrameSyncScheduler.h"
#include "Core/ResourceAccessTracker.h"
#include "Core/NodeInstance.h"
#include <unordered_map>
#include <algorithm>
#include <cassert>
#include <optional>
#include <cstdio>
#include <string>

namespace Vixen::RenderGraph {

namespace {
struct Access {
    uint32_t group;
    AccessInfo scope;
    bool writes;
};

void MergeScope(AccessInfo& into, const AccessInfo& extra) {
    into.stage |= extra.stage;
    into.access |= extra.access;
}

FrameSyncSchedule Invalid(const ScheduleFault& fault) {
    FrameSyncSchedule s;
    s.fault = fault;
    return s;
}
} // namespace

FrameSyncSchedule BuildScheduleFromTimelines(
    const std::vector<ResourceTimeline>& timelines, uint32_t groupCount) {
    FrameSyncSchedule s;
    s.groups.resize(groupCount);
    for (uint32_t g = 0; g < groupCount; ++g) s.groups[g].groupId = g;

    // Keep the last exclusive access and every reader since it. Readers fan out
    // from the producer, the next write or layout transition joins them all.
    // One barrier per resource at the join changes an image layout only once.
    std::vector<Access> readers;
    for (const auto& tl : timelines) {
        readers.clear();
        std::optional<Access> exclusive;
        for (size_t i = 0; i < tl.accesses.size();) {
            const auto group = tl.accesses[i].groupId;
            if (group >= groupCount)
                return Invalid({ScheduleFaultKind::GroupOutOfRange, tl.resource, group, group});
            if (i && tl.accesses[i - 1].groupId > group)
                return Invalid({ScheduleFaultKind::OutOfOrderTimeline, tl.resource,
                                tl.accesses[i - 1].groupId, group});
            Access current{group, {}, false};
            // A stage can bind the same storage through several slots (including
            // separate reads and writes). Slot iteration order has no semantics.
            while (i < tl.accesses.size() && tl.accesses[i].groupId == group) {
                const auto kind = tl.accesses[i++].kind;
                if (kind == AccessKind::None) continue;
                const auto scope = ResolveAccess(kind);
                if (tl.isImage && current.scope.stage && current.scope.layout != scope.layout)
                    return Invalid({ScheduleFaultKind::ImageLayoutConflict, tl.resource, group, group});
                current.scope.layout = scope.layout;
                MergeScope(current.scope, scope);
                current.writes |= AccessWrites(kind);
            }
            if (!current.scope.stage) continue;

            const Access* prev = !readers.empty() ? &readers.back() :
                                 exclusive ? &*exclusive : nullptr;
            const bool transition = tl.isImage && prev &&
                                    prev->scope.layout != current.scope.layout;
            const bool join = current.writes || transition;
            AccessInfo source{};
            auto depend = [&](const Access& from) {
                const auto edge = static_cast<uint32_t>(s.edges.size());
                s.edges.push_back({from.group, group, tl.resource, from.group});
                s.groups[from.group].signalEdges.push_back(edge);
                s.groups[group].waitEdges.push_back(edge);
                source.layout = from.scope.layout;
                MergeScope(source, from.scope);
            };
            if (join && !readers.empty()) {
                for (const auto& reader : readers) depend(reader);
            } else if (exclusive) {
                depend(*exclusive);
            }
            if (source.stage) {
                s.groups[group].entryBarriers.push_back(
                    {tl.resource, source, current.scope, tl.isImage});
            }
            if (join) {
                readers.clear();
                exclusive = current;
            } else {
                readers.push_back(current);
            }
        }
    }
    s.timelineValuesPerFrame = groupCount;
    s.valid = true;
    return s;
}

std::string DescribeScheduleFault(const ScheduleFault& fault,
                                 const std::function<std::string(uint32_t)>& groupName,
                                 const std::function<std::string(const Resource*)>& resourceName) {
    if (fault.kind == ScheduleFaultKind::None) return {};
    const std::string res = resourceName(fault.resource);
    switch (fault.kind) {
    case ScheduleFaultKind::GroupOutOfRange:
        return "access to " + res + " by " + groupName(fault.groupA) +
               " is out of range: the group is not part of this schedule";
    case ScheduleFaultKind::OutOfOrderTimeline:
        return "out-of-order timeline for " + res + ": " + groupName(fault.groupA) +
               " is recorded before " + groupName(fault.groupB) +
               " but executes after it";
    case ScheduleFaultKind::ImageLayoutConflict:
        return "image layout conflict on " + res + ": " + groupName(fault.groupA) +
               " declares accesses that need different image layouts in the same group";
    case ScheduleFaultKind::None: break;
    }
    return {};
}

bool FrameSyncScheduler::Build(const std::vector<NodeInstance*>& executionOrder,
                               const ResourceAccessTracker& tracker,
                               const Resource* swapchainResource) {
    schedule_.Clear();
    failure_.clear();
    const uint32_t groupCount = static_cast<uint32_t>(executionOrder.size());

    std::unordered_map<Resource*, ResourceTimeline> byResource;
    for (uint32_t g = 0; g < groupCount; ++g) {
        NodeInstance* node = executionOrder[g];
        for (Resource* res : tracker.GetNodeResources(node)) {
            const ResourceAccessInfo* info = tracker.GetAccessInfo(res);
            if (!info) continue;

            // Only DECLARED GPU hazards participate in the timeline. An access is a real
            // GPU memory hazard iff it carries an explicit AccessKind (declared via an
            // INPUT_SLOT_SYNC / sync output slot). Plain accessKind=None accesses are NOT
            // GPU hazards — they are either handle/config passthroughs (device, command
            // pool, semaphores, the buffer-handle passthrough) OR CPU-side metadata reads
            // of an image handle (e.g. StorageBufferNode/DescriptorSetNode read the
            // swapchain IRenderTarget* only for extent/image-count at compile time). Baking
            // edges for these manufactured spurious write→read / WAR edges whose endpoint
            // group is a NON-submitting data node (which never signals its timeline value),
            // so a consumer waiting such an edge hangs forever — surfacing downstream as
            // VUID-vkQueuePresentKHR-pWaitSemaphores-03268. The swapchain image hazard is
            // itself expressed via a declared AccessKind (ComputeStorageWrite today; UI's
            // ColorAttachment kind arrives in M3), so the real swapchain edge survives this
            // gate; the untyped swapchain *metadata* reads are correctly excluded. We still
            // flag the swapchain timeline isImage so its barriers resolve image layouts.
            // (The acquire/present tagging below scans GetNodeResources independently, so it
            // is unaffected by which accesses enter the timeline.)
            const bool isSwapchain = (res == swapchainResource);
            bool hasDeclaredAccessHere = false;
            for (const ResourceAccess& a : info->accesses) {
                if (a.node == node && a.kind != AccessKind::None) { hasDeclaredAccessHere = true; break; }
            }
            if (!hasDeclaredAccessHere) continue;

            ResourceTimeline& tl = byResource[res];
            tl.resource = res;
            if (isSwapchain) tl.isImage = true;
            for (const ResourceAccess& a : info->accesses) {
                if (a.node != node) continue;
                if (a.kind == AccessKind::None) continue;  // only declared GPU hazards
                tl.accesses.push_back({g, a.kind});
            }
        }
    }

    std::vector<ResourceTimeline> timelines;
    timelines.reserve(byResource.size());
    for (auto& [res, tl] : byResource) {
        std::sort(tl.accesses.begin(), tl.accesses.end(),
                  [](const ResourceAccessPoint& x, const ResourceAccessPoint& y) {
                      return x.groupId < y.groupId;
                  });
        timelines.push_back(std::move(tl));
    }

    schedule_ = BuildScheduleFromTimelines(timelines, groupCount);
    if (!schedule_.valid) {
        const auto groupName = [&](uint32_t g) {
            return g < groupCount ? "node '" + executionOrder[g]->GetInstanceName() + "' (group " + std::to_string(g) + ")"
                                  : "group " + std::to_string(g);
        };
        const auto resourceName = [&](const Resource* res) {
            std::string who;
            if (const auto* info = tracker.GetAccessInfo(const_cast<Resource*>(res))) {
                for (const auto& a : info->accesses) {
                    if (!a.node) continue;
                    const auto& n = a.node->GetInstanceName();
                    if (who.find("'" + n + "'") == std::string::npos) who += (who.empty() ? "" : ", ") + ("'" + n + "'");
                }
            }
            char addr[32];
            std::snprintf(addr, sizeof addr, "%p", static_cast<const void*>(res));
            return "resource " + std::string(addr) + (who.empty() ? "" : " (accessed by " + who + ")");
        };
        failure_ = DescribeScheduleFault(schedule_.fault, groupName, resourceName);
        return false;
    }
    for (uint32_t g = 0; g < groupCount; ++g) schedule_.groups[g].node = executionOrder[g];

    if (swapchainResource) {
        int first = -1, last = -1;
        for (uint32_t g = 0; g < groupCount; ++g) {
            const auto res = tracker.GetNodeResources(executionOrder[g]);
            if (std::find(res.begin(), res.end(),
                          const_cast<Resource*>(swapchainResource)) != res.end()) {
                if (first < 0) first = static_cast<int>(g);
                last = static_cast<int>(g);
            }
        }
        if (first >= 0) schedule_.groups[first].swapchainAcquireWait = true;
        if (last  >= 0) schedule_.groups[last].swapchainPresentSignal = true;

        // WSI TIMELINE LAW (schedule-build-time invariant):
        // The swapchain acquire (imageAvailable) and present (renderComplete) synchronisation
        // points are BINARY semaphore boundaries — they must NEVER be expressed as timeline
        // SyncEdges on the swapchain resource.  Binary and timeline semaphores are distinct
        // objects with distinct signalling semantics; a timeline edge on the acquire/present
        // boundary would bypass the WSI contract and produce VUID errors.
        //
        // The acquire group's binary wait (swapchainAcquireWait) is independent of timeline
        // waitEdges: an edge from a "pre-acquire" group on the swapchain resource would mean
        // a non-WSI group signals the acquire semaphore value — which never happens.
        // The present group's binary signal (swapchainPresentSignal) is independent of
        // timeline signalEdges on the swapchain resource for the same reason.
        //
        // This assert fires at schedule-build time (cheap, not a hot-path check) if the
        // edge-baking logic ever incorrectly creates a timeline edge where the ONLY shared
        // resource is the swapchain AND one endpoint is the acquire or present group.
        if (first >= 0 && last >= 0) {
            const uint32_t acquireGroupId = static_cast<uint32_t>(first);
            const uint32_t presentGroupId = static_cast<uint32_t>(last);
            for (const SyncEdge& e : schedule_.edges) {
                if (e.resource != swapchainResource) continue;
                // A timeline edge whose TO-group is the acquire group would mean a pre-acquire
                // node must signal a timeline value before the acquire group can proceed —
                // but the acquire group's GPU work is already gated by the BINARY imageAvailable.
                // A timeline edge whose FROM-group is the present group would mean the present
                // group is expected to signal a timeline value AFTER present — meaningless since
                // present owns the binary renderComplete signal, not a timeline signal.
                (void)acquireGroupId; (void)presentGroupId;
                assert(e.toGroup != acquireGroupId
                    && "WSI law violated: timeline SyncEdge targets the swapchain-acquire group; "
                       "imageAvailable is a binary boundary — never a timeline wait.");
                assert(e.fromGroup != presentGroupId
                    && "WSI law violated: timeline SyncEdge originates from the swapchain-present group; "
                       "renderComplete is a binary boundary — never a timeline signal.");
            }
        }
    }
    return schedule_.valid;
}

} // namespace Vixen::RenderGraph
