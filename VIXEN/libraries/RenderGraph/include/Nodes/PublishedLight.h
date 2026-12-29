#pragma once
#include "Nodes/DistanceBricks.h"

namespace Vixen::RenderGraph::DistanceBricks {

// One shared local hierarchy per field. The world tree stores only placed
// roots. A single-child link enters a field with its scale, tint and offset.
struct Source {
    Moment m{};
    glm::vec3 tint{1};
    uint32_t first{};
    glm::vec3 translation{};
    float scale=1;
    uint32_t count{},owner=UINT32_MAX;
};
static_assert(sizeof(Source)==18*sizeof(float));

struct Publication {
    uint64_t recipe,instances;
    std::vector<uint32_t> selection;
    std::vector<float> records;
    glm::vec3 sun{0,1,0},radiance{};
    uint32_t root{},solarOwner=UINT32_MAX,solarPart=UINT32_MAX;

    uint32_t reserve(size_t n) {
        size_t start=records.size();
        if (n>UINT32_MAX-start) throw std::length_error("Light address overflow");
        records.resize(start+n);
        return uint32_t(start);
    }
    void put(uint32_t at,uint32_t value) { records[at]=std::bit_cast<float>(value); }
    void store(uint32_t at,const Source& s) { std::memcpy(records.data()+at,&s,sizeof s); }

    struct FieldSlot {
        uint32_t pages,base,end;
        std::shared_ptr<const PowerField> input;
    };
    std::map<unsigned,FieldSlot> fields;

    // Keep stable slots even when a page turns completely dark. The
    // directory also addresses exact voxel emission for primary shading.
    const FieldSlot& field(unsigned index,const std::shared_ptr<const PowerField>& input,
                           const Publication* previous) {
        if (auto it=fields.find(index);it!=fields.end()) return it->second;
        auto& slot=fields[index];
        slot.input=input;
        const PowerField* old=nullptr;
        if (previous && previous->fields.contains(index)) {
            const auto& prev=previous->fields.at(index);
            if (prev.pages==records.size()) {
                old=prev.input.get();
                if (old==input.get()) {
                    records.insert(records.end(),previous->records.begin()+prev.pages,previous->records.begin()+prev.end);
                    return slot=prev;
                }
            }
        }
        slot.pages=reserve(512);
        slot.base=reserve(585*18);
        for (unsigned i=0;i<73;i++)
            store(slot.base+18*i,{input->levels[i],glm::vec3(1),slot.base+18*(1+8*i),{},1,8});
        for (unsigned i=0;i<512;i++) {
            if (!input->pages[i]) continue;
            const auto& p=*input->pages[i];
            unsigned x=i%8,y=i/8%8,z=i/64;
            unsigned j=64*Octant(x,y,z,2)+8*Octant(x,y,z,1)+Octant(x,y,z,0);
            auto rootAddress=slot.base+18*(73+j);
            auto energy=reserve(512+72*18);
            put(slot.pages+i,energy);
            if (old && input->pages[i]==old->pages[i] &&
                std::bit_cast<uint32_t>(previous->records[slot.pages+i])==energy) {
                std::copy_n(previous->records.data()+energy,512+72*18,records.data()+energy);
                std::copy_n(previous->records.data()+rootAddress,18,records.data()+rootAddress);
                continue;
            }
            std::memcpy(records.data()+energy,p.radiance.data(),sizeof(p.radiance));
            auto child=energy+512;
            for (unsigned k=0;k<73;++k) {
                unsigned address=k==0 ? rootAddress : child+18*(k-1);
                store(address,{p.light.mip[k],glm::vec3(1),child+18*8*k,{},1,k<9 ? 8u : 0u});
            }
        }
        slot.end=uint32_t(records.size());
        return slot;
    }

    Source cluster(std::span<Source> src,uint32_t at) {
        if (src.size()==1) {
            store(at,src.front());
            return src.front();
        }
        glm::vec3 lo(FLT_MAX),hi(-FLT_MAX);
        for (auto& s:src) {
            lo=glm::min(lo,s.m.center);
            hi=glm::max(hi,s.m.center);
        }
        auto size=hi-lo;
        int axis=size.y>size.x ? 1 : 0;
        if (size.z>size[axis]) axis=2;
        auto mid=src.size()/2;
        std::nth_element(src.begin(),src.begin()+mid,src.end(),[axis](const Source& a,const Source& b){
            return a.m.center[axis]<b.m.center[axis] ||
                (a.m.center[axis]==b.m.center[axis] && a.owner<b.owner);
        });
        auto first=reserve(36);
        auto a=cluster(src.first(mid),first),b=cluster(src.subspan(mid),first+18);
        Source s;
        s.first=first;
        s.count=2;
        s.m=Combine(std::array{a.m,b.m});
        if (s.m.power>0) s.tint=(a.tint*a.m.power+b.tint*b.m.power)/s.m.power;
        store(at,s);
        return s;
    }

    Publication(const Key& key,const std::vector<Part>& parts,const Blocks& blocks,
        std::span<const Vixen::SVO::BodyInstanceGpu> bodies,const std::vector<uint32_t>& selected,
        const Publication* previous)
        : recipe(key.recipe),instances(key.instances),selection(selected) {
        reserve(2*bodies.size());
        glm::vec3 lo(FLT_MAX),hi(-FLT_MAX);
        for (auto& p:parts) if (!p.usesRecipe() || !blocks[p.chunk]->emission) {
            lo=glm::min(lo,p.low);
            hi=glm::max(hi,p.high);
        }
        glm::vec3 center=(lo+hi)*.5f;
        float span=glm::length(hi-lo);
        std::vector<Source> sources;
        auto table=reserve(2*parts.size());
        unsigned removed=0;
        for (unsigned i=0;i<parts.size();i++) {
            const auto& p=parts[i];
            if (!p.usesRecipe()) continue;
            unsigned index=p.chunk;
            const auto& b=*blocks[index];
            if (!b.emission) {
                const auto& material=bodies[p.owner].material;
                if (material.emission>0) {
                    Source lamp;
                    lamp.owner=p.owner;
                    lamp.m.center=(p.low+p.high)*.5f;
                    lamp.m.radius=glm::length(p.high-p.low)*.5f;
                    lamp.m.power=4*Pi*Pi*lamp.m.radius*lamp.m.radius*material.emission;
                    lamp.tint={material.color[0],material.color[1],material.color[2]};
                    sources.push_back(lamp);
                }
                continue;
            }
            const auto& color=bodies[p.owner].material.color;
            Source s;
            s.m=b.emission->levels[0];
            s.tint={color[0],color[1],color[2]};
            s.scale=p.scale;
            s.translation=p.low-p.scale*b.low;
            s.m.center=s.m.center*p.scale+s.translation;
            s.m.radius*=p.scale;
            float peak=std::max({color[0],color[1],color[2]});
            s.m.power*=p.scale*p.scale*peak;
            if (peak>0) s.tint/=peak;
            s.owner=p.owner;
            auto delta=s.m.center-center;
            float d=glm::length(delta);
            // A small source beyond 32 scene diameters varies less than
            // a degree over the stage. Integrate its far-field intensity.
            if (s.m.power>0 && d>32*span && d>32*s.m.radius && solarOwner==UINT32_MAX) {
                solarOwner=p.owner;
                solarPart=i;
                ++removed;
                sun=delta/d;
                float facing=std::max(0.f,glm::dot(-sun,s.m.normal));
                radiance=s.tint*(s.m.power*((1-glm::length(s.m.normal))*.25f+facing)/(Pi*d*d));
                continue;
            }
            const auto& slot=field(index,b.emission,previous);
            s.first=slot.base;
            s.count=1;
            // One linked list per instance, addressing only emitting parts.
            put(table+2*(i-removed),slot.pages);
            records[table+2*(i-removed)+1]=records[2*p.owner];
            put(2*p.owner,table+2*(i-removed));
            put(2*p.owner+1,table);
            sources.push_back(s);
        }
        if (!sources.empty()) {
            auto address=reserve(18);
            if (cluster(sources,address).m.power>0) root=address;
        }
    }
};

} // namespace Vixen::RenderGraph::DistanceBricks
