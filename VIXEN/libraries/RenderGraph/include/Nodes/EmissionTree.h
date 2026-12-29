#pragma once
#include <glm/glm.hpp>
#include <array>
#include <algorithm>
#include <bitset>
#include <span>
#include <cmath>

namespace Vixen::RenderGraph::DistanceBricks {

constexpr float Pi=3.14159265358979323846f;
// Mean outward normal carries both the dominant axis and its coherence.
// Closed isotropic sources have a zero first moment.
struct Moment {
    glm::vec3 center{};
    float power{};
    glm::vec3 normal{};
    float radius{};
    bool operator==(const Moment&) const = default;
};

inline Moment Combine(std::span<const Moment> children) {
    Moment m;
    for (auto& c:children) {
        m.center+=c.power*c.center;
        m.normal+=c.power*c.normal;
        m.power+=c.power;
    }
    if (m.power>0) {
        m.center/=m.power;
        m.normal/=m.power;
        for (auto& c:children) if (c.power>0)
            m.radius=std::max(m.radius,glm::length(c.center-m.center)+c.radius);
    }
    return m;
}

// Gradient at the trilinear centre, zero crossing on its tangent plane.
// Integrate projected area on the dominant axis. Share grazing cells
// according to the fraction of the four parallel edges that cross.
inline Moment Surface(const float* d,glm::vec3 low,glm::vec3 step) {
    auto [lo,hi]=std::minmax_element(d,d+8);
    if (*lo>=0 || *hi<0) return {};
    glm::vec3 g{};
    float value=0;
    for (int i=0;i<8;++i) {
        value+=d[i];
        for (int a=0;a<3;a++) g[a]+=(i&(1<<a)) ? d[i] : -d[i];
    }
    g/=(4.f*step);
    float slope=glm::length(g);
    if (!(slope>0)) return {};
    glm::vec3 n=g/slope;
    int axis=std::abs(n.x)>std::abs(n.y) ? 0 : 1;
    if (std::abs(n.z)>std::abs(n[axis])) axis=2;
    int bit=1<<axis,crossings=0;
    for (int i=0;i<8;++i) if (!(i&bit) && (d[i]<0)!=(d[i|bit]<0)) ++crossings;
    float area=.25f*crossings*step[(axis+1)%3]*step[(axis+2)%3]/std::abs(n[axis]);
    auto p=low+glm::clamp(.5f*step-n*(value/(8.f*slope)),glm::vec3(0),step);
    return {p,Pi*area,n,glm::length(step)};
}

inline unsigned Octant(unsigned x,unsigned y,unsigned z,unsigned shift) {
    return ((x>>shift)&1u)|(((y>>shift)&1u)<<1)|(((z>>shift)&1u)<<2);
}

// Same order as the distance mip chain. Each 2-cell leaf owns eight voxels.
struct BrickPower {
    std::array<Moment,512> voxels{};
    std::array<Moment,73> mip{};
    std::bitset<73> dirty{};
    void set(unsigned x,unsigned y,unsigned z,Moment v) {
        unsigned a=Octant(x,y,z,2),b=8*a+Octant(x,y,z,1);
        auto& old=voxels[8*b+Octant(x,y,z,0)];
        if (old==v) return;
        old=v;
        dirty.set(9+b).set(1+a).set(0);
    }
    size_t reduce() {
        size_t count=dirty.count();
        for (int i=72;i>=0;--i) if (dirty[i])
            mip[i]=Combine({i>=9 ? voxels.data()+8*(i-9) : mip.data()+8*i+1,8});
        dirty.reset();
        return count;
    }
};

} // namespace Vixen::RenderGraph::DistanceBricks
