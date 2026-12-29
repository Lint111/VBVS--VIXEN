#pragma once
#include "MipBake.h"

// brickscale1, edge=8 case. One signed page for an altered rest-space
// region. The two signs have different min hierarchies. Negating a bound
// from the other hierarchy would give an upper bound and miss thin cuts.
namespace Delta {
using namespace Vixen::SVO;
constexpr unsigned Edges=8*9*9, Words=Edges+2*kDistancePageNodes;
using Page=std::array<float,Words>;
inline Page Bake(bool subtract) {
    auto corner=[&](glm::uvec3 p) {
        glm::vec3 q=glm::abs(glm::vec3(p)-4.f);
        float d=(std::max({q.x,q.y,q.z})-2.f)*.04f;
        return glm::unpackHalf2x16(glm::packHalf2x16({subtract ? -d : d,0.f})).x;
    };
    Page page{};
    for (unsigned i=0;i<Edges;++i) {
        glm::uvec3 p(i%8,i/8%9,i/72);
        page[i]=std::bit_cast<float>(glm::packHalf2x16({corner(p),corner(p+glm::uvec3(1,0,0))}));
    }
    MipPool pool;
    pool.samples.resize(1);
    std::vector<ChildDescriptor> tree(1);
    BakeDistancePage(tree,pool,0,corner,true);
    static_assert(sizeof(MipSample)==2*sizeof(float));
    std::memcpy(page.data()+Edges,pool.samples.data(),sizeof(MipSample)*kDistancePageNodes);
    // Certify every cell at each selectable footprint. Min and max with
    // the actual recipe value are both monotone in the signed operand.
    for (unsigned i=0;i<512;++i) {
        auto octant=[&](int bit){return ((i>>bit)&1u)|(((i>>(bit+3))&1u)<<1)|(((i>>(bit+6))&1u)<<2);};
        unsigned q=octant(2);
        for (unsigned node:{0u,1u+q,9u+8*q+octant(1)}) {
            float bound=page[Edges+2*node];
            for (unsigned k=0;k<8;++k) {
                glm::uvec3 p(i%8,i/8%8,i/64);
                float value=corner(p+glm::uvec3(k&1,k>>1&1,k>>2));
                if (!(bound<=value)) throw std::runtime_error("delta mip overestimated cell");
            }
        }
    }
    std::printf("[MIP] subtract=%d cells=512 levels=3 corners=12288 ok\n",int(subtract));
    return page;
}
inline const Page& Get(bool subtract) {
    if (subtract) {static const Page cut=Bake(true);return cut;}
    static const Page add=Bake(false);return add;
}
}
