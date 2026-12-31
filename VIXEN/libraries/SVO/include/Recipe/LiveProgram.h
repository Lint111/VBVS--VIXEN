#pragma once
#include "Recipe/SdfInstruction.h"
#include <algorithm>
#include <map>
#include <span>
#include <sstream>
#include <vector>

namespace Vixen::SVO::Recipe {
using Program = std::vector<uint32_t>;

// A live row uses the primitive's first seven words. In material readers
// the unused tail holds its literal Transform and its two surface outputs.
// This is transient GPU data only. Never change the authored program.
constexpr uint32_t OperandDepth = 8;
struct LiveOperands {
    static constexpr uint32_t Transform = 8, Transformed = 20, Material = 21, Emission = 22;
    bool painted = false;
    Program ops;   // distance operations for both the interpreter and SPIR-V splicer
    std::vector<SdfInstruction> rows;
};

inline LiveOperands PackLive(std::span<const SdfInstruction> input, bool channels) {
    using Op = SdfOpCode;
    LiveOperands packed;
    size_t depth = 0;
    bool bare = false;
    auto take = [&](Op op) {
        if (input.empty() || input.front().opCode != uint8_t(op)) return false;
        const auto& row = input.front();
        // EditorDocumentModel explicitly marks both inputs of a layer join.
        const bool join = op == Op::Union || op == Op::SmoothUnion;
        if (row.paramMask || (row.inputMask && !(join && row.inputMask == 3))) return false;
        input = input.subspan(1);
        return true;
    };
    while (!input.empty()) {
        const auto* first = input.data();
        if (take(Op::Union) || take(Op::SmoothUnion)) {
            if (depth < 2) return {};
            --depth;
            packed.ops.push_back(first->opCode);
            packed.rows.push_back(*first);
            continue;
        }
        const bool transformed = channels && take(Op::Transform);
        const auto* leaf = input.data();
        if (!(take(Op::Sphere) || take(Op::RoundedBox) || take(Op::Ellipsoid))) return {};
        if (++depth > OperandDepth) return {};
        packed.ops.push_back(leaf->opCode);
        auto& row = packed.rows.emplace_back(*leaf);
        if (!channels) continue;
        row.data[LiveOperands::Transformed] = transformed ? 1.f : 0.f;
        if (transformed) {
            if (!take(Op::RestorePos)) return {};
            // A translated, centred primitive already has exactly the
            // required subtraction. Never reassociate two offsets.
            const auto& t = first->data;
            auto* centre = row.data + (Op(leaf->opCode) == Op::Sphere ? 0 : 4);
            if (t[4] == 0 && t[5] == 0 && t[6] == 0 && t[7] == 1 &&
                t[8] == 1 && t[9] == 1 && t[10] == 1 && t[11] == 1 &&
                centre[0] == 0 && centre[1] == 0 && centre[2] == 0) {
                std::copy_n(t, 3, centre);
                row.data[LiveOperands::Transformed] = 0.f;
            } else {
                std::copy_n(t, 12, row.data + LiveOperands::Transform);
            }
        }
        const auto* ref = input.data();
        if (take(Op::MaterialRef)) {
            if (!take(Op::Attach)) return {};
            packed.painted = true;
            row.data[LiveOperands::Material] = std::max(ref->data[0], 0.f);
        } else {
            bare = true;
            row.data[LiveOperands::Material] = -1.f;
        }
        // Mixed attachment uses the generated transparent-side carry, which
        // cannot be recovered from the winning distance alone.
        if (packed.painted && bare) return {};
        const auto* scalar = input.data();
        row.data[LiveOperands::Emission] = 0.f;
        if (take(Op::PushParam)) {
            if (!take(Op::AttachEmission)) return {};
            row.data[LiveOperands::Emission] = scalar->data[0];
        }
    }
    if (depth != 1) return {};
    return packed;
}

// A lit panel that goes dark changes only its scalar. Pad the ordinary
// unrolled family's operands too, but only after recognizing every leaf.
// A composite's inherited emission or a dynamic attachment is never padded.
inline void BindEmissionOperands(std::vector<SdfInstruction>& program) {
    using Op = SdfOpCode;
    std::vector<SdfInstruction> result;
    size_t copied = 0;
    for (size_t end = 1; end <= program.size(); ++end) {
        if (Op(program[end-1].opCode) != Op::Attach ||
            (end < program.size() && Op(program[end].opCode) == Op::PushParam)) continue;
        result.insert(result.end(), program.begin()+copied, program.begin()+end);
        copied = end;
        result.emplace_back().opCode = uint8_t(Op::PushParam);
        result.emplace_back().opCode = uint8_t(Op::AttachEmission);
    }
    if (copied) {
        result.insert(result.end(), program.begin()+copied, program.end());
        program.swap(result);
    }
}

inline bool Editable(std::span<const SdfInstruction> input) {
    return !PackLive(input, false).ops.empty();
}

// Shared by the original fields and every compatible revision. A new row
// can move the directory without changing the shader's existing aliases.
struct ProgramLibrary {
    struct Binding { uint32_t family, chunk; };
    bool channels = false;
    Binding interpreter{};
    std::map<Program,Binding> fixed;
    std::map<std::string,Binding> functions;
    std::string source,requirements;
};

inline void EmitInterpreter(std::ostream& out) {
    using Op=SdfOpCode;
    static_assert(OperandDepth==8);
    out << "const uint instructionStride=" << std::size(SdfInstruction{}.data) << "u;\n";
    out << "const uint jitTransform=" << LiveOperands::Transform
        << "u, jitTransformed=" << LiveOperands::Transformed
        << "u, jitMaterial=" << LiveOperands::Material
        << "u, jitEmission=" << LiveOperands::Emission << "u;\n";
    out << R"(
uint jitSlot, jitAt, jitBase;
vec3 jitPosition;
float jitLeft, jitRight;
vec3 editVector(uint at) {
    return vec3(recipeWord(at),recipeWord(at+1u),recipeWord(at+2u));
}
#ifdef VIXEN_UBER_RECIPE_MATERIAL
// The channel query keeps the operand address of the winning primitive.
// The same pushes and reductions run in a spliced unit and on its first draw.
uvec4 jitNear, jitFar;
bool jitChannels;
#endif
vec3 jitPoint(uint at, out float scale) {
    scale=1.0;
#ifdef VIXEN_UBER_RECIPE_MATERIAL
    if (jitChannels) {
        jitFar=uvec4(jitNear.w,jitFar.xyz);
        jitNear=uvec4(at,jitNear.xyz);
    }
    if (recipeWord(at+jitTransformed)!=0.) {
        uint t=at+jitTransform;
        scale=recipeWord(t+11u);
        precise vec3 local=SdfCore_Transform(jitPosition,editVector(t),
            vec4(editVector(t+4u),recipeWord(t+7u)),editVector(t+8u));
        return local;
    }
#endif
    return jitPosition;
}
void jitReduce() {
#ifdef VIXEN_UBER_RECIPE_MATERIAL
    if (jitChannels) {
        uint winner=jitRight<jitLeft ? jitNear.x : jitNear.y;
        jitNear=uvec4(winner,jitNear.zw,jitFar.x);
        jitFar=uvec4(jitFar.yzw,0u);
    }
#endif
}
float jitSphere() {
    uint at=jitAt;
    jitAt+=instructionStride;
    float scale;
    vec3 p=jitPoint(at,scale);
    precise float distanceValue=SdfCore_Sphere(p,editVector(at),recipeWord(at+3u))*scale;
    return distanceValue;
}
float jitBox() {
    uint at=jitAt;
    jitAt+=instructionStride;
    float scale;
    vec3 p=jitPoint(at,scale);
    precise float distanceValue=SdfCore_BoxRounded(p-editVector(at+4u),editVector(at),recipeWord(at+3u))*scale;
    return distanceValue;
}
float jitEllipsoid() {
    uint at=jitAt;
    jitAt+=instructionStride;
    float scale;
    vec3 p=jitPoint(at,scale);
    precise float distanceValue=SdfCore_Ellipsoid(p-editVector(at+4u),editVector(at))*scale;
    return distanceValue;
}
float jitUnion() {
    jitReduce();
    jitAt+=instructionStride;
    return SdfCore_Union(jitLeft,jitRight);
}
float jitSmooth() {
    jitReduce();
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
        // A layer join immediately following this push replaces the top
        // in place. jitUnion performs the same channel reduction as usual.
)";
    out << "        if(i+1u<count && selector(jitBase-2u-count+i+1u)=="
        << unsigned(Op::Union) << "u) {\n";
    out << R"(
            jitRight=value;
            jitLeft=low.x;
            low.x=jitUnion();
            ++i;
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
float runEdit(vec3 p,uint base) {
    jitPosition=p;
    jitBase=base;
    jitAt=base+1u;
    jitSlot=selector(base-2u);
    return jitProgram();
}
float editedField(vec3 p,uint base) {
#ifdef VIXEN_UBER_RECIPE_MATERIAL
    jitChannels=false;
#endif
    return runEdit(p,base);
}
#ifdef VIXEN_UBER_RECIPE_MATERIAL
float editedField(vec3 p,uint base,out uint materialId,out float emission) {
    jitChannels=true;
    jitNear=jitFar=uvec4(0);
    float d=runEdit(p,base);
    float id=recipeWord(jitNear.x+jitMaterial);
    materialId=id<0. ? selector(base) : uint(id);
    emission=recipeWord(jitNear.x+jitEmission);
    return d;
}
#endif
)";
}
}
