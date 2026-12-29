#pragma once
#include "RecipeSchedule.h"
#include "Recipe/LiveProgram.h"
#include <spirv/unified1/spirv.hpp>
#include <array>
#include <cstring>
#include <span>

namespace Vixen::RenderGraph::RecipeJit {

// One editor per immutable primary shader. Each retained SPIR-V call owns
// its result id, independent of insertion position and parameter addresses.
// The only possible incoming edges are the two stores feeding a reduction.
class EditSpirv {
    using Words=std::vector<uint32_t>;
    using Code=Vixen::SVO::Recipe::SdfOpCode;
    struct Segment {
        std::array<uint32_t,4> call{};
        std::array<uint32_t,6> edges{};
    };
    std::map<uint32_t,std::vector<Segment>> programs;
    std::map<Code,uint32_t> functions;
    size_t begin=0,end=0,kept=0;
    uint32_t u32=0,f32=0,left=0,right=0,slot=0,interpret=0,bound=0;
    static uint32_t word(spv::Op op,uint32_t count) {return (count<<16)|uint32_t(op);}

public:
    explicit EditSpirv(const Words& src) {
        using namespace spv;
        if(src.size()<5 || src.front()!=MagicNumber) throw std::invalid_argument("bad recipe module");
        bound=src[3];
        std::map<std::string,uint32_t> ids;
        for(size_t i=5;i<src.size();) {
            auto op=Op(src[i]&65535);
            size_t n=src[i]>>16;
            if(!n || n>src.size()-i) throw std::invalid_argument("truncated recipe module");
            if(op==OpName && n>=3) {
                auto s=reinterpret_cast<const char*>(&src[i+2]);
                if(!std::memchr(s,0,(n-2)*4)) throw std::invalid_argument("malformed name");
                std::string name(s);
                if(name.starts_with("jit")) ids.emplace(name.substr(0,name.find('(')),src[i+1]);
            }
            if(op==OpTypeFloat && n==3 && src[i+2]==32) f32=src[i+1];
            if(op==OpTypeInt && n==4 && src[i+2]==32 && !src[i+3]) u32=src[i+1];
            if(op==OpFunction && n==5 && ids.contains("jitProgram") && src[i+2]==ids.at("jitProgram"))
                begin=i+n;
            if(op==OpFunctionEnd && begin && !end) end=i;
            i+=n;
        }
        if(!begin || !end || !f32 || !u32) throw std::invalid_argument("missing recipe splice point");
        slot=ids.at("jitSlot");
        left=ids.at("jitLeft");
        right=ids.at("jitRight");
        interpret=ids.at("jitInterpret");
        functions={{Code::Sphere,ids.at("jitSphere")},{Code::Ellipsoid,ids.at("jitEllipsoid")},
                   {Code::RoundedBox,ids.at("jitBox")},{Code::Union,ids.at("jitUnion")},
                   {Code::SmoothUnion,ids.at("jitSmooth")}};
    }
    size_t reused() const { return kept; }

    // 'src' is the same module with only specialization defaults changed.
    Words apply(const Words& src,const Key& requests) {
        using namespace spv;
        if(src.size()<=end || src[3]!=bound) throw std::invalid_argument("changed recipe template");
        kept=0;
        if(requests.empty()) { programs.clear(); return src; }
        if(requests.size()>32766) throw std::invalid_argument("recipe switch too large");

        // Reserve surviving ids first. Dead ids can be reused immediately
        // because each new module owns an independent namespace.
        decltype(programs) next;
        std::set<uint32_t> used;
        for(const auto& shape:requests) {
            if(shape.size()<2 || next.contains(shape.front())) throw std::invalid_argument("bad recipe slot");
            auto& target=next[shape.front()];
            std::map<uint32_t,std::vector<const Segment*>> available;
            if(auto it=programs.find(shape.front());it!=programs.end())
                for(auto p=it->second.rbegin();p!=it->second.rend();++p)
                    available[p->call[3]].push_back(&*p);
            size_t depth=0;
            for(auto it=shape.begin()+1;it!=shape.end();++it) {
                Code code=Code(*it);
                if(uint32_t(code)!=*it || !functions.contains(code))
                    throw std::invalid_argument("unknown recipe op");
                if(code==Code::Union || code==Code::SmoothUnion) {
                    if(depth<2) throw std::invalid_argument("recipe underflow");
                    --depth;
                } else if(++depth>Vixen::SVO::Recipe::OperandDepth)
                    throw std::invalid_argument("recipe overflow");
                auto function=functions.at(code);
                auto& pool=available[function];
                if(pool.empty()) {
                    auto& seg=target.emplace_back();
                    seg.call={word(OpFunctionCall,4),f32,0,function};
                    if(code==Code::Union || code==Code::SmoothUnion)
                        seg.edges={word(OpStore,3),right,0,word(OpStore,3),left,0};
                } else {
                    const auto& seg=target.emplace_back(*pool.back());
                    used.insert(seg.call[2]);
                    pool.pop_back();
                    ++kept;
                }
            }
            if(depth!=1) throw std::invalid_argument("open recipe");
        }
        uint32_t cursor=bound;
        auto id=[&] {
            while(used.contains(cursor)) ++cursor;
            if(cursor>=0x3fffff) throw std::length_error("SPIR-V id limit");
            return cursor++;
        };
        Words out(src.begin(),src.begin()+begin);
        auto emit=[&](Op op,std::initializer_list<uint32_t> args) {
            out.push_back(word(op,uint32_t(args.size()+1)));
            out.insert(out.end(),args);
        };
        emit(OpLabel,{id()});
        auto selector=id(),merge=id(),fallback=id();
        emit(OpLoad,{u32,selector,slot});
        emit(OpSelectionMerge,{merge,SelectionControlMaskNone});
        out.insert(out.end(),{word(OpSwitch,uint32_t(3+2*next.size())),selector,fallback});
        Words labels;
        for(auto& [recipe,_]:next) {
            labels.push_back(id());
            out.insert(out.end(),{recipe,labels.back()});
        }
        emit(OpLabel,{fallback});
        auto slow=id();
        emit(OpFunctionCall,{f32,slow,interpret});
        emit(OpReturnValue,{slow});
        size_t index=0;
        for(auto& [_,segments]:next) {
            emit(OpLabel,{labels[index++]});
            Words stack;
            for(auto& seg:segments) {
                if(!seg.call[2]) seg.call[2]=id();
                if(seg.edges[0]) {
                    if(seg.edges[2]!=stack.back()) seg.edges[2]=stack.back();
                    stack.pop_back();
                    if(seg.edges[5]!=stack.back()) seg.edges[5]=stack.back();
                    stack.pop_back();
                    out.insert(out.end(),seg.edges.begin(),seg.edges.end());
                }
                out.insert(out.end(),seg.call.begin(),seg.call.end());
                stack.push_back(seg.call[2]);
            }
            emit(OpReturnValue,{stack.back()});
        }
        emit(OpLabel,{merge});
        emit(OpUnreachable,{});
        out.insert(out.end(),src.begin()+end,src.end());
        out[3]=used.empty()?cursor:std::max(cursor,*used.rbegin()+1);
        programs.swap(next);
        return out;
    }
};

// One primary dispatch can bind one compute stage. Retain any compatible
// unfused unit across changes elsewhere and leave the other slots on data.
// Only queue another unit when no compatible one can serve this dispatch.
template<class Module>
const char* SelectEdits(Cache<Module>& cache,const Key& shape,Key fused,const Key& edits,
                        bool fuse,std::set<Key>& keep,std::vector<Demand>& jobs,
                        std::shared_ptr<Module>& pin) {
    for(const auto& edit:edits) {
        auto unit=shape;
        unit.insert(edit);
        keep.insert(unit);
        if(!pin) pin=cache.get(unit);
    }
    if(!pin && !edits.empty()) {
        auto unit=shape;
        unit.insert(*edits.begin());
        jobs.push_back({std::move(unit),1.e11});
    }
    if(fuse) {
        fused.insert(edits.begin(),edits.end());
        keep.insert(fused);
        if(auto ready=cache.get(fused)) {
            pin=std::move(ready);
            return "fused";
        }
        jobs.push_back({std::move(fused),1.e10});
    }
    return pin ? "unit" : "base";
}
}
