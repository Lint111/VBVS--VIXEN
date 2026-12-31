#pragma once
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <map>
#include <set>
#include <cstdint>
#include <span>
#include <sstream>
#include <string>
#include <stdexcept>
#include "Recipe/RecipeRegistry.h"
#include "Recipe/RecipeGpuTables.h"
#include "Recipe/RecipeServices.h"

namespace Vixen::SVO::Recipe {

// Ordinary Output instructions use generated output slots. The channel-capable variant is
// selected by MaterialRef/Attach/a declared default or by a generated semantic sidecar; a compact
// slot such as MaterialId's 8 is not itself a sidecar request.
inline bool RecipeRequiresMaterialVariant(const RecipeRegistry::RecipeEntry* entry) noexcept {
    if (!entry) return false;
    if (entry->defaultMaterialId.has_value()) return true;
    const auto materialSidecarChannel = static_cast<float>(
        RecipeMaterialSidecarChannelFor(SEM_MATERIAL_ID));
    const auto carries = [&](const SdfInstruction& instruction) {
        const auto op = static_cast<SdfOpCode>(instruction.opCode);
        if (op == SdfOpCode::MaterialRef || op == SdfOpCode::Attach) return true;
        if (op == SdfOpCode::Output && std::isfinite(instruction.data[0]) &&
            instruction.data[0] == materialSidecarChannel)
            return true;
        return false;
    };
    return std::any_of(entry->bytecode.begin(), entry->bytecode.end(), carries) ||
           std::any_of(entry->planProgram.begin(), entry->planProgram.end(), carries);
}

inline bool RecipeRequiresEmissionVariant(const RecipeRegistry::RecipeEntry* entry) noexcept {
    if (!entry) return false;
    const float emissionSidecarChannel = static_cast<float>(RecipeSidecarChannelFor(SEM_EMISSION));
    const auto carries = [&](const SdfInstruction& instruction) {
        const auto op = static_cast<SdfOpCode>(instruction.opCode);
        if (op == SdfOpCode::AttachEmission) return true;
        if (op == SdfOpCode::Output && std::isfinite(instruction.data[0]) &&
            instruction.data[0] == emissionSidecarChannel)
            return true;
        return false;
    };
    return std::any_of(entry->bytecode.begin(), entry->bytecode.end(), carries) ||
           std::any_of(entry->planProgram.begin(), entry->planProgram.end(), carries);
}

inline bool RecipeRequiresChannelVariant(const RecipeRegistry::RecipeEntry* entry) noexcept {
    return RecipeRequiresMaterialVariant(entry) || RecipeRequiresEmissionVariant(entry);
}

inline bool RegistryRequiresMaterialVariant(const RecipeRegistry& registry) noexcept {
    for (const std::uint32_t id : registry.Ids())
        if (RecipeRequiresChannelVariant(registry.Get(id))) return true;
    return false;
}

static_assert(RecipeMaterialSidecarChannelFor(SEM_MATERIAL_ID) < SEM_COUNT,
              "generated channel vocabulary must expose MaterialId as a semantic sidecar ordinal");
static_assert(RecipeOutputSlotFor(SEM_MATERIAL_ID) != 0u,
              "generated channel vocabulary must expose a non-distance MaterialId output slot");

[[nodiscard]] inline bool RecipeUsesDeclaredPosition(std::span<const SdfInstruction> bytecode) {
    for (const auto& instruction : bytecode) {
        if (static_cast<SdfOpCode>(instruction.opCode) == SdfOpCode::DeclarePosition) return true;
    }
    return false;
}

// The camera frontier and the local distance certificates come from the
// same closed subexpressions. Only pure geometry reaches this reduction.
// Select again at *every* sample, including probes and gradient taps.
// A strict loss leaves the incumbent untouched. At ties and inside a box
// run the original operation. All leaves still use the kernel lowering.
inline std::string LowerUnionCalls(std::span<const SdfInstruction> program,
                                   CompiledRecipeField& field) {
    std::ostringstream functions, body;
    const auto width = std::size(program.front().data);
    size_t certificate = 1 + width * program.size();
    body << "float sdfRecipe_0(vec3 p, uint params, uint base) {\n";
    for (const auto& call : field.calls) {
        std::string requirements;
        auto function = RecipeGpuField(program.subspan(call.begin, call.end - call.begin),
            0, false, {}, 0, true, false, false, 0, false, &requirements, &field.parameterCount);
        if (function.empty()) throw std::runtime_error("unclosed recipe call");
        field.requirements += requirements + "\n";
        const std::string name = "sdfCall_0_" + std::to_string(call.begin);
        function.replace(function.find("sdfRecipe_0("), std::string_view("sdfRecipe_0").size(), name);
        functions << function << '\n';
        const std::string eval = name + "(p, params, base + " + std::to_string(call.begin * width) + "u)";
        if (call.begin == 0) body << "  precise float best = " << eval << ";\n";
        else {
            body << "  if (!recipeExcluded(base + " << certificate << "u, p, best))"
                 << " best = min(best, " << eval << ");\n";
            certificate += 7;
        }
    }
    return functions.str() + body.str() + "  return best;\n}\n";
}

// Compile with a canonical alias to intern exactly equal functions. Alias numbers
// are local to this compilation and independent of the word offsets.
inline CompiledRecipes CompileRecipes(const RecipeRegistry& registry, bool forceMaterial = false,
                                       const RecipeFieldCache& previous = {}) {
    CompiledRecipes result;
    const auto ids = registry.Ids();
    if (ids.empty()) return result;
    if (ids.size() > UINT32_MAX / RecipeDirectoryStride)
        throw std::length_error("recipe directory exceeds address space");
    result.material = forceMaterial || RegistryRequiresMaterialVariant(registry);
    result.slots = ids.size();
    // A structural change outside the supported ABI starts a fresh library.
    auto live = previous.empty() ? nullptr : previous.begin()->second->library;
    if (live && live->channels != result.material) live.reset();
    auto boot=live ? nullptr : std::make_shared<ProgramLibrary>();
    if (boot) {
        boot->channels = result.material;
        auto& alias=boot->interpreter.family;
        while (registry.Get(alias)) ++alias;
    }
    result.words.resize(2 + ids.size() * (RecipeDirectoryStride+2));
    auto offset = [&] {
        if (result.words.size() > UINT32_MAX) throw std::length_error("recipe data exceeds address space");
        return static_cast<uint32_t>(result.words.size());
    };
    std::set<std::string> requirements;
    std::map<std::string_view, uint32_t> interned;
    std::ostringstream fields, calls, distances, chunks;
    std::vector<float> selectors;
    std::map<uint32_t,uint32_t> firstSelector;
    uint32_t chunk = 0;
    if(!live) fields << R"(
// Input spans and program words share the fenced distance frame. Their bases
// come from the body and the program directory respectively.
#define recipeParameters occupancyGrid
float recipeWord(uint address) { return occupancyGrid[address]; }
uint selector(uint address) { return floatBitsToUint(recipeWord(address)); }
uint recipeDirectory(uint id) {
    uint lo=0u, hi=selector(0u);
    while(lo<hi) {
        uint mid=(lo+hi)/2u;
        uint found=selector(2u+14u*mid);
        if (id==found) return 4u+14u*mid;
        if (id<found) hi=mid;
        else lo=mid+1u;
    }
    return 0xffffffffu;
}
bool recipeExcluded(uint i, vec3 p, float best) {
    vec3 lo = vec3(recipeWord(i), recipeWord(i+1u), recipeWord(i+2u));
    vec3 hi = vec3(recipeWord(i+3u), recipeWord(i+4u), recipeWord(i+5u));
    vec3 excess = max(lo - p, p - hi);
    float gap = max(excess.x, max(excess.y, excess.z));
    float lower = gap * recipeWord(i+6u);
    return gap > 0.0 && lower > best + 0.0001 * max(1.0, abs(best));
}
)";
    if (boot) {
        if (result.material) requirements.emplace("#define YK_RECIPE_NEEDS_SdfCore_Transform 1");
        for (auto name : {"Sphere", "SmoothUnion", "Ellipsoid", "BoxRounded", "Union"})
            requirements.emplace(std::string("#define YK_RECIPE_NEEDS_SdfCore_") + name + " 1");
    }
    for (size_t slot = 0; slot < ids.size(); ++slot) {
        const auto id = ids[slot];
        const auto& entry = *registry.Get(id);
        auto program = DrawnProgram(entry);
        // Certified geometry is the closed SDF prefix. The brick publisher
        // consumes the ordinary emission output from the complete program.
        auto first=std::ranges::find_if(program,[](auto& i){ return i.opCode==uint8_t(SdfOpCode::Output); });
        if (first!=program.end() && first->data[0]==float(RecipeOutputInstructionChannelFor(SEM_SDF)) &&
            std::count_if(first,program.end(),[](auto& i){return i.opCode==uint8_t(SdfOpCode::Output);})==2 &&
            program.back().opCode==uint8_t(SdfOpCode::Output) &&
            program.back().data[0]==float(RecipeOutputInstructionChannelFor(SEM_EMISSION)) &&
            !RecipeCalls({program.data(),size_t(first-program.begin())}).empty())
            program.erase(first,program.end());
        const bool declared = RecipeUsesDeclaredPosition(program);
        const bool material = forceMaterial || RecipeRequiresMaterialVariant(&entry);
        bool emission = RecipeRequiresEmissionVariant(&entry);
        auto packed = entry.pathInstances.empty() ? PackLive(program, result.material) : LiveOperands{};
        if (packed.painted && (forceMaterial || emission)) {
            BindEmissionOperands(program);
            emission = true;
        }
        // Parameters stored outside the program (default material, animation
        // values, occupancy and bounds) never enter the lowering cache key.
        std::string input = std::to_string(program.size()) + (material ? "M" : "D") + (emission ? "E" : "");
        auto appendBytes = [&](const auto& rows) {
            const auto bytes = std::as_bytes(std::span(rows));
            if (!bytes.empty()) input.append(reinterpret_cast<const char*>(bytes.data()), bytes.size());
        };
        appendBytes(program);
        appendBytes(entry.pathInstances);
        // A fixed family also fixes the operand layout and output signature.
        // The unit only fixes its distance ops, independent of light strength.
        Program shape;
        if (!packed.ops.empty()) {
            shape.reserve(program.size()+1);
            for (const auto& op : program) shape.push_back(op.opCode);
            shape.push_back(uint32_t(material) | (uint32_t(emission) << 1));
        }
        const bool route = live && !packed.ops.empty();
        auto& field = result.fields[id];
        if (auto prior = previous.find(id); prior != previous.end() &&
            live && prior->second->library == live && prior->second->input == input) {
            field = prior->second;
        } else {
            auto lowered = std::make_shared<CompiledRecipeField>();
            lowered->input = std::move(input);
            lowered->calls = RecipeCalls(program);
            lowered->library=live ? live : boot;
            if (route) {
                if (!live->fixed.contains(shape)) {
                    lowered->edit=std::move(packed.ops);
                    // The interpreter executes the complete expression. Keep
                    // the certified parent for a multi-child hard minimum.
                    if (lowered->calls.size()>1) lowered->calls.clear();
                }
            } else {
                const bool split = lowered->calls.size() > 1;
                const auto lower = [&](bool channels) {
                    std::string requirements;
                    auto function = RecipeGpuField(program, 0, declared, entry.pathInstances, 0u, true,
                        false, channels && material, entry.DefaultMaterial(), channels && emission, &requirements,
                        &lowered->parameterCount);
                    if (function.empty())
                        throw std::runtime_error("recipe " + std::to_string(id) + " is not a closed field");
                    if (!lowered->requirements.empty()) lowered->requirements += "\n";
                    lowered->requirements += requirements;
                    return function;
                };
                // The traversal and gradient queries request no output channels.
                // Keep both signatures in one cached, interned family. A split
                // hard union already has pure geometry, shared by both calls.
                lowered->function = split ? LowerUnionCalls(program, *lowered) : lower(false);
                if (material || emission) {
                    auto& distance = lowered->function;
                    distance.replace(distance.find("sdfRecipe_0("), std::string_view("sdfRecipe_0").size(), "sdfDistance_0");
                    if (split) {
                        distance += "float sdfRecipe_0(vec3 p, uint params, uint base, out uint materialId) {\n"
                                    "  materialId = floatBitsToUint(recipeWord(base));\n"
                                    "  return sdfDistance_0(p, params, base);\n}\n";
                    } else {
                        distance += "\n" + lower(true);
                    }
                }
            }
            field = std::move(lowered);
        }
        ProgramLibrary::Binding binding{};
        bool fresh=false;
        if (live) {
            if (route) binding=field->edit.empty() ? live->fixed.at(shape) : live->interpreter;
            else if (auto hit=live->functions.find(field->function); hit!=live->functions.end())
                binding=hit->second;
            else return CompileRecipes(registry,forceMaterial);
        } else {
            {
                std::istringstream lines(field->requirements);
                for (std::string line; std::getline(lines, line);) requirements.insert(line);
            }
            const auto [family, inserted] = interned.try_emplace(std::string_view(field->function), id);
            fresh=inserted;
            if (fresh) firstSelector.emplace(id,chunk);
            binding={family->second,firstSelector.at(family->second)};
            if (boot) {
                if(!shape.empty()) boot->fixed.emplace(std::move(shape),binding);
                boot->functions.emplace(field->function,binding);
            }
            if (fresh) {
                // All queries of a family share the same representative and
                // word base. Rename their declarations and internal calls together.
                std::string function(field->function);
                for (std::string_view stem : {"sdfRecipe_", "sdfDistance_", "sdfCall_"}) {
                    const auto alias = std::string(stem) + "0";
                    const auto name = std::string(stem) + std::to_string(id);
                    for (size_t pos = 0; (pos = function.find(alias, pos)) != std::string::npos; pos += name.size())
                        function.replace(pos, alias.size(), name);
                }
                fields << function << '\n';
            }
        }

        RecipeMetaRowGpu row;
        for (int axis = 0; axis < 3; ++axis) row.boundCenter[axis] = entry.boundCenter[axis];
        row.boundRadius = entry.boundRadius;
        for (int axis = 0; axis < 3; ++axis) row.gridAabbMin[axis] = entry.occupancyGridAabbMin[axis];
        row.gridCellSize = entry.occupancyGridCellSize;
        row.stepRelaxation = entry.stepRelaxation;
        if (!field->edit.empty()) {
            for(auto op:field->edit) result.words.push_back(std::bit_cast<float>(op));
            result.words.push_back(std::bit_cast<float>(id));
            result.words.push_back(std::bit_cast<float>(uint32_t(field->edit.size())));
        }
        row.operandBase = offset();
        result.words.push_back(std::bit_cast<float>(entry.DefaultMaterial()));
        for (const auto& instruction : field->edit.empty() ? program : packed.rows)
            result.words.insert(result.words.end(), std::begin(instruction.data), std::end(instruction.data));
        // The first operand is unconditional. Store the remaining local
        // certificates beside the parameters, so value edits keep the PSO.
        for (size_t j = 1; j < field->calls.size(); ++j) {
            const auto& call = field->calls[j];
            result.words.insert(result.words.end(), {call.low.x, call.low.y, call.low.z,
                call.high.x, call.high.y, call.high.z, call.slope});
        }
        if (!entry.pathInstances.empty()) {
            const auto bytes = std::as_bytes(std::span(entry.pathInstances));
            const auto start = offset();
            result.words.resize(start + bytes.size() / sizeof(float));
            std::memcpy(result.words.data() + start, bytes.data(), bytes.size());
        }
        row.gridOffset = offset();
        if (!entry.occupancyGridValues.empty()) {
            row.gridDim = entry.occupancyGridDim;
            result.words.insert(result.words.end(), entry.occupancyGridValues.begin(), entry.occupancyGridValues.end());
        }
        // Appending a row of an existing
        // family changes no shader source, even when its parameters relocate.
        static_assert(RecipeDirectoryStride==12);
        const auto address=4+slot*(RecipeDirectoryStride+2);
        result.words[address-2]=std::bit_cast<float>(id);
        result.words[address-1]=std::bit_cast<float>(binding.family);
        std::memcpy(result.words.data()+address,&row,sizeof row);
        uint32_t target=binding.chunk;
        auto bind=[&](uint32_t displacement) {
            selectors.push_back(std::bit_cast<float>(target++));
            selectors.push_back(std::bit_cast<float>(row.operandBase+displacement));
        };
        auto emitCase=[&] {
            chunks<<"    case "<<chunk<<"u: ";
            if (chunk<32) chunks<<"if ((activeChunks & "<<(1u<<chunk)<<"u)==0u) return 3.402823e38; ";
            ++chunk;
        };
        if (field->calls.size()>1) {
            for (auto& part:field->calls) {
                bind(uint32_t(part.begin*std::size(program.front().data)));
                if (fresh) emitCase();
                if (fresh) chunks<<"return sdfCall_"<<id<<"_"<<part.begin<<"(p, params, base);\n";
            }
        } else {
            bind(0);
            if (fresh) emitCase();
            if (fresh) chunks<<"return "
                <<((material || emission) ? "sdfDistance_" : "sdfRecipe_")<<id
                <<"(p, params, base"<<(declared ? ", unusedDeclaredPos" : "")<<");\n";
        }
        if (!fresh) continue;
        auto emitCall=[&](std::ostream& out,bool channels) {
            bool distance=!channels && (material || emission);
            out<<"    case "<<id<<"u: return "<<(distance ? "sdfDistance_" : "sdfRecipe_")<<id
               <<"(p, params, selector(row+8u)";
            if (declared) out<<", unusedDeclaredPos";
            if (channels && material) out<<", materialId";
            if (channels && emission) out<<", emission";
            out<<");\n";
        };
        emitCall(calls,result.material);
        if (result.material) emitCall(distances,false);
    }
    result.words[0]=std::bit_cast<float>(uint32_t(ids.size()));
    result.words[1]=std::bit_cast<float>(offset());
    result.words.insert(result.words.end(),selectors.begin(),selectors.end());
    (void)offset();

    if (live) {
        result.functions=live->source;
        result.requirements=live->requirements;
        return result;
    }
    if (boot) {
        // Extend the switch only after all existing selectors are fixed.
        boot->interpreter.chunk=chunk;
        EmitInterpreter(fields);
        calls << "    case " << boot->interpreter.family << "u: return editedField(p,selector(row+8u)"
              << (result.material ? ",materialId,emission" : "") << ");\n";
        if (result.material)
            distances << "    case " << boot->interpreter.family << "u: return editedField(p,selector(row+8u));\n";
        chunks << "    case " << chunk++ << "u: return editedField(p,base);\n";
    }
    result.requirements = "#define YK_RECIPE_SPECIALIZED 1\n";
    if (result.material) result.requirements += "#define VIXEN_UBER_RECIPE_MATERIAL 1\n";
    for (const auto& line : requirements) result.requirements += line + "\n";
    fields << "float evalRecipeField(uint recipeId, vec3 p, uint params"
           << (result.material ? ", out uint materialId, out float emission" : "") << ") {\n";
    if (result.material) fields << "  materialId = 0u; emission = 0.0;\n";
    fields << "  vec3 unusedDeclaredPos;\n  uint row=recipeDirectory(recipeId); if(row==0xffffffffu) return 3.402823e38; switch(selector(row-1u)) {\n" << calls.str()
           << "    default: return 0.0;\n  }\n}\n";
    if (result.material) {
        fields << "float evalRecipeField(uint recipeId, vec3 p, uint params) {\n"
               << "  vec3 unusedDeclaredPos;\n  uint row=recipeDirectory(recipeId); if(row==0xffffffffu) return 3.402823e38; switch(selector(row-1u)) {\n" << distances.str()
               << "    default: return 0.0;\n  }\n}\n";
    }
    fields << "float evalTileChunk(uint slot, vec3 p, uint params, uint activeChunks) {\n"
           << "  vec3 unusedDeclaredPos;\n  uint at=selector(1u)+slot*2u,base=selector(at+1u); switch(selector(at)) {\n" << chunks.str()
           << "    default: return 3.402823e38;\n  }\n}\n";
    fields << R"(
void getRecipeBoundSphere(uint recipeId, out vec3 center, out float radius, out float relaxation) {
    uint i = recipeDirectory(recipeId);
    center = vec3(0.0); radius = 0.0; relaxation = 1.0;
    if (i == 0xffffffffu) return;
    center = vec3(recipeWord(i), recipeWord(i+1u), recipeWord(i+2u));
    radius = recipeWord(i+3u);
    relaxation = recipeWord(i+11u);
}
void getRecipeOccupancyGrid(uint recipeId, out uint gridOffset, out uint gridDim,
                            out vec3 gridAabbMin, out float gridCellSize) {
    uint i = recipeDirectory(recipeId);
    gridOffset = 0u; gridDim = 0u; gridAabbMin = vec3(0.0); gridCellSize = 0.0;
    if (i == 0xffffffffu) return;
    gridAabbMin = vec3(recipeWord(i+4u), recipeWord(i+5u), recipeWord(i+6u));
    gridCellSize = recipeWord(i+7u);
    gridOffset = floatBitsToUint(recipeWord(i+9u));
    gridDim = floatBitsToUint(recipeWord(i+10u));
}
)";
    fields << "\n#undef recipeParameters\n";
    result.functions = fields.str();
    if(boot) {
        boot->source=result.functions;
        boot->requirements=result.requirements;
    }
    return result;
}

inline std::string SpliceProceduralRecipesIntoSource(std::string source, const CompiledRecipes& recipes) {
    constexpr std::string_view marker = "// VIXEN_UBER_RECIPE_SPLICE_MARKER";
    const size_t at = source.find(marker);
    if (at == std::string::npos) throw std::runtime_error("VIXEN_UBER_RECIPE_SPLICE_MARKER missing");
    if (!recipes.slots) return source;
    source.insert(at + marker.size(), "\n#define VIXEN_UBER_RECIPE_SPLICED 1\n" + recipes.functions);
    const auto version = source.find("#version");
    source.insert(version == std::string::npos ? 0 : source.find('\n', version) + 1, recipes.requirements);
    return source;
}

inline std::string SpliceProceduralRecipesIntoSource(const std::string& source, const RecipeRegistry& registry,
    std::vector<float>* words = nullptr,
    std::vector<Yeroket::Sdf::Kernels::GlyphOutlineInstance>* glyphs = nullptr) {
    auto compiled = CompileRecipes(registry);
    if (words) *words = std::move(compiled.words);
    if (glyphs) {
        const auto blob = registry.GlyphOutlineBlob();
        glyphs->assign(blob.begin(), blob.end());
    }
    return SpliceProceduralRecipesIntoSource(source, compiled);
}

} // namespace Vixen::SVO::Recipe
