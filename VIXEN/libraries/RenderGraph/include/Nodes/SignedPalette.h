#pragma once
#include <cmath>
#include <vector>
namespace Vixen::RenderGraph::RecipeJit {
// The study has exactly two immutable Delta::Get payloads. Part transforms
// and edit bounds stay per placement. The shader indexes backwards from
// the Part table. A user-defined brush would need a content key here.
inline std::vector<int> compactPages(auto& parts) {
    bool positive=false,negative=false;
    for(const auto& p:parts) {
        positive|=p.cut>0;
        negative|=p.cut<0;
    }
    std::vector<int> result;
    if(positive) result.push_back(1);
    if(negative) result.push_back(-1);
    for(auto& p:parts) {
        if(p.cut>0) p.cut=float(result.size());
        if(p.cut<0) p.cut=-1.f;
    }
    return result;
}
}
