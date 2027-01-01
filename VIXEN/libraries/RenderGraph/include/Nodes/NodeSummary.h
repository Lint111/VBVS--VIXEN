#pragma once
#include "Nodes/DistanceBricks.h"

namespace Vixen::RenderGraph::DistanceBricks {

// Three packed (low,high) pairs. Move two representable floats inward
// before ceil/floor, then reserve one more step for shader decoding.
inline SolidBox PackSolid(NodeSummary& row,const Branch& node,SolidBox box) {
    row[0]=row[1]=row[2]=0;
    if (!box.valid()) return {};
    uint32_t packed[3]{};
    for (int k=0;k<3;++k) {
        const double a=node.low[k], b=node.high[k], span=b-a;
        if (!(span>0)) return {};
        const float lower=std::max(node.low[k],box.low[k]);
        const float upper=std::min(node.high[k],box.high[k]);
        const auto inset=[](float x,float toward) {
            return std::nextafter(std::nextafter(x,toward),toward);
        };
        const double lo=std::ceil((double(inset(lower,FLT_MAX))-a)*65535./span)+1;
        const double hi=std::floor((double(inset(upper,-FLT_MAX))-a)*65535./span)-1;
        if (!(lo<hi && lo>=0 && hi<=65535)) return {};
        packed[k]=uint32_t(lo)|(uint32_t(hi)<<16);
        const auto pair=glm::unpackUnorm2x16(packed[k]);
        const float extent=node.high[k]-node.low[k];
        // Check both fused and unfused shader evaluation. Inherit the
        // intersection of the decoded boxes when constructing a parent.
        const float l=node.low[k]+extent*pair.x, h=node.low[k]+extent*pair.y;
        const float fusedL=std::fma(extent,pair.x,node.low[k]);
        const float fusedH=std::fma(extent,pair.y,node.low[k]);
        if (!(std::min(l,fusedL)>lower && std::max(h,fusedH)<upper)) return {};
        box.low[k]=std::max(l,fusedL);
        box.high[k]=std::min(h,fusedH);
        if (!(box.low[k]<box.high[k])) return {};
    }
    std::copy_n(packed,3,row.begin());
    return box;
}

// Surface-area weighted moments. Closed surfaces have a zero integral
// normal. Never normalise it or turn estimated coverage into solid volume.
struct SurfaceMoments {
    SolidBox solid;
    glm::dvec3 projected{},colour{},emission{};
    double weight=0,second=0;
    bool valid=true;
};

inline std::shared_ptr<Summaries> Summarize(const Layout& layout,
    std::span<const Vixen::SVO::BodyInstanceGpu> bodies,const Atlas& atlas,
    const RecipeLodBandTable& bands,std::span<const float> host,const Layout* previous) {
    auto result=std::make_shared<Summaries>();
    const auto& tree=*layout.world;
    const auto& nodes=tree.nodes;
    const auto* old=previous ? previous->summaries.get() : nullptr;
    result->generation=old ? old->generation+1 : 1;
    result->rows.resize(nodes.size());
    result->parents.resize(nodes.size(),UINT32_MAX);
    result->signatures.resize(nodes.size());
    std::vector<SurfaceMoments> moments(nodes.size());
    const glm::dvec3 luma(.2126,.7152,.0722);
    auto mix=[](uint64_t& h,uint64_t v) { h^=v+0x9e3779b97f4a7c15ull+(h<<6)+(h>>2); };
    for (size_t pos=nodes.size();pos>0;--pos) {
        const auto i=uint32_t(pos-1);
        const auto& node=nodes[i];
        auto& row=result->rows[i];
        auto& m=moments[i];
        const auto& address=tree.addresses[i];
        const auto key=node.isCell() ? address.key() : 0ull;
        row[14]=uint32_t(key);
        row[15]=uint32_t(key>>32);
        auto& [shape,look]=result->signatures[i];
        for (int k=0;k<3;++k) {
            mix(shape,std::bit_cast<uint64_t>(tree.worldOrigin[k]+node.low[k]));
            mix(shape,std::bit_cast<uint64_t>(tree.worldOrigin[k]+node.high[k]));
        }
        const auto d=glm::dvec3(node.high)-glm::dvec3(node.low);
        const glm::dvec3 faces(d.y*d.z,d.x*d.z,d.x*d.y);
        if (node.isCell()) {
            for (auto j=i+1;j<node.link;j=nodes[j].next(j)) {
                result->parents[j]=i;
                const auto& child=moments[j];
                // Equal volumes must choose the same blocker after a rebuild,
                // even if the terminal visit order is reversed.
                const auto corners=[](const SolidBox& box) {
                    return std::array{box.low.x,box.low.y,box.low.z,box.high.x,box.high.y,box.high.z};
                };
                const auto volume=child.solid.volume(),largest=m.solid.volume();
                if (volume>largest || (volume==largest && corners(child.solid)<corners(m.solid)))
                    m.solid=child.solid;
                m.projected+=child.projected;
                m.colour+=child.colour;
                m.emission+=child.emission;
                m.second+=child.second;
                m.weight+=child.weight;
                m.valid=m.valid && child.valid;
                // A rebuild can reorder peers without changing a cell.
                auto childShape=tree.addresses[j].key(),childLook=childShape;
                mix(childShape,result->signatures[j][0]);
                mix(childLook,result->signatures[j][1]);
                shape+=childShape;
                look+=childLook;
            }
        } else {
            const auto& part=layout.parts[node.tag];
            const auto& body=bodies[part.owner];
            const auto& material=body.material;
            const auto id=layout.selection[part.owner];
            const auto args=body.Inputs(host);
            const bool fixed=PositiveUniformFrame(body) && !material.recipeFrame &&
                !bands.SlotOf(material.recipeId) && part.cut==0;
            mix(shape,id);
            // A reader replacement can change both surfaces and shading
            // without changing any instance, operand or bound.
            if (part.usesRecipe()) {
                mix(shape,layout.key.recipe);
                mix(look,layout.key.recipe);
            }
            mix(shape,part.kind);
            mix(shape,material.recipeFrame);
            mix(shape,std::bit_cast<uint32_t>(part.cut));
            for (float value:args) mix(shape,std::bit_cast<uint32_t>(value));
            const auto& transform=body.transform.localToWorld;
            m.projected=faces;
            glm::dvec3 colour(material.color[0],material.color[1],material.color[2]);
            // A usable surface estimate and an inscribed solid are separate
            // claims. Wind can move every point of an organ out of its box.
            m.valid=false;
            if ((part.kind==1 || part.kind==2) && part.cut==0 &&
                glm::all(glm::greaterThan(part.radii,glm::vec3(0)))) {
                // Project the rest ellipsoid using Plant.glsl's local axes.
                // Coverage estimates only, never used for occlusion.
                const glm::dvec3 y(part.axis),r(part.radii);
                const auto x=glm::normalize(glm::cross(y,std::abs(y.y)<.9999 ?
                    glm::dvec3(0,1,0) : glm::dvec3(0,0,1)));
                const auto z=glm::cross(x,y);
                for (int k=0;k<3;++k)
                    m.projected[k]=3.141592653589793*r.x*r.y*r.z*
                        glm::length(glm::dvec3(x[k],y[k],z[k])/r);
                if (part.kind==1) colour*=glm::dvec3(.65,.48,.28);
                m.valid=true;
            }
            if (fixed && part.kind==3 && id==0 && !args.empty() && args[0]>0) {
                const glm::vec3 center=Vixen::SVO::TransformPoint(transform,glm::vec3(0));
                const float r=args[0]*part.scale;
                m.solid={center-r*.5f,center+r*.5f};
                m.projected=glm::dvec3(3.141592653589793*double(r)*r);
                m.valid=true;
            } else if (fixed && part.kind==0 && part.chunk<atlas.blocks.size()) {
                const auto& block=*atlas.blocks[part.chunk];
                m.valid=!block.emission && !block.expression.empty() &&
                    std::ranges::all_of(block.expression,[](const auto& op) {
                        return op.opCode==uint8_t(SdfOpCode::Sphere) ||
                               op.opCode==uint8_t(SdfOpCode::RoundedBox) ||
                               op.opCode==uint8_t(SdfOpCode::Ellipsoid) ||
                               op.opCode==uint8_t(SdfOpCode::Union) ||
                               op.opCode==uint8_t(SdfOpCode::Subtract);
                    });
                // A split call can be only one operand of a subtraction.
                // A certificate is safe only for the complete drawn recipe.
                if (block.solid.valid() && !block.emission) {
                    m.solid={Vixen::SVO::TransformPoint(transform,block.solid.low),
                             Vixen::SVO::TransformPoint(transform,block.solid.high)};
                }
                for (const auto& op:block.expression) {
                    mix(shape,op.opCode);
                    for (float v:op.data) mix(shape,std::bit_cast<uint32_t>(v));
                }
            }
            m.weight=std::max(1.e-20,m.projected.x+m.projected.y+m.projected.z);
            m.colour=colour*m.weight;
            m.emission=m.colour*double(material.emission);
            const double y=glm::dot(colour,luma);
            m.second=y*y*m.weight;
            for(int k=0;k<3;++k) mix(look,std::bit_cast<uint32_t>(material.color[k]));
            mix(look,std::bit_cast<uint32_t>(material.emission));
        }
        m.solid=PackSolid(row,node,m.solid);
        // Diameter bounds the separation of any two points in the full
        // branch, regardless of how many levels have been aggregated.
        row[3]=std::bit_cast<uint32_t>(std::nextafter(float(glm::length(d)),FLT_MAX));
        const auto coverage=glm::clamp(m.projected/glm::max(faces,glm::dvec3(1.e-30)),0.,1.);
        row[4]=glm::packUnorm4x8(glm::vec4(glm::vec3(coverage),float((coverage.x+coverage.y+coverage.z)/3.)));
        const auto c=m.colour/m.weight, e=m.emission/m.weight;
        const double y=glm::dot(c,luma);
        row[5]=glm::packHalf2x16(glm::vec2(c));
        row[6]=glm::packHalf2x16({float(c.z),float(std::max(0.,m.second/m.weight-y*y))});
        row[7]=0;
        row[8]=glm::packUnorm2x16({0,.5f});
        row[9]=glm::packHalf2x16(glm::vec2(e));
        row[10]=glm::packHalf2x16({float(e.z),0});
        row[13]=uint32_t(m.valid);
        for (int k:{0,1,2,3,4,7,13}) mix(shape,row[k]);
        for (int k:{5,6,8,9,10}) mix(look,row[k]);
        row[11]=row[12]=result->generation;
        // Terminals have no spatial key. Their CPU-only lookup uses part
        // identity. Out-of-range cells never alias one another at key zero.
        if (node.isCell() && !key) continue;
        const uint64_t identity=node.isCell() ? key : (uint64_t(address.owner)<<32)|address.ordinal;
        if (old) {
            const auto& index=node.isCell() ? old->index : old->partIndex;
            auto found=index.find(identity);
            if (found!=index.end()) {
                auto j=found->second;
                for(int k=0;k<2;++k)
                    row[11+k]=old->rows[j][11+k]+uint32_t(result->signatures[i][k]!=old->signatures[j][k]);
            }
        }
        (node.isCell() ? result->index : result->partIndex).emplace(identity,i);
    }
    return result;
}
}
