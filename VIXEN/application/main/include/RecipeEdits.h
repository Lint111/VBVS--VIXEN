#pragma once

#include "Recipe/RecipeRegistry.h"
#include <map>
#include <memory>
#include <set>
#include <string>
#include <string_view>
#include <vector>

// Frame-owned. Drafts are available for validating subsequent references, but
// only the worker's analysed snapshot can replace the live registry.
class RecipeEdits {
    using Registry = Vixen::SVO::RecipeRegistry;
    using Result = Registry::RegisterResult;
    std::unique_ptr<Registry> drafts;
    std::map<uint32_t, std::string> errors;
    std::set<uint32_t> pending;
    std::vector<uint32_t> active;
    bool isolate = false;

    // Also walk unchanged intermediate callers. Registration checks cycles.
    template<class Visit>
    void Dependencies(uint32_t id, Visit&& visit) const {
        Registry::VisitDependencies(*drafts->Get(id), [&](uint32_t child) {
            Dependencies(child, visit);
            visit(child);
            return Result::Ok;
        });
    }

public:
    struct Batch {
        std::shared_ptr<Registry> registry;
        std::vector<uint32_t> ids;
    };

    Result Submit(const Registry& live, uint32_t id, const Registry::RecipeEntry& row, bool replace) {
        if (!drafts) drafts = std::make_unique<Registry>(live);
        auto result = replace ? drafts->Replace(id, row) : drafts->Register(id, row);
        if (result != Result::Ok) {
            if (pending.empty() && errors.empty()) drafts.reset();
            return result;
        }
        pending.insert(id);
        for (const auto& [caller, reason] : errors)
            Dependencies(caller, [&](uint32_t child) {
                if (child == id) pending.insert(caller);
            });
        return result;
    }

    // An explicit retry with no new mutation targets the last failed request.
    void Retry() {
        if (pending.empty()) pending.insert(active.begin(), active.end());
    }

    Batch Begin(const Registry& live) {
        active.clear();
        // In the ordinary case every draft belongs to this batch. Avoid
        // copying the whole registry once per dirty id on the frame thread.
        if (drafts && errors.empty() && !isolate && !pending.empty()) {
            active.assign(pending.begin(), pending.end());
            return {std::make_shared<Registry>(*drafts), active};
        }
        auto candidate = std::make_shared<Registry>(live);
        auto remaining = pending;
        auto include = [&](uint32_t id) {
            if (!remaining.erase(id)) return;
            bool blocked = false;
            Dependencies(id, [&](uint32_t child) {
                if (errors.contains(child) && !pending.contains(child)) blocked = true;
            });
            if (blocked) {
                errors[id] = "dependency rejected";
                pending.erase(id);
                return;
            }
            if (isolate && !active.empty()) return;
            const auto& row = *drafts->Get(id);
            auto result = candidate->Get(id) ? candidate->Replace(id, row) : candidate->Register(id, row);
            if (result != Result::Ok) {
                errors[id] = "draft incompatible with published dependencies";
                pending.erase(id);
                return;
            }
            active.push_back(id);
        };
        for (auto id : std::vector<uint32_t>(pending.begin(), pending.end())) {
            Dependencies(id, include);
            include(id);
        }
        if (active.empty() && pending.empty() && !errors.empty()) {
            candidate.reset();
            isolate = false;
        }
        return {std::move(candidate), active};
    }

    // Reader compilation can reject a whole registry without identifying a
    // row. Only on failure, replay coalesced edits one at a time, leaves first.
    void Reject(std::string_view reason) {
        if (active.size() > 1) {
            isolate = true;
            return;
        }
        for (auto id : active) {
            errors[id] = reason;
            pending.erase(id);
        }
        isolate = !pending.empty();
    }

    std::string_view Error(uint32_t id) const {
        auto it = errors.find(id);
        return it == errors.end() ? std::string_view{} : it->second;
    }

    void Accept(Registry& live, Registry&& result) {
        live = std::move(result);
        for (auto id : active) {
            errors.erase(id);
            pending.erase(id);
        }
        active.clear();
        if (pending.empty()) {
            isolate = false;
            if (errors.empty()) drafts.reset();
        }
    }

    void RejectAll(std::string_view reason) {
        active.assign(pending.begin(), pending.end());
        for (auto id : active) errors[id] = reason;
        pending.clear();
        isolate = false;
    }

    const std::vector<uint32_t>& ActiveIds() const { return active; }
    bool empty() const { return pending.empty(); }
};
