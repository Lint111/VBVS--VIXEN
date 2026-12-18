// Copyright (C) 2025 Lior Yanai (eLiorg). Licensed under the MIT License.
#pragma once

#include "Core/FrameSyncSchedule.h"
#include <functional>
#include <string>
#include <vector>

namespace Vixen::RenderGraph {

class GraphTopology;
class ResourceAccessTracker;
class NodeInstance;

[[nodiscard]] FrameSyncSchedule BuildScheduleFromTimelines(
    const std::vector<ResourceTimeline>& timelines, uint32_t groupCount);

/// One-line, human-readable cause of a refused timeline: names the resource (through `resourceName`),
/// the groups (through `groupName`) and which rule was broken. Empty when the schedule is valid.
[[nodiscard]] std::string DescribeScheduleFault(
    const ScheduleFault& fault,
    const std::function<std::string(uint32_t)>& groupName,
    const std::function<std::string(const Resource*)>& resourceName);

class FrameSyncScheduler {
public:
    bool Build(const std::vector<NodeInstance*>& executionOrder,
               const ResourceAccessTracker& tracker,
               const Resource* swapchainResource = nullptr);
    void Clear() { schedule_.Clear(); }
    [[nodiscard]] const FrameSyncSchedule& GetSchedule() const { return schedule_; }
    [[nodiscard]] bool IsBuilt() const { return schedule_.valid; }
    /// Why the last Build() returned false (empty after a successful Build).
    [[nodiscard]] const std::string& GetFailure() const { return failure_; }
private:
    FrameSyncSchedule schedule_;
    std::string failure_;
};

} // namespace Vixen::RenderGraph
