#pragma once
#include "Nodes/InstanceBoundDerivation.h"
#include "SdfRecipes.h"
#include "Generated/LodBand.g.hpp"
#include "Recipe/RecipeServices.h"
#include "Recipe/generated/SdfCoreKernels.g.hpp"
#include "Look/LookResolver.h"
#include "Nodes/TileBinViewProjection.h"
#include <cfloat>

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
struct Block {
    glm::vec3 low, high;
    std::vector<SdfInstruction> expression;
    std::vector<float> parameters;
    std::shared_ptr<const PowerField> emission;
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

struct Part {
    glm::vec3 low;
    uint32_t selectionTag;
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

// Both projections use one conservative rectangle, depth ordering, count
// and scatter. No fixed bin capacity, camera mask or LOD-dependent pruning.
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
inline List Bin(const std::vector<Part>& parts,const Projection& view,const SunCuts* cuts=nullptr) {

    struct Rect { glm::ivec2 low, high, first, last; List::Entry entry; };
    const bool masked=parts.size()<=65536;
    std::vector<Rect> boxes;
    boxes.reserve(parts.size());
    for (uint32_t i = 0; i < parts.size(); ++i) {
        auto center = (parts[i].low+parts[i].high)*.5f;
        auto radius = (parts[i].high-parts[i].low)*.5f;
        glm::vec3 p = glm::vec3(glm::dot(center,view.x),glm::dot(center,view.y),
                                glm::dot(center,view.z)) + view.translate;
        glm::vec3 extent(glm::dot(radius,glm::abs(view.x)),glm::dot(radius,glm::abs(view.y)),
                         glm::dot(radius,glm::abs(view.z)));
        float nearZ = p.z-extent.z, farZ = p.z+extent.z;
        // Account for cancellation in the center, dot, translation and radius
        // before sorting. Round the whole projected box outwards at large origins.
        if (view.perspective) {
            auto magnitude = glm::max(glm::abs(parts[i].low),glm::abs(parts[i].high));
            glm::vec3 error = 16.f * FLT_EPSILON * (glm::abs(view.translate) + glm::vec3(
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
        }
        glm::vec2 pad(view.perspective ? .125f : .01f);
        if (cuts && cuts->active) {
            a=cuts->bin(a-1.f);
            b=cuts->bin(b+1.f);
        } else {
            a = a*view.scale+view.bias-pad;
            b = b*view.scale+view.bias+pad;
        }
        if (a.x>=view.size.x || a.y>=view.size.y || b.x<0 || b.y<0) continue;
        boxes.push_back({glm::ivec2(glm::max(a,glm::vec2(0))),
                         glm::ivec2(glm::min(b,glm::vec2(view.size-1))),
                         glm::ivec2(4.f*glm::max(a,glm::vec2(0))),
                         glm::ivec2(4.f*glm::min(b,glm::vec2(view.size))),{i,nearZ}});
    }
    std::sort(boxes.begin(),boxes.end(),[](const Rect& a,const Rect& b) {
        return a.entry.nearDepth < b.entry.nearDepth;
    });
    auto scatter = [&](auto emit) {
        for (const auto& box : boxes)
            for (int y = box.low.y; y <= box.high.y; ++y)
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
                emit(y*view.size.x+x,entry);
            }
    };
    List result;
    result.offsets.resize(size_t(view.size.x)*view.size.y+1);
    scatter([&](unsigned bin, List::Entry) { ++result.offsets[bin+1]; });
    uint64_t count = 0;
    for (auto& offset : result.offsets) {
        count += offset;
        if (count > UINT32_MAX/sizeof(List::Entry)) throw std::length_error("Distance bin overflow");
        offset = static_cast<uint32_t>(count);
    }
    auto cursor = result.offsets;
    result.entries.resize(count);
    scatter([&](unsigned bin, List::Entry entry) { result.entries[cursor[bin]++] = entry; });
    return result;
}

using View = Vixen::Codegen::Gpu::TileBinView;
struct Key {
    uint64_t recipe, instances;
    glm::vec3 sun;
    View view;
    bool operator==(const Key& other) const {
        return recipe == other.recipe && instances == other.instances && sun == other.sun &&
               std::memcmp(&view,&other.view,sizeof(view)) == 0;
    }
};

struct Layout {
    Key key{};
    std::shared_ptr<const std::vector<struct Branch>> world;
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
    std::weak_ptr<const std::vector<struct Branch>> world;
    Key key{};

};

// Thread a balanced world hierarchy through the same part indices as the
// projections. On a miss the shader jumps directly to the next sibling.
struct Branch {
    glm::vec3 low;
    uint32_t escape;
    glm::vec3 high;
    uint32_t part;
};
static_assert(sizeof(Branch) == 8*sizeof(float));

inline std::vector<Branch> WorldTree(const std::vector<Part>& parts) {
    std::vector<Branch> result;
    if (parts.empty()) return result;
    result.reserve(2*parts.size()-1);
    std::vector<uint32_t> order(parts.size());
    for (uint32_t i=0; i<order.size(); ++i) order[i]=i;
    auto split = [&](auto& self, size_t begin, size_t end) -> void {
        auto index = result.size();
        glm::vec3 lo(FLT_MAX),hi(-FLT_MAX);
        for (size_t i=begin; i<end; ++i) {
            lo=glm::min(lo,parts[order[i]].low);
            hi=glm::max(hi,parts[order[i]].high);
        }
        result.push_back({lo,0,hi,end==begin+1 ? order[begin] : UINT32_MAX});
        if (end>begin+1) {
            auto d=hi-lo;
            int axis=d.x>d.y ? 0 : 1;
            if (d.z>d[axis]) axis=2;
            size_t mid=(begin+end)/2;
            std::nth_element(order.begin()+begin,order.begin()+mid,order.begin()+end,
                [&](uint32_t a,uint32_t b) {
                    auto center=[&](uint32_t i) {return parts[i].low[axis]+parts[i].high[axis];};
                    return center(a)<center(b) || (center(a)==center(b) && a<b);
                });
            self(self,begin,mid);
            self(self,mid,end);
        }
        result[index].escape=static_cast<uint32_t>(result.size());
    };
    split(split,0,parts.size());
    return result;
}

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
            for (unsigned corner=0; corner<8; ++corner) {
                auto world=Vixen::SVO::TransformPoint(m,glm::vec3(
                    corner&1 ? high.x : low.x,corner&2 ? high.y : low.y,corner&4 ? high.z : low.z));
                lo=glm::min(lo,world);
                hi=glm::max(hi,world);
            }
            parts.push_back({lo,id,hi,i,scale,chunk,kind});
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
            if (uniform) parts.push_back({root-r,id,root+r,i,scale,0,3});
            else {
                auto local=r/Vixen::SVO::MaximumAxisScale(m);
                placeBox(-local,local,0,3);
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
                parts.push_back({center-reach,id,center+reach,i,scale,first,leaf?2u:1u,p[3],
                                 center,root.y,axis,page,radii,scale});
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
                } else placeBox(b.low,b.high,slot,0);
                continue;
            }
            parts.push_back({Vixen::SVO::TransformPoint(m,b.low),id,
                             Vixen::SVO::TransformPoint(m,b.high),i,scale,slot});
        }
    }
    std::printf("[FIELDS] parts=%zu edits=%u coarse=%zu\n",parts.size(),edits,coarse);
    return parts;
}

} // namespace Vixen::RenderGraph::DistanceBricks
