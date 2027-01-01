#pragma once
#include "Nodes/InstanceBoundDerivation.h"
#include "SdfRecipes.h"
#include "Generated/LodBand.g.hpp"
#include "Recipe/RecipeServices.h"
#include "Recipe/generated/SdfCoreKernels.g.hpp"
#include "Look/LookResolver.h"
#include "Nodes/TileBinViewProjection.h"
#include <cfloat>
#include <oneapi/tbb/parallel_invoke.h>

#include <glm/gtc/packing.hpp>
#include <bit>
#include <cstring>
#include <map>
#include "Grove.h"
#include "FieldSet.h"
#include "RecipeSchedule.h"

namespace Vixen::RenderGraph::RecipeJit { struct Module; }

namespace Vixen::RenderGraph::DistanceBricks {

constexpr unsigned Edge = 64;
constexpr unsigned Side = 256;
using Vixen::SVO::Recipe::SdfInstruction;
using Vixen::SVO::Recipe::SdfOpCode;

struct PowerField;
struct SolidBox {
    glm::vec3 low{},high{};
    bool valid() const { return glm::all(glm::lessThan(low,high)); }
    double volume() const {
        auto d=glm::dvec3(high)-glm::dvec3(low);
        return valid() ? d.x*d.y*d.z : 0.;
    }
};

// Only literal closed programs qualify. Keep an inner box of the first
// primitive, then intersect it with one half-space outside each cutter.
// Every surviving point therefore satisfies max(A,-B) < 0 after inset.
inline SolidBox RecipeSolid(std::span<const SdfInstruction> code) {
    if (code.empty() || code.size()%2==0) return {};
    SolidBox box;
    for (size_t i=0;i<code.size();) {
        const auto& op=code[i++];
        if (op.inputMask || op.paramMask) return {};
        const auto* d=op.data;
        glm::vec3 c,r;
        if (op.opCode==uint8_t(SdfOpCode::Sphere)) {
            c={d[0],d[1],d[2]};
            r=glm::vec3(d[3]*(i==1 ? .5f : 1.f));
        } else if (op.opCode==uint8_t(SdfOpCode::RoundedBox) && d[3]>=0) {
            c={d[4],d[5],d[6]};
            r=glm::vec3(d[0],d[1],d[2])-(i==1 ? d[3] : 0.f);
        } else return {};
        if (!glm::all(glm::greaterThan(r,glm::vec3(0)))) return {};
        if (i==1) { box={c-r,c+r}; continue; }
        const auto& cut=code[i++];
        if (cut.opCode!=uint8_t(SdfOpCode::Subtract) || cut.inputMask || cut.paramMask) return {};
        SolidBox best;
        for(int k=0;k<3;++k) {
            auto left=box,right=box;
            left.high[k]=std::min(left.high[k],c[k]-r[k]);
            right.low[k]=std::max(right.low[k],c[k]+r[k]);
            if (left.volume()>best.volume()) best=left;
            if (right.volume()>best.volume()) best=right;
        }
        box=best;
    }
    return box;
}
struct Block {
    glm::vec3 low, high;
    std::vector<SdfInstruction> expression;
    std::vector<float> parameters;
    std::shared_ptr<const PowerField> emission;
    SolidBox solid;
};

}
#include "Nodes/VoxelPower.h"
namespace Vixen::RenderGraph::DistanceBricks {

using Blocks = std::vector<std::shared_ptr<const Block>>;
struct Atlas {
    std::map<uint32_t, uint32_t> first;
    Blocks blocks;
    std::vector<uint32_t> selectors;
};

inline Atlas Bake(const Vixen::SVO::RecipeRegistry& registry, const RecipeBoundSpheres& bounds,
                  const Atlas& previous) {
    Atlas result;
    for (uint32_t id:registry.Ids()) {
        const auto& entry=*registry.Get(id);
        const auto& bound=bounds.at(id);
        const auto code=entry.DrawnProgram();
        const bool emits=std::ranges::any_of(code,[](const SdfInstruction& i){
            return i.opCode==uint8_t(SdfOpCode::Output) &&
                i.data[0]==float(Vixen::SVO::RecipeOutputInstructionChannelFor(Vixen::SVO::SEM_EMISSION));
        });
        const auto first=result.blocks.size();
        result.first.emplace(id,uint32_t(first));
        auto append=[&](size_t begin,size_t end,glm::vec3 lo,glm::vec3 hi) {
            if (!(bound.radius>0.f) || begin>=end) throw std::runtime_error("missing closed recipe bound");
            auto expr=std::span(code).subspan(begin,end-begin);
            if (auto old=previous.first.find(id); old!=previous.first.end()) {
                size_t index=old->second+result.blocks.size()-first;
                if (index<previous.blocks.size()) {
                    const auto& b=previous.blocks[index];
                    if (b->low==lo && b->high==hi && b->parameters==entry.parameterValues &&
                        bool(b->emission)==emits && (!emits ||
                         (b->emission->program.size()==code.size() &&
                          !std::memcmp(b->emission->program.data(),code.data(),code.size()*sizeof(SdfInstruction)))) &&
                        b->expression.size()==expr.size() &&
                        !std::memcmp(b->expression.data(),expr.data(),expr.size_bytes())) {
                        result.blocks.push_back(b);
                        return;
                    }
                }
            }
            auto block=std::make_shared<Block>();
            block->low=lo;
            block->high=hi;
            block->expression.assign(expr.begin(),expr.end());
            if (expr.size()==code.size()) block->solid=RecipeSolid(expr);
            block->parameters=entry.parameterValues;
            if (emits) block->emission=BakePower(entry,code,*block,nullptr);
            result.blocks.push_back(block);
        };
        if (bound.field && !bound.field->calls.empty()) {
            for (const auto& call:bound.field->calls) append(call.begin,call.end,call.low,call.high);
        } else append(0,code.size(),bound.center-bound.radius,bound.center+bound.radius);
    }
    return result;
}

// Zero denotes the projected box itself. A positive radius selects a
// sphere around Part::center without increasing the 24-word stride.
struct RayBound {
    enum class Kind { Box, Sphere };
    static constexpr uint32_t sphereMask=1u<<5; // after the five provider bits
    float radius=0;
    Kind kind() const { return radius>0 ? Kind::Sphere : Kind::Box; }
};

struct Part {
    glm::vec3 low;
    RayBound bound;
    glm::vec3 high;
    uint32_t owner;
    float scale;
    uint32_t chunk;
    // A plant part stores a local ellipsoid frame. Radius along its
    // second axis is half its length. Wind shears the complete plant.
    uint32_t kind=0; // field, trunk, leaf, planet, stored
    bool usesRecipe() const { return kind < 3; }
    float phase=0;
    glm::vec3 center{};
    float rootY=0;
    glm::vec3 axis{};
    float cut=0;
    glm::vec3 radii{};
    float cellScale=0;

    void chooseBound(glm::vec3 origin, float radius) {
        // Isotropic ray hit probability scales with surface area. The
        // measured sphere / slab cost on the 3060 Laptop was 1.0093.
        const auto size=glm::dvec3(high)-glm::dvec3(low);
        const double area=2.*(size.x*size.y+size.x*size.z+size.y*size.z);
        const double sphere=4.*3.141592653589793*double(radius)*radius;
        bound={};
        if (radius>0 && 1.01*sphere<area) {
            center=origin;
            bound.radius=radius;
        }
    }
};
static_assert(sizeof(Part)==24*sizeof(float));

struct List {
    std::vector<uint32_t> offsets;
    struct Entry { uint32_t part; float nearDepth; };
    std::vector<Entry> entries;
};

struct Projection {
    glm::vec3 x, y, z;
    glm::vec3 translate;
    glm::vec2 scale, bias;
    glm::ivec2 size;
    bool perspective;
};

// A single orthographic bin can otherwise contain the entire mine. Use
// monotone split planes at center quantiles for multi-scale worlds. This
// changes indexing only. Solar launch coordinates remain area-uniform.
struct SunCuts {
    float x[Side]{}, y[Side]{};
    glm::vec3 u{},v{};
    uint32_t active=0;
    SunCuts(const std::vector<Part>& parts,const Projection& view) {
        if (std::min(view.scale.x,view.scale.y)>.001f || parts.empty()) return;
        active=1;
        u=view.x;
        v=view.y;
        std::vector<float> coords(parts.size());
        auto fill=[&](float* out,glm::vec3 axis) {
            for (size_t i=0;i<parts.size();++i)
                coords[i]=glm::dot(.5f*(parts[i].low+parts[i].high),axis);
            std::sort(coords.begin(),coords.end());
            for (size_t j=1;j<Side;++j) out[j]=coords[j*coords.size()/Side];
        };
        fill(x,u); fill(y,v);
    }
    glm::vec2 bin(glm::vec2 p) const {
        return {float(std::upper_bound(x+1,x+Side,p.x)-x-1),
                float(std::upper_bound(y+1,y+Side,p.y)-y-1)};
    }
};
static_assert(sizeof(SunCuts)==519*4);
// The same threaded ESVO feeds both projections and the lighting traversal.
// A cell owns its large payloads first, then its occupied octants in bit
// order. Each source occurs once. Escape skips the entire subtree. The node
// index and level also identify where a level-specific summary can be attached.
struct Branch {
    glm::vec3 low;
    uint32_t link; // cell escape or terminal priority
    glm::vec3 high;
    uint32_t tag;

    static constexpr uint32_t cell = 1u << 31;
    bool isCell() const { return (tag & cell) != 0; }
    uint32_t next(uint32_t i) const { return isCell() ? link : i+1; }
    uint32_t childMask() const { return tag & 255u; }
    uint32_t level() const { return (tag & ~cell) >> 8; }
};
static_assert(sizeof(Branch) == 8*sizeof(float));

// A centred root joins the eight signed octants. Below it every split is
// on an absolute power-of-two grid, independent of the occupied envelope.
struct CellAddress {
    glm::dvec3 grid{};
    int exponent{};
    uint32_t owner=UINT32_MAX, ordinal=0;
    bool operator==(const CellAddress&) const = default;

    uint64_t key() const {
        // All 64 bits are a fingerprint. Keep the full tuple for CPU
        // identity checks, including cells beyond 19-bit planet coordinates.
        uint64_t h=14695981039346656037ull;
        auto mix=[&](uint64_t word) {
            for (int i=0;i<8;++i) {
                h=(h^(word&255))*1099511628211ull;
                word>>=8;
            }
        };
        mix(uint32_t(exponent));
        for(int i=0;i<3;++i) mix(std::bit_cast<uint64_t>(grid[i]==0 ? 0. : grid[i]));
        mix((uint64_t(owner)<<32)|ordinal);
        return h;
    }
};

// The terminal link is free (its successor is always the next record).
// Put the historical first-blocker priority there. Provisional nearest
// hits also affect march spacing, so the order must include every part.
// Partition only a temporary permutation. No interior nodes are generated.
inline void RankTerminals(std::span<Branch> nodes, size_t count) {
    struct Item {
        glm::vec3 lo;
        uint32_t node;
        glm::vec3 hi;
        uint32_t part;
    };
    std::vector<Item> order;
    order.reserve(count);
    for (uint32_t i=0;i<nodes.size();++i)
        if (!nodes[i].isCell()) order.push_back({nodes[i].low,i,nodes[i].high,nodes[i].tag});
    auto split=[&](auto& self, size_t begin, size_t end) -> void {
        if (end-begin<2) return;
        glm::vec3 lo=order[begin].lo, hi=order[begin].hi;
        for (size_t i=begin+1;i<end;++i) {
            lo=glm::min(lo,order[i].lo);
            hi=glm::max(hi,order[i].hi);
        }
        auto d=hi-lo;
        int axis=d.x>d.y ? 0 : 1;
        if (d.z>d[axis]) axis=2;
        auto less=[axis](const Item& a,const Item& b) {
            float x=a.lo[axis]+a.hi[axis], y=b.lo[axis]+b.hi[axis];
            return x<y || (x==y && a.part<b.part);
        };
        if (end==begin+2) {
            if (less(order[begin+1],order[begin])) std::swap(order[begin],order[begin+1]);
            return;
        }
        size_t mid=(begin+end)/2;
        std::nth_element(order.begin()+begin,order.begin()+mid,order.begin()+end,less);
        if (end-begin>=2048) {
            oneapi::tbb::parallel_invoke([&]{self(self,begin,mid);},[&]{self(self,mid,end);});
        } else {
            self(self,begin,mid);
            self(self,mid,end);
        }
    };
    split(split,0,order.size());
    for (uint32_t rank=0;rank<order.size();++rank) nodes[order[rank].node].link=rank;
}

struct SpatialTree {
    std::vector<Branch> nodes;
    std::vector<CellAddress> addresses;
    std::vector<uint32_t> terminals;
    glm::dvec3 worldOrigin{};
    size_t count;

    // Changes to the evaluator can leave every placement intact. This
    // index contains only bounds and stable addresses into the current rows.
    bool matches(std::span<const Part> parts) const {
        if (parts.size()!=count) return false;
        for (const auto& node:nodes) {
            if (node.isCell()) continue;
            const auto& p=parts[node.tag];
            if (node.low!=p.low || node.high!=p.high) return false;
        }
        return true;
    }

    explicit SpatialTree(std::span<const Part> parts,glm::dvec3 offset={})
        : worldOrigin(offset),count(parts.size()) {
        if (parts.empty()) return;
        if (count > UINT16_MAX) throw std::length_error("ESVO terminal priority overflow");
        nodes.reserve(2*count);
        addresses.reserve(2*count);
        terminals.resize(count);
        std::vector<uint32_t> ordinal(count);
        std::unordered_map<uint32_t,uint32_t> nextOrdinal;
        glm::vec3 low(FLT_MAX), high(-FLT_MAX);
        std::vector<uint32_t> order(count), scratch(count);
        std::vector<uint8_t> bucket(count);
        for (uint32_t i=0; i<count; ++i) {
            order[i]=i;
            ordinal[i]=nextOrdinal[parts[i].owner]++;
            low=glm::min(low,parts[i].low);
            high=glm::max(high,parts[i].high);
        }
        // Use a cube for addressing and tight occupied bounds for rejection.
        // A terminal payload may cover a whole subtree. Neither walker needs
        // to read the source's recipe, pages or finer geometry to select it.
        auto payload = [&](uint32_t id) {
            const auto& p=parts[id];
            const auto size=glm::dvec3(p.high)-glm::dvec3(p.low);
            const int e=int(std::ceil(std::log2(std::max({size.x,size.y,size.z,1.e-12}))));
            const auto center=offset+glm::dvec3(p.low)+size*.5;
            addresses.push_back({glm::floor(center/std::ldexp(1.,e)),e,p.owner,ordinal[id]});
            terminals[id]=uint32_t(nodes.size());
            nodes.push_back({p.low,0,p.high,id});
        };
        auto build = [&](auto& self, size_t begin, size_t end, glm::dvec3 origin,
                         double side, uint32_t level) -> void {
            if (end==begin+1) {
                payload(order[begin]);
                return;
            }
            const double half=side*.5;
            const glm::dvec3 mid=origin+half;
            glm::vec3 lo(FLT_MAX), hi(-FLT_MAX);
            // Bucket zero stays at this level. The others are octant + 1.
            size_t sizes[9]{};
            uint32_t mask=0;
            for (size_t i=begin; i<end; ++i) {
                const auto& p=parts[order[i]];
                lo=glm::min(lo,p.low);
                hi=glm::max(hi,p.high);
                uint32_t octant=0;
                // Loose octants: split on the centre, while a large
                // straddler stays here. Children reject against the full
                // occupied union, never the nominal half cube.
                auto size=p.high-p.low;
                const bool fits=end-begin>3 && level<52 && half>0 && std::max({size.x,size.y,size.z})<half;
                for (int axis=0;axis<3;++axis)
                    if (offset[axis]+(double(p.low[axis])+p.high[axis])*.5>=mid[axis]) octant|=1u<<axis;
                if (fits) mask|=1u<<octant;
                bucket[i]=uint8_t(fits ? octant+1 : 0);
                ++sizes[bucket[i]];
            }
            const size_t root=nodes.size();
            addresses.push_back({origin/side,std::ilogb(side)});
            nodes.push_back({lo,0,hi,Branch::cell | (level<<8) | mask});
            size_t cursor[9]{begin};
            for (unsigned b=1;b<9;++b) cursor[b]=cursor[b-1]+sizes[b-1];
            for (size_t i=begin;i<end;++i) scratch[cursor[bucket[i]]++]=order[i];
            std::copy_n(scratch.begin()+begin,end-begin,order.begin()+begin);
            for (size_t i=begin;i<cursor[0];++i) payload(order[i]);
            for (uint32_t bits=mask;bits;bits&=bits-1) {
                const auto child=std::countr_zero(bits);
                auto corner=origin;
                for (int axis=0;axis<3;++axis)
                    if (child & (1<<axis)) corner[axis]=mid[axis];
                self(self,cursor[child],cursor[child+1],corner,half,level+1);
            }
            nodes[root].link=uint32_t(nodes.size());
        };
        const auto reach=glm::max(glm::abs(offset+glm::dvec3(low)),glm::abs(offset+glm::dvec3(high)));
        const double half=std::exp2(std::ceil(std::log2(std::max({reach.x,reach.y,reach.z,1.e-12}))));
        build(build,0,count,glm::dvec3(-half),2.*half,0);
        RankTerminals(nodes,count);
    }
};

inline List Bin(const SpatialTree& tree,const Projection& view,const SunCuts* cuts=nullptr,float pixel=.125f) {

    struct Rect { glm::ivec2 low, high, first, last; List::Entry entry; };
    const bool masked=tree.count<=65536;
    std::vector<Rect> boxes;
    boxes.reserve(tree.count);
    for (size_t cursor=0;cursor<tree.nodes.size();) {
        const auto first=cursor;
        const auto& node=tree.nodes[first];
        cursor=node.next(uint32_t(first));
        auto center = (node.low+node.high)*.5f;
        auto radius = (node.high-node.low)*.5f;
        glm::vec3 p = glm::vec3(glm::dot(center,view.x),glm::dot(center,view.y),
                                glm::dot(center,view.z)) + view.translate;
        glm::vec3 extent(glm::dot(radius,glm::abs(view.x)),glm::dot(radius,glm::abs(view.y)),
                         glm::dot(radius,glm::abs(view.z)));
        glm::vec3 error{};
        float nearZ = p.z-extent.z, farZ = p.z+extent.z;
        // Account for cancellation in the center, dot, translation and radius
        // before sorting. Round the whole projected box outwards at large origins.
        if (view.perspective) {
            auto magnitude = glm::max(glm::abs(node.low),glm::abs(node.high));
            error = 16.f * FLT_EPSILON * (glm::abs(view.translate) + glm::vec3(
                glm::dot(magnitude,glm::abs(view.x)),glm::dot(magnitude,glm::abs(view.y)),
                glm::dot(magnitude,glm::abs(view.z))) + 1.f);
            extent += error;
            nearZ -= error.z;
            farZ += error.z;
        }
        glm::vec2 a = glm::vec2(p-extent), b = glm::vec2(p+extent);
        if (view.perspective) {
            if (farZ <= 0.f) continue;
            // Division by the entire positive depth interval, including
            // parts crossing the eye plane. Pad by a pixel for TAA.
            float z = std::max(nearZ,1.e-8f);
            float end = std::max(farZ,z);
            a = glm::min(a/z,a/end);
            b = glm::max(b/z,b/end);
            if (nearZ > 1.e-8f) {
                // Preserve the correlation between lateral position and
                // depth. Independent view-space extrema overfill oblique tiles.
                const auto dx=radius.x*glm::vec3(view.x.x,view.y.x,view.z.x);
                const auto dy=radius.y*glm::vec3(view.x.y,view.y.y,view.z.y);
                const auto dz=radius.z*glm::vec3(view.x.z,view.y.z,view.z.z);
                glm::vec2 low(FLT_MAX), high(-FLT_MAX);
                auto corner=[&](glm::vec3 q) {
                    glm::vec2 uv=glm::vec2(q)/q.z;
                    low=glm::min(low,uv);
                    high=glm::max(high,uv);
                };
                auto diagonal=[&](glm::vec3 d) { corner(p+d); corner(p-d); };
                diagonal(dx + dy + dz);
                diagonal(dx + dy - dz);
                diagonal(dx - dy + dz);
                diagonal(dx - dy - dz);
                // |(x+e)/(z+d)-x/z| <= (|e|+|x/z|*|d|)/nearZ.
                glm::vec2 margin=(glm::vec2(error)+glm::max(glm::abs(low),glm::abs(high))*error.z)/nearZ;
                a=glm::max(a,low-margin);
                b=glm::min(b,high+margin);
            }
        }
        glm::vec2 pad(view.perspective ? pixel : .01f);
        if (cuts && cuts->active) {
            a=cuts->bin(a-1.f);
            b=cuts->bin(b+1.f);
        } else {
            a = a*view.scale+view.bias-pad;
            b = b*view.scale+view.bias+pad;
        }
        if (a.x>=view.size.x || a.y>=view.size.y || b.x<0 || b.y<0) continue;
        if (node.isCell()) {
            cursor=first+1;
            continue;
        }
        boxes.push_back({glm::ivec2(glm::max(a,glm::vec2(0))),
                         glm::ivec2(glm::min(b,glm::vec2(view.size-1))),
                         glm::ivec2(4.f*glm::max(a,glm::vec2(0))),
                         glm::ivec2(4.f*glm::min(b,glm::vec2(view.size))),{node.tag,nearZ}});
    }
    // The first solar blocker also supplies a tile address. Recover
    // the original input permutation for ties before the depth sort.
    if (!view.perspective) {
        std::vector<uint32_t> row(tree.count,UINT32_MAX);
        for (uint32_t i=0;i<boxes.size();++i) row[boxes[i].entry.part]=i;
        std::vector<Rect> ordered;
        ordered.reserve(boxes.size());
        for (auto i:row) if (i!=UINT32_MAX) ordered.push_back(boxes[i]);
        boxes.swap(ordered);
    }
    std::sort(boxes.begin(),boxes.end(),[](const Rect& a,const Rect& b) {
        return a.entry.nearDepth < b.entry.nearDepth;
    });
    List result;
    result.offsets.resize(size_t(view.size.x)*view.size.y+1);
    for (const auto& box : boxes)
        for (int y=box.low.y;y<=box.high.y;++y)
            for (int x=box.low.x;x<=box.high.x;++x)
                ++result.offsets[y*view.size.x+x+1];
    uint64_t count=0;
    for (auto& offset : result.offsets) {
        count+=offset;
        if (count>UINT32_MAX/sizeof(List::Entry)) throw std::length_error("Distance bin overflow");
        offset=static_cast<uint32_t>(count);
    }
    auto cursor=result.offsets;
    result.entries.resize(count);
    for (const auto& box : boxes)
        for (int y=box.low.y;y<=box.high.y;++y) {
            for (int x=box.low.x;x<=box.high.x;++x) {
                auto entry=box.entry;
                if (masked) {
                    // brickscale1 subtiles. Nonuniform solar partitions
                    // have no affine subcell coordinate. Keep all lanes.
                    glm::ivec2 base(4*x,4*y);
                    auto lo=glm::max(box.first-base,glm::ivec2(0));
                    auto hi=glm::min(box.last-base,glm::ivec2(3));
                    unsigned columns=((2u<<hi.x)-(1u<<lo.x))*0x1111u;
                    unsigned rows=(0xffffu<<(4*lo.y))&(0xffffu>>(4*(3-hi.y)));
                    entry.part|=(cuts && cuts->active ? 65535u : columns&rows)<<16;
                }
                result.entries[cursor[y*view.size.x+x]++]=entry;
            }
        }
    return result;
}

using View = Vixen::Codegen::Gpu::TileBinView;
using NodeSummary=std::array<uint32_t,16>;
static_assert(sizeof(NodeSummary)==64);
struct Summaries {
    std::vector<NodeSummary> rows;
    std::vector<uint32_t> parents;
    std::unordered_map<uint64_t,uint32_t> index;
    std::vector<std::array<uint64_t,2>> signatures;
    uint32_t generation=0;
};
struct Key {
    uint64_t recipe, instances;
    glm::vec3 sun;
    View view;
    glm::dvec3 worldOrigin{};
    bool operator==(const Key& other) const {
        return recipe == other.recipe && instances == other.instances && sun == other.sun && worldOrigin==other.worldOrigin &&
               std::memcmp(&view,&other.view,sizeof(view)) == 0;
    }
};

struct Layout {
    Key key{};
    std::shared_ptr<const SpatialTree> world;
    std::shared_ptr<const Summaries> summaries;
    std::shared_ptr<SunCuts> cuts;
    std::vector<int> pages;
    unsigned altered=0;
    std::vector<uint32_t> selection, bands;
    std::vector<Part> parts;
    Projection projection;
    List camera;
    std::shared_ptr<const List> light;
    RecipeJit::FieldSet fields;
    RecipeJit::Key edits;
    std::shared_ptr<const struct Publication> sources;
};

struct Publication;
struct Slot {
    bool prefixUploaded = false;
    // The binding and its operands share this frame's existing fence.
    std::shared_ptr<RecipeJit::Module> module;
    std::shared_ptr<const Publication> emission;
    uint32_t sequence = 0;
    std::vector<int> pageKeys;
    size_t valuesAt=SIZE_MAX, valueCount=0, samplesAt=0;
    size_t inputBytesWritten = 0;  // Last publication into this slot, excluding the grid and directory.
    size_t pageStart=0;
    size_t partsAt=0, nodesAt=0;
    std::weak_ptr<const SpatialTree> world;
    Key key{};

};

inline Projection Camera(const View& v) {
    return {{v.viewXx,v.viewXy,v.viewXz},{v.viewYx,v.viewYy,v.viewYz},{v.viewZx,v.viewZy,v.viewZz},
            {v.viewXw,v.viewYw,v.viewZw},glm::vec2(v.focalX,v.focalY)/v.tileSize,
            glm::vec2(v.centerX,v.centerY)/v.tileSize,{v.tilesX,v.tilesY},true};
}

inline glm::vec3 KeyDirection(const LookResolver* look) {
    if (look) {
        const auto lights = look->Resolve().lights;
        if (lights) for (unsigned i = 0; i < lights->lightCount; ++i) {
            const auto row = yeroket::render::ProjectLightGpuFacet(lights->lights[i]);
            const auto& d = row.direction_or_position;
            if (row.kind == 0u && (row.radiance[0] || row.radiance[1] || row.radiance[2]))
                return glm::vec3(d[0],d[1],d[2]);
        }
    }
    return {};
}

inline Projection Sun(const std::vector<Part>& parts, glm::vec3 sun) {
    glm::vec3 light = glm::dot(sun,sun)>0.f ? glm::normalize(sun) : glm::vec3(0,1,0);
    glm::vec3 axis = std::abs(light.z) < .9f ? glm::vec3(0,0,1) : glm::vec3(0,1,0);
    glm::vec3 u = glm::normalize(glm::cross(light,axis)), v = glm::cross(light,u);
    glm::vec2 lo(FLT_MAX), hi(-FLT_MAX);
    for (const Part& p : parts) {
        const auto c = (p.low+p.high)*.5f, r = (p.high-p.low)*.5f;
        const auto mid = glm::vec2(glm::dot(c,u),glm::dot(c,v));
        const auto half = glm::vec2(glm::dot(r,glm::abs(u)),glm::dot(r,glm::abs(v)));
        lo = glm::min(lo,mid-half);
        hi = glm::max(hi,mid+half);
    }
    if (parts.empty()) lo = hi = glm::vec2(0.f);
    auto scale = float(Side-2) / glm::max(hi-lo,glm::vec2(.001f));
    return {u,v,light,glm::vec3(0),scale,1.f-lo*scale,{Side,Side},false};
}

// Select a registered shell once, even for offscreen casters. The projected
// footprint uses the parent sphere.
inline uint32_t SelectField(uint32_t id, const RecipeLodBandTable& bands, const View& view,
                            const Vixen::Codegen::Gpu::InstanceBound& bound, uint32_t& band) {
    band = 0;
    const auto slot = bands.SlotOf(id);
    if (!slot || bound.radius <= 0.f) return id;
    const glm::vec3 p(bound.centerX, bound.centerY, bound.centerZ);
    const auto camera = Camera(view);
    const auto center = glm::vec3(glm::dot(camera.x,p),glm::dot(camera.y,p),
                                  glm::dot(camera.z,p)) + camera.translate;
    const float entry = std::max(0.f, glm::length(center) - bound.radius);
    const float q = entry / (2.f * bound.radius * view.focalY);
    const auto* rows = bands.rows.data() + size_t(slot)*kLodBandsPerRecipe;
    band = Vixen::Lod::SelectLodBand(q, rows[0].maxQ, rows[1].maxQ, rows[2].maxQ, kLodBandsPerRecipe);
    const auto variant = rows[band].variantRecipeId;
    return variant == kLodSelfRecipe ? id : variant;
}

inline std::vector<Part> Place(std::span<const Vixen::SVO::BodyInstanceGpu> instances,
                   const RecipeBoundSpheres& recipes, const RecipeLodBandTable& bands,
                   const Atlas& atlas, const View& view,
                   std::span<const Vixen::Codegen::Gpu::InstanceBound> bounds,
                   std::vector<uint32_t>& selection, std::vector<uint32_t>& selectedBands, std::span<const float> hostValues = {}) {
    std::vector<Part> parts;
    parts.reserve(view.callCount);
    selection.reserve(instances.size());
    selectedBands.resize(instances.size());
    size_t coarse=0;
    unsigned edits=0;
    for (uint32_t i=0; i<instances.size(); ++i) {
        const auto& inst=instances[i];
        // A moving recipe supplies its own range, independent of the static LOD shells.
        const bool stored = inst.material.providerKind == Vixen::SVO::PROVIDER_STORED;
        const auto id = stored || inst.material.recipeFrame ? inst.material.recipeId :
            SelectField(inst.material.recipeId,bands,view,bounds[i],selectedBands[i]);
        selection.push_back(id);
        const bool uniform = PositiveUniformFrame(inst);
        const auto& m=inst.transform.localToWorld;
        const float scale = Vixen::SVO::MinimumAxisScale(m);
        if (!(scale > 0.f)) throw std::runtime_error("singular field transform");
        auto placeBox = [&](glm::vec3 low,glm::vec3 high,uint32_t chunk,uint32_t kind) {
            glm::vec3 lo(FLT_MAX),hi(-FLT_MAX);
            const auto center=Vixen::SVO::TransformPoint(m,.5f*(low+high));
            float radius2=0;
            for (unsigned corner=0; corner<8; ++corner) {
                auto world=Vixen::SVO::TransformPoint(m,glm::vec3(
                    corner&1 ? high.x : low.x,corner&2 ? high.y : low.y,corner&4 ? high.z : low.z));
                radius2=std::max(radius2,glm::dot(world-center,world-center));
                lo=glm::min(lo,world);
                hi=glm::max(hi,world);
            }
            parts.push_back({lo,{},hi,i,scale,chunk,kind});
            // The furthest transformed corner bounds any affine box,
            // including stored trees with empty cells that can be edited.
            parts.back().chooseBound(center,std::sqrt(radius2));
        };
        if (stored) {
            // The instance frame encloses the complete octree, including empty
            // cells that may become occupied in the next published generation.
            placeBox(glm::vec3(0),glm::vec3(kStoredLocalSpan),inst.material.octreeIndex,4);
            continue;
        }
        if (inst.material.providerKind!=Vixen::SVO::PROVIDER_PROCEDURAL)
            throw std::invalid_argument("unknown body provider");
        const auto root=Vixen::SVO::TransformPoint(m,glm::vec3(0));
        if (id<2) {
            auto r=glm::vec3(bounds[i].radius);
            if (uniform) parts.push_back({root-r,{},root+r,i,scale,0,3});
            else {
                auto local=r/Vixen::SVO::MaximumAxisScale(m);
                placeBox(-local,local,0,3);
            }
            // The instance certificate includes the full displacement
            // amplitude. Include the shader's distance acceptance band too.
            const auto args=inst.Inputs(hostValues);
            if (uniform && !args.empty() && (id==0 || args.size()>=3)) {
                const float lip=id==1 ? 1.f+std::abs(args[1]*args[2]) : 1.f;
                const float tolerance=std::min(.55f,.0001f*args[0]*scale);
                parts.back().chooseBound(root,r.x+tolerance*lip);
            }
            continue;
        }
        const auto entry=recipes.find(id);
        if (entry==recipes.end()) continue; // pending publication
        const uint32_t first=atlas.first.at(id);
        if (id==Grove::Plant) {
            if (!uniform) throw std::runtime_error("wind deformation needs a positive uniform frame");
            const auto inputs = inst.Inputs(hostValues);
            if (inputs.size() < 6) throw std::invalid_argument("a grove plant needs six growth inputs");
            const auto* p = inputs.data();
            float depth=view.viewZx*root.x+view.viewZy*root.y+view.viewZz*root.z+view.viewZw;
            // A coarse crown replaces the whorl below a projected height.
            bool distant=depth>0 && view.focalY*p[0]*scale<depth*45.f;
            coarse+=distant;
            Grove::Expand(p,distant,[&](glm::vec3 local,glm::vec3 axis,glm::vec3 radii,bool leaf) {
                auto center=root+scale*local;
                radii*=scale;
                float spread=std::max(radii.x,radii.z);
                glm::vec3 reach=glm::abs(axis)*radii.y+spread+.0005f;
                bool changed=!leaf && axis.y==1.f && p[5]!=0.f;
                if (changed && p[5]<0.f) reach=glm::max(reach,glm::vec3(.16f*scale));
                edits+=changed;
                float page=changed ? std::copysign(1.f,p[5]) : 0.f;
                reach.x+=.09f*(std::abs(center.y-root.y)+reach.y);
                parts.push_back({center-reach,{},center+reach,i,scale,first,leaf?2u:1u,p[3],
                                 center,root.y,axis,page,radii,scale});
                // A plant already clips to its tighter wind-rest organ
                // before marching. A second outer sphere saved no steps.
            });
            continue;
        }
        auto field=entry->second.field;
        // An unsplit document has a compiled field but no frontier.
        size_t count=field && !field->calls.empty() ? field->calls.size() : 1;
        for (uint32_t j=0; j<count; ++j) {
            auto slot=first+j;
            const auto& b=*atlas.blocks.at(slot);
            if (b.emission && (!uniform || inst.material.recipeFrame))
                throw std::runtime_error("baked power requires a static positive uniform frame");
            if (inst.material.recipeFrame || !uniform) {
                if (inst.material.recipeFrame && inst.material.recipeBoundRadius>0.f) {
                    const auto& row=inst.material;
                    glm::vec3 center(row.recipeBoundCenterX,row.recipeBoundCenterY,row.recipeBoundCenterZ);
                    placeBox(center-row.recipeBoundRadius,center+row.recipeBoundRadius,slot,0);
                    if (uniform) parts.back().chooseBound(Vixen::SVO::TransformPoint(m,center),
                                                         row.recipeBoundRadius*scale);
                } else placeBox(b.low,b.high,slot,0);
                continue;
            }
            parts.push_back({Vixen::SVO::TransformPoint(m,b.low),{},
                             Vixen::SVO::TransformPoint(m,b.high),i,scale,slot});
            const auto& certificate=entry->second;
            parts.back().chooseBound(Vixen::SVO::TransformPoint(m,certificate.center),
                                     certificate.radius*scale);
        }
    }
    std::printf("[FIELDS] parts=%zu edits=%u coarse=%zu\n",parts.size(),edits,coarse);
    return parts;
}

} // namespace Vixen::RenderGraph::DistanceBricks
