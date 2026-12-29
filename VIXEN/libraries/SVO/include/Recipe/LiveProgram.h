#pragma once
#include "Recipe/SdfInstruction.h"
#include <map>
#include <span>
#include <sstream>
#include <vector>

namespace Vixen::SVO::Recipe {
using Program = std::vector<uint32_t>;

// Every reader knows this bounded, fixed-operand ABI at boot. A deeper
// expression, mask, side output or unknown operation keeps normal lowering.
constexpr uint32_t OperandDepth = 8;
inline bool Editable(std::span<const SdfInstruction> input) {
    size_t depth=0;
    for(auto& row:input) {
        if(row.paramMask || row.inputMask) return false;
        switch(SdfOpCode(row.opCode)) {
        case SdfOpCode::Sphere:
        case SdfOpCode::RoundedBox:
        case SdfOpCode::Ellipsoid:
            if(++depth>OperandDepth) return false;
            break;
        case SdfOpCode::Union:
        case SdfOpCode::SmoothUnion:
            if(depth<2) return false;
            --depth;
            break;
        default: return false;
        }
    }
    return depth==1;
}

// Shared by the original fields and every compatible revision. A new row
// can move the directory without changing the shader's existing aliases.
struct ProgramLibrary {
    struct Binding { uint32_t family, chunk; };
    Binding interpreter{};
    std::map<Program,Binding> fixed;
    std::map<std::string,Binding> functions;
    std::string source,requirements;
};

inline void EmitInterpreter(std::ostream& out) {
    using Op=SdfOpCode;
    static_assert(OperandDepth==8);
    out << "const uint instructionStride=" << std::size(SdfInstruction{}.data) << "u;\n";
    out << R"(
uint jitSlot, jitAt, jitBase;
vec3 jitPosition;
float jitLeft, jitRight;
vec3 editVector(uint at) {
    return vec3(recipeWord(at),recipeWord(at+1u),recipeWord(at+2u));
}
float jitSphere() {
    uint at=jitAt;
    jitAt+=instructionStride;
    return SdfCore_Sphere(jitPosition,editVector(at),recipeWord(at+3u));
}
float jitBox() {
    uint at=jitAt;
    jitAt+=instructionStride;
    return SdfCore_BoxRounded(jitPosition-editVector(at+4u),editVector(at),recipeWord(at+3u));
}
float jitEllipsoid() {
    uint at=jitAt;
    jitAt+=instructionStride;
    return SdfCore_Ellipsoid(jitPosition-editVector(at+4u),editVector(at));
}
float jitUnion() {
    jitAt+=instructionStride;
    return SdfCore_Union(jitLeft,jitRight);
}
float jitSmooth() {
    uint at=jitAt;
    jitAt+=instructionStride;
    return SdfCore_SmoothUnion(jitLeft,jitRight,recipeWord(at+2u));
}
float jitInterpret() {
    uint count=selector(jitBase-1u);
    // Each push or reduction is a fixed shuffle. Keep the top pair in
    // registers and avoid dynamically indexing a private array per lane.
    vec4 low=vec4(0), high=vec4(0);
    for(uint i=0u;i<count;++i) {
        uint op=selector(jitBase-2u-count+i);
        float value;
)";
    out << "        if(op==" << unsigned(Op::Sphere) << "u) value=jitSphere();\n"
        << "        else if(op==" << unsigned(Op::Ellipsoid) << "u) value=jitEllipsoid();\n"
        << "        else if(op==" << unsigned(Op::RoundedBox) << "u) value=jitBox();\n"
        << "        else {\n"
        << "            jitRight=low.x;\n"
        << "            jitLeft=low.y;\n"
        << "            value=op==" << unsigned(Op::Union) << "u ? jitUnion() : jitSmooth();\n";
    out << R"(
            low=vec4(value,low.zw,high.x);
            high=vec4(high.yzw,0.);
            continue;
        }
        high=vec4(low.w,high.xyz);
        low=vec4(value,low.xyz);
    }
    return low.x;
}
// The splice target has no parameters, local variables or decorations.
// The default switch arm still interprets every other edited field.
float jitProgram() { return jitInterpret(); }
float editedField(vec3 p,uint base) {
    jitPosition=p;
    jitBase=base;
    jitAt=base+1u;
    jitSlot=selector(base-2u);
    return jitProgram();
}
)";
}
}
