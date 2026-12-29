#pragma once
#include "FieldSet.h"
#include <spirv/unified1/spirv.hpp>
#include <array>
#include <vector>

namespace Vixen::RenderGraph::RecipeJit {
// The compiled primary already contains every interned kernel function.
// Patch the selection constants in a private copy. Descriptors, entry,
// instruction widths, names and unrelated specialization IDs stay intact.
inline std::vector<uint32_t> specialize(const std::vector<uint32_t>& source, FieldSet fields) {
    constexpr uint32_t first=100;
    const std::array values{fields.kinds,fields.chunks,fields.changed};
    std::array<uint32_t,values.size()> ids{};
    std::array<bool,values.size()> found{};
    auto code=source;
    if (code.size()<5 || code[0]!=spv::MagicNumber)
        throw std::invalid_argument("invalid recipe module");
    for (size_t at=5;at<code.size();) {
        const auto n=code[at]>>16;
        const auto op=spv::Op(code[at]&65535);
        if (!n || n>code.size()-at) throw std::invalid_argument("truncated module");
        if (op==spv::OpDecorate && n==4 && code[at+2]==spv::DecorationSpecId) {
            const auto k=code[at+3]-first;
            if (k<ids.size()) {
                if (ids[k]) throw std::invalid_argument("duplicate recipe spec ID");
                ids[k]=code[at+1];
            }
        }
        if (op==spv::OpSpecConstant && n==4) {
            for (size_t i=0;i<ids.size();++i) if (ids[i] && ids[i]==code[at+2]) {
                code[at+3]=values[i];
                found[i]=true;
            }
        }
        at+=n;
    }
    for (bool ok:found) if (!ok) throw std::invalid_argument("missing recipe spec constant");
    return code;
}
}
