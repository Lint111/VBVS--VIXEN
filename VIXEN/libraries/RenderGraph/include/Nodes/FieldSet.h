#pragma once
#include <cstdint>
#include <stdexcept>
namespace Vixen::RenderGraph::RecipeJit {
// Conservative union over the placed directory. Never drop a candidate
// because it was absent from last frame's camera or bounce requests.
struct FieldSet {
    uint32_t kinds=0, chunks=0, changed=0;
    void include(uint32_t kind,uint32_t slot,bool edited) {
        if (kind>3) throw std::invalid_argument("invalid placed field");
        kinds|=1u<<kind;
        if (kind!=3) chunks |= slot<32 ? 1u<<slot : UINT32_MAX;
        changed|=uint32_t(edited);
    }
    bool operator==(const FieldSet&) const = default;
};
}
