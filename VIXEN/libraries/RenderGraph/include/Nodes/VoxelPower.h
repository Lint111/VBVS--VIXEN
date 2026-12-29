#pragma once
#include "Nodes/EmissionTree.h"
#include "Recipe/RecipeBaker.h"

namespace Vixen::RenderGraph::DistanceBricks {

// Only the light moments and declared emission output persist.
struct EmissionPage {
    std::array<float,512> radiance{};
    BrickPower light;
};
struct PowerField {
    std::vector<SdfInstruction> program;
    std::vector<float> parameters;
    std::array<std::shared_ptr<const EmissionPage>,512> pages{};
    std::array<Moment,585> levels{};
};

inline std::shared_ptr<const PowerField> BakePower(const Vixen::SVO::RecipeRegistry::RecipeEntry& entry,
    std::span<const SdfInstruction> code,const Block& block,const PowerField* old) {
    using namespace Vixen::SVO;
    auto next=std::make_shared<PowerField>();
    if (old) *next=*old;
    next->program.assign(code.begin(),code.end());
    next->parameters.assign(entry.parameterValues.begin(),entry.parameterValues.end());
    Recipe::LoweredRecipeProgram program;
    std::string error;
    if (!program.Lower(code.data(),uint32_t(code.size()),next->parameters,
        Vixen::SVO::detail::RequiresMaterialCarry(entry),Vixen::SVO::detail::RequiresEmissionCarry(entry),entry.DefaultMaterial(),error))
        throw std::runtime_error("Emission lowering failed: "+error);
    int value=-1, distance=-1;
    for (size_t i=0;i<program.OutputCount();i++) {
        const auto& d=program.OutputAt(i);
        auto channel=FindRecipeOutputChannelForDescriptor(d.channel,d.materialSidecar || d.emissionSidecar);
        if (channel && channel->semantic==SEM_EMISSION) value=d.valueOffset;
        if (channel && channel->semantic==SEM_SDF) distance=d.valueOffset;
    }
    if (value<0 || distance<0 || program.OutputValueCount()>64)
        throw std::logic_error("Missing declared distance or emission");
    const auto step=(block.high-block.low)/float(Edge);
    std::bitset<73> dirty;
    for (unsigned page=0;page<512;page++) {
        unsigned x=page%8,y=page/8%8,z=page/64;
        auto base=block.low+step*glm::vec3(x*8,y*8,z*8);
        std::array<float,512> radiance{};
        std::array<Moment,512> cells{};
        bool surface=false;
        for (unsigned i=0;i<512;i+=4) {
            alignas(16) glm::vec3 points[4]{};
            bool batch=false;
            for (unsigned lane=0;lane<4;lane++) {
                unsigned j=i+lane,u=j%8,v=j/8%8,w=j/64;
                float d[8];
                // Integrate an emissive surface from the closed program.
                // No sampled distance blocks survive this integration.
                for (unsigned zbit=0;zbit<2;++zbit) {
                    glm::vec3 corner[4];
                    for(unsigned k=0;k<4;++k)
                        corner[k]=base+step*glm::vec3(u+(k&1),v+(k>>1),w+zbit);
                    alignas(16) float values[256]{};
                    if (!program.EvaluateOutputSet4(corner,values,256,nullptr,&error))
                        throw std::runtime_error("surface evaluation failed: "+error);
                    std::copy_n(values+4*distance,4,d+4*zbit);
                }
                cells[j]=Surface(d,base+step*glm::vec3(u,v,w),step);
                points[lane]=cells[j].center;
                batch|=cells[j].power>0;
            }
            if (!batch) continue;
            surface=true;
            alignas(16) float values[256]{};
            if (!program.EvaluateOutputSet4(points,values,256,nullptr,&error))
                throw std::runtime_error("Emission evaluation failed: "+error);
            for (unsigned lane=0;lane<4;lane++) {
                unsigned j=i+lane;
                // Reject surfaces buried inside another hard union part.
                if (cells[j].power<=0 || values[4*distance+lane]<-.5f*glm::length(step)) continue;
                float e=values[4*value+lane];
                if (!std::isfinite(e) || e<0) throw std::invalid_argument("Invalid emission");
                radiance[j]=e;
            }
        }
        auto& prior=next->pages[page];
        if (!surface || (prior && prior->radiance==radiance)) continue;
        auto update=std::make_shared<EmissionPage>();
        if (prior) *update=*prior;
        update->radiance=radiance;
        for (unsigned j=0;j<512;++j) {
            cells[j].power*=radiance[j];
            update->light.set(j%8,j/8%8,j/64,cells[j].power>0 ? cells[j] : Moment{});
        }
        update->light.reduce();
        unsigned a=Octant(x,y,z,2),b=8*a+Octant(x,y,z,1),c=8*b+Octant(x,y,z,0);
        next->levels[73+c]=update->light.mip[0];
        dirty.set(9+b).set(1+a).set(0);
        prior=std::move(update);
    }
    for (int i=72;i>=0;--i) if (dirty[i])
        next->levels[i]=Combine({next->levels.data()+1+8*i,8});
    return next;
}

} // namespace Vixen::RenderGraph::DistanceBricks
