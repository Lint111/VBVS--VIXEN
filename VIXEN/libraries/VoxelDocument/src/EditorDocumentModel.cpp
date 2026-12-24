#include "EditorDocumentModel.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <fstream>
#include <iterator>
#include <limits>
#include <optional>
#include <span>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#include "Recipe/RecipeBounds.h"
#include "Recipe/RecipeServices.h"
#include "Recipe/generated/RecipeContainer.g.h"
#include "Recipe/generated/GlyphOutlineInstance.g.hpp"
#include "Recipe/generated/PathInstance.g.hpp"
#include "VoxelChannelFormat.h"
#include <RecipeSimd.g.hpp>

namespace Vixen::Editor {

namespace {

using Yeroket::Sdf::Generated::SdfInstruction;
using Vixen::SVO::Recipe::SdfOpCode;

template <size_t N>
std::string DecodeFixedText(const uint8_t (&bytes)[N]) {
    size_t size = 0;
    while (size < N && bytes[size] != 0u) ++size;
    return std::string(reinterpret_cast<const char*>(bytes), size);
}

template <size_t N>
void EncodeFixedText(const std::string& value, uint8_t (&bytes)[N]) {
    std::fill(std::begin(bytes), std::end(bytes), 0u);
    const size_t count = std::min(value.size(), N);
    if (count != 0u) std::memcpy(bytes, value.data(), count);
}

using Yeroket::Sdf::Generated::VoxelDocComment;
using Yeroket::Sdf::Generated::VoxelDocElement;
using Yeroket::Sdf::Generated::VoxelDocumentView;

// Calls visit(comment) for every comment of a document compiled for editing.
template <typename Visit>
void ForEachComment(const VoxelDocumentView& view, Visit&& visit) {
    const uint8_t* at = view.edit.comments;
    VoxelDocComment comment{};
    for (uint32_t i = 0; i < view.edit.commentCount; ++i)
        if (Yeroket::Sdf::Generated::NextVoxelDocComment(at, view.edit.end, comment)) visit(comment);
}

bool CheckParameterName(const std::string& name, DocumentDiagnostic& diagnostic) {
    diagnostic.Clear();
    if (!name.empty() && name.size() <= EditorDocumentModel::kMaximumParameterNameBytes &&
        name.find('\0') == std::string::npos) return true;
    diagnostic = {DocumentDiagnosticCode::InvalidParameterName,
                  "an input name has 1 to " + std::to_string(EditorDocumentModel::kMaximumParameterNameBytes) +
                      " bytes (got " + std::to_string(name.size()) + ")"};
    return false;
}

bool ReadsParameterSlot(const SdfInstruction& instruction, uint32_t slot) {
    const float first = instruction.data[0];
    switch (static_cast<SdfOpCode>(instruction.opCode)) {
        case SdfOpCode::ReadParam:
        case SdfOpCode::ReadParamU32:
        case SdfOpCode::ReadParamQ16: return first == static_cast<float>(slot);
        case SdfOpCode::ReadParamFloat3: return first <= static_cast<float>(slot) && static_cast<float>(slot) < first + 3.0f;
        default: return false;
    }
}

// Whether the one value a node leaves is the distance to a shape. The graph's types do not tell: a distance and a plain
// number are both Float. So a node has a shape if it makes one, or if one of its inputs is the value of a node that has.
bool HasShape(const Vixen::SVO::Recipe::SdfGraphView& graph, uint32_t nodeIndex) {
    using namespace Vixen::SVO::Recipe;
    std::vector<bool> shaped(nodeIndex + 1u);
    for (uint32_t i = 0; i <= nodeIndex; ++i) {  // a node's inputs come before it
        const SdfGraphNode& node = graph.nodes[i];
        if (node.outputCount != 1u) continue;
        const auto op = static_cast<SdfOpCode>(node.opcode);
        shaped[i] = node.opcodeInfo->category == SdfOpCategory::Primitive || op == SdfOpCode::Instance ||
                    op == SdfOpCode::InvokeRecipe || op == SdfOpCode::DistanceTo;
        for (uint32_t input = node.firstInput; input < node.firstInput + node.inputCount; ++input)
            if (graph.inputs[input].source == SdfGraphInputSource::NodeOutput && shaped[graph.inputs[input].sourceNode])
                shaped[i] = true;
    }
    return shaped[nodeIndex];
}

DocumentComment DecodeComment(const VoxelDocComment& comment) {
    return {comment.place, std::string(comment.field, comment.fieldBytes),
            std::string(comment.text, comment.textBytes)};
}

// The comments of `before`, lined up with `after`: an instruction that both programs hold keeps its
// comments. Program edits insert or remove instructions, so one forward pass finds all of them.
std::vector<DocumentComments> CarryComments(std::span<const SdfInstruction> before,
                                            std::vector<DocumentComments> comments,
                                            std::span<const SdfInstruction> after) {
    const auto same = [](const SdfInstruction& a, const SdfInstruction& b) {
        return std::memcmp(&a, &b, sizeof(SdfInstruction)) == 0;
    };
    const bool grew = after.size() > before.size();
    std::vector<DocumentComments> carried(after.size());
    for (size_t from = 0, to = 0; from < before.size() && to < after.size();) {
        if (same(before[from], after[to])) carried[to++] = std::move(comments[from++]);
        else if (grew) ++to;
        else ++from;
    }
    return carried;
}

bool IsByteValue(float value) {
    return std::isfinite(value) && value >= 0.0f && value <= 255.0f &&
           std::floor(value) == value;
}

constexpr uint32_t kVdc1LegacyVersion = 1u;
constexpr uint32_t kVdc1ParameterVersion = 2u;
constexpr uint32_t kVdc1MaterialVersion = 3u;
constexpr uint32_t kVdc1ReferenceVersion = 4u;
constexpr uint32_t kVdc1LayerPortVersion = 5u;
constexpr uint32_t kMaximumReferences = 32u;
constexpr uint32_t kMaximumWires = 64u;
constexpr uint32_t kMaximumBindings = 32u;
constexpr size_t kReferenceIdBytes = 64u;
constexpr size_t kPortNameBytes = 32u;
constexpr size_t kQueryIdBytes = 64u;

bool IsValidMaterialTriple(uint32_t major, uint32_t minor, uint32_t majorPercent) {
    if (major == 0u && minor == 0u && majorPercent == 0u) return true;
    return major != 0u && minor != 0u && majorPercent >= 1u && majorPercent <= 99u;
}

bool HasTransformWrapper(const std::vector<SdfInstruction>& program);

bool IsRecipeInstruction(const std::vector<SdfInstruction>& program, uint32_t& tableIndex) {
    size_t instructionIndex = 0u;
    if (program.size() == 3u && HasTransformWrapper(program)) {
        instructionIndex = 1u;
    } else if (program.size() != 1u) {
        return false;
    }
    if (program[instructionIndex].opCode != static_cast<uint8_t>(SdfOpCode::InvokeRecipe)) return false;
    const float rawIndex = program[instructionIndex].data[0];
    if (!std::isfinite(rawIndex) || rawIndex < 0.0f ||
        rawIndex >= static_cast<float>(std::numeric_limits<uint32_t>::max()) ||
        std::floor(rawIndex) != rawIndex) return false;
    tableIndex = static_cast<uint32_t>(rawIndex);
    return true;
}

bool ReadReferenceIndex(const SdfInstruction& instruction, uint32_t& index) {
    const float rawIndex = instruction.data[0];
    if (!std::isfinite(rawIndex) || rawIndex < 0.0f ||
        rawIndex >= static_cast<float>(std::numeric_limits<uint32_t>::max()) ||
        std::floor(rawIndex) != rawIndex) {
        return false;
    }
    index = static_cast<uint32_t>(rawIndex);
    return true;
}

bool MaterialSuffix(const std::vector<SdfInstruction>& program, size_t& suffixIndex,
                    uint32_t& tableIndex) {
    if (program.size() < 2u ||
        program[program.size() - 2u].opCode != static_cast<uint8_t>(SdfOpCode::MaterialRef) ||
        program.back().opCode != static_cast<uint8_t>(SdfOpCode::Attach)) {
        return false;
    }
    if (!ReadReferenceIndex(program[program.size() - 2u], tableIndex)) return false;
    suffixIndex = program.size() - 2u;
    return true;
}

void PruneTrailingUnusedReferences(const std::vector<EditableDocumentLayer>& layers,
                                   std::vector<std::string>& references,
                                   const std::string& protectedReference) {
    while (!references.empty()) {
        const uint32_t candidate = static_cast<uint32_t>(references.size() - 1u);
        bool used = !protectedReference.empty() && references[candidate] == protectedReference;
        for (const auto& layer : layers) {
            for (const auto& instruction : layer.program) {
                const auto opcode = static_cast<SdfOpCode>(instruction.opCode);
                if (opcode != SdfOpCode::InvokeRecipe && opcode != SdfOpCode::MaterialRef) continue;
                uint32_t index = 0u;
                if (ReadReferenceIndex(instruction, index) && index == candidate) {
                    used = true;
                    break;
                }
            }
            if (used) break;
        }
        if (used) break;
        references.pop_back();
    }
}

bool IsWireIndexedArgument(Vixen::SVO::Recipe::SdfArgumentSource source) {
    using Source = Vixen::SVO::Recipe::SdfArgumentSource;
    return source == Source::FieldPort || source == Source::SetPort;
}

// Replaces every wire index in the layers' programs by `newIndex(index)`.
template <typename NewIndex>
void MapWireIndices(std::vector<EditableDocumentLayer>& layers, NewIndex newIndex) {
    const auto map = [&newIndex](float& raw) {
        if (std::isfinite(raw) && raw >= 0.0f && std::floor(raw) == raw)
            raw = static_cast<float>(newIndex(static_cast<size_t>(raw)));
    };
    for (auto& layer : layers) {
        for (auto& instruction : layer.program) {
            const auto* info = Vixen::SVO::Recipe::FindSdfOpInfo(
                static_cast<Vixen::SVO::Recipe::SdfOpCode>(instruction.opCode));
            if (info == nullptr) continue;
            if (static_cast<SdfOpCode>(instruction.opCode) == SdfOpCode::ReadPort) map(instruction.data[0]);
            const auto* args = Vixen::SVO::Recipe::SdfOpArguments(*info);
            for (uint32_t i = 0; i < info->argumentCount; ++i)
                if (IsWireIndexedArgument(args[i].source)) map(instruction.data[args[i].offset]);
        }
    }
}

void RewriteWireIndices(std::vector<EditableDocumentLayer>& layers, size_t removedIndex) {
    MapWireIndices(layers, [removedIndex](size_t index) {
        return index == removedIndex ? size_t{0} : index > removedIndex ? index - 1u : index;
    });
}

// The positions in `wires` of the links that layer `readerId` does not read through, in order.
std::vector<size_t> WiresOfOtherReaders(const std::vector<LayerWire>& wires, uint32_t readerId) {
    std::vector<size_t> positions;
    for (size_t i = 0; i < wires.size(); ++i)
        if (wires[i].readerLayerId != readerId) positions.push_back(i);
    return positions;
}

void BindWireIndex(std::vector<EditableDocumentLayer>& layers, uint32_t readerIndex,
                   std::string_view input, size_t wireIndex) {
    if (readerIndex >= layers.size()) return;
    for (auto& instruction : layers[readerIndex].program) {
        const auto* info = Vixen::SVO::Recipe::FindSdfOpInfo(
            static_cast<Vixen::SVO::Recipe::SdfOpCode>(instruction.opCode));
        if (info == nullptr) continue;
        if (input == "read" && static_cast<SdfOpCode>(instruction.opCode) == SdfOpCode::ReadPort) {
            instruction.data[0] = static_cast<float>(wireIndex);
        }
        const auto* args = Vixen::SVO::Recipe::SdfOpArguments(*info);
        for (uint32_t i = 0; i < info->argumentCount; ++i) {
            if (IsWireIndexedArgument(args[i].source) && input == args[i].name) {
                instruction.data[args[i].offset] = static_cast<float>(wireIndex);
            }
        }
    }
}

constexpr float kDegreesToRadians = 0.017453292519943295f;
constexpr float kRadiansToDegrees = 57.29577951308232f;

bool PushesPosition(uint8_t opCode) {
    switch (static_cast<SdfOpCode>(opCode)) {
        case SdfOpCode::Transform:
        case SdfOpCode::Twist:
        case SdfOpCode::Bend:
        case SdfOpCode::Elongate:
        case SdfOpCode::MirrorX:
        case SdfOpCode::MirrorY:
        case SdfOpCode::MirrorZ:
        case SdfOpCode::RepeatInfinite:
        case SdfOpCode::RepeatLimited:
        case SdfOpCode::Revolution:
            return true;
        default:
            return false;
    }
}

// True when the program is exactly one Transform ... RestorePos pair around its whole body.
bool HasTransformWrapper(const std::vector<SdfInstruction>& program) {
    if (program.size() < 2u) return false;
    if (program.front().opCode != static_cast<uint8_t>(SdfOpCode::Transform)) return false;
    if (program.back().opCode != static_cast<uint8_t>(SdfOpCode::RestorePos)) return false;
    int depth = 0;
    for (size_t i = 0; i < program.size(); ++i) {
        const uint8_t op = program[i].opCode;
        if (PushesPosition(op)) {
            ++depth;
        } else if (op == static_cast<uint8_t>(SdfOpCode::RestorePos)) {
            --depth;
            if (depth == 0 && i + 1u != program.size()) return false;
            if (depth < 0) return false;
        }
    }
    return depth == 0;
}

// A Provide layer is only read by others, so it draws no copies itself.
bool PlacesCopies(const Yeroket::Sdf::Generated::VoxelDocLayerView& layer) {
    return layer.header->op != 4u &&
           std::any_of(layer.instructions, layer.instructions + layer.header->instructionCount, [](const auto& instruction) {
               return static_cast<SdfOpCode>(instruction.opCode) == SdfOpCode::Instance;
           });
}

bool AllFinite(const std::array<float, 3>& values) {
    return std::isfinite(values[0]) && std::isfinite(values[1]) && std::isfinite(values[2]);
}

// Unit quaternion xyzw of R = Rz(z) * Ry(y) * Rx(x) (angles in radians).
std::array<float, 4> QuaternionFromEuler(float x, float y, float z) {
    const float cx = std::cos(x * 0.5f), sx = std::sin(x * 0.5f);
    const float cy = std::cos(y * 0.5f), sy = std::sin(y * 0.5f);
    const float cz = std::cos(z * 0.5f), sz = std::sin(z * 0.5f);
    return {sx * cy * cz - cx * sy * sz,
            cx * sy * cz + sx * cy * sz,
            cx * cy * sz - sx * sy * cz,
            cx * cy * cz + sx * sy * sz};
}

std::array<float, 3> EulerFromQuaternion(const std::array<float, 4>& q) {
    const float x = q[0], y = q[1], z = q[2], w = q[3];
    const float r20 = 2.0f * (x * z - y * w);
    const float sinY = std::clamp(-r20, -1.0f, 1.0f);
    float rx, rz;
    if (std::fabs(sinY) > 0.999999f) {
        rx = std::atan2(-2.0f * (y * z - x * w), 1.0f - 2.0f * (x * x + z * z));
        rz = 0.0f;
    } else {
        rx = std::atan2(2.0f * (y * z + x * w), 1.0f - 2.0f * (x * x + y * y));
        rz = std::atan2(2.0f * (x * y + z * w), 1.0f - 2.0f * (y * y + z * z));
    }
    return {rx, std::asin(sinY), rz};
}

// The index of the one primitive instruction in a graph-shaped layer, or nullopt. The graph
// editor keeps the existing primitive inspector as a convenience projection: it is valid for a
// program with exactly one primitive anywhere in its generated instruction graph (including the
// Transform/domain nodes around the primitive), not only for the old three-instruction shape.
std::optional<size_t> FindPrimitiveInstruction(const std::vector<SdfInstruction>& program) {
    std::optional<size_t> found;
    for (size_t i = 0; i < program.size(); ++i) {
        const auto* info = Vixen::SVO::Recipe::FindSdfOpInfo(static_cast<SdfOpCode>(program[i].opCode));
        if (info == nullptr || info->category != Vixen::SVO::Recipe::SdfOpCategory::Primitive) continue;
        if (found.has_value()) return std::nullopt;
        found = i;
    }
    return found;
}

// The InstructionData arguments of an opcode (the editable fields), in table order.
std::vector<const Vixen::SVO::Recipe::SdfOpArgument*> EditableArguments(SdfOpCode opcode) {
    std::vector<const Vixen::SVO::Recipe::SdfOpArgument*> out;
    const auto* info = Vixen::SVO::Recipe::FindSdfOpInfo(opcode);
    if (info == nullptr) return out;
    const auto* arguments = Vixen::SVO::Recipe::SdfOpArguments(*info);
    for (uint32_t i = 0; i < info->argumentCount; ++i) {
        if (arguments[i].source == Vixen::SVO::Recipe::SdfArgumentSource::InstructionData) {
            out.push_back(&arguments[i]);
        }
    }
    return out;
}

// Wraps `program` in the placement Transform ... RestorePos pair (nothing for the identity placement).
void WrapInTransform(std::vector<SdfInstruction>& program, const LayerTransform& transform) {
    if (transform.IsIdentity()) return;
    SdfInstruction xform{};
    xform.opCode = static_cast<uint8_t>(SdfOpCode::Transform);
    xform.data[0] = transform.position[0];
    xform.data[1] = transform.position[1];
    xform.data[2] = transform.position[2];
    const auto q = QuaternionFromEuler(transform.rotationDegrees[0] * kDegreesToRadians,
                                       transform.rotationDegrees[1] * kDegreesToRadians,
                                       transform.rotationDegrees[2] * kDegreesToRadians);
    xform.data[4] = 0.0f - q[0];  // 0 - x keeps +0 for an identity rotation (never -0)
    xform.data[5] = 0.0f - q[1];
    xform.data[6] = 0.0f - q[2];
    xform.data[7] = q[3];
    xform.data[8] = 1.0f / transform.scale[0];
    xform.data[9] = 1.0f / transform.scale[1];
    xform.data[10] = 1.0f / transform.scale[2];
    // A distance through a non-uniform scale is only bounded, never exact; the smallest axis
    // scale keeps the bound conservative (exact for uniform scale).
    xform.data[11] = std::min({transform.scale[0], transform.scale[1], transform.scale[2]});
    SdfInstruction restore{};
    restore.opCode = static_cast<uint8_t>(SdfOpCode::RestorePos);
    program.insert(program.begin(), xform);
    program.push_back(restore);
}

DocumentDiagnostic NotEditable(uint32_t index) {
    return {DocumentDiagnosticCode::FieldNotEditable,
            "layer " + std::to_string(index) +
                " is not a Transform + one primitive (+RestorePos) program; its shape fields are not editable"};
}

}  // namespace

bool EditorDocumentModel::MakePrimitiveLayer(SdfOpCode primitive, const std::string& name,
                                             EditableDocumentLayer& out,
                                             DocumentDiagnostic& diagnostic) {
    diagnostic.Clear();
    const auto* info = Vixen::SVO::Recipe::FindSdfOpInfo(primitive);
    if (info == nullptr || info->category != Vixen::SVO::Recipe::SdfOpCategory::Primitive) {
        diagnostic = {DocumentDiagnosticCode::InvalidPrimitive,
                      "opcode " + std::to_string(static_cast<unsigned>(primitive)) +
                          " is not a Primitive in the recipe op catalogue"};
        return false;
    }
    SdfInstruction instruction{};
    instruction.opCode = static_cast<uint8_t>(primitive);
    const auto* arguments = Vixen::SVO::Recipe::SdfOpArguments(*info);
    for (uint32_t i = 0; i < info->argumentCount; ++i) {
        const auto& argument = arguments[i];
        // Position and value-stack arguments are the evaluator's inputs, not user fields.
        if (argument.source == Vixen::SVO::Recipe::SdfArgumentSource::Position ||
            argument.source == Vixen::SVO::Recipe::SdfArgumentSource::ValueStack) {
            continue;
        }
        if (!argument.hasDefault) {
            diagnostic = {DocumentDiagnosticCode::InvalidPrimitive,
                          std::string("primitive ") + info->name + " argument '" + argument.name +
                              "' declares no default; the catalogue cannot build it"};
            return false;
        }
        for (uint32_t c = 0; c < argument.width; ++c) {
            instruction.data[argument.offset + c] = argument.defaultValue[c];
        }
    }
    if (!ValidateLayerName(name, diagnostic)) return false;
    out = EditableDocumentLayer{};
    out.name = name;
    out.program.push_back(instruction);
    return true;
}

std::string EditorDocumentModel::DisplayName(std::string_view opcodeName) {
    const auto isUpper = [](char ch) { return ch >= 'A' && ch <= 'Z'; };
    const auto isLower = [](char ch) { return ch >= 'a' && ch <= 'z'; };
    std::string out;
    out.reserve(opcodeName.size() + 4);
    for (size_t i = 0; i < opcodeName.size(); ++i) {
        const char ch = opcodeName[i];
        const bool boundary = i != 0 && isUpper(ch) &&
            (isLower(opcodeName[i - 1]) || (isUpper(opcodeName[i - 1]) && i + 1 < opcodeName.size() && isLower(opcodeName[i + 1])));
        if (boundary) out.push_back(' ');
        out.push_back(ch);
    }
    return out;
}

int EditorDocumentModel::FilterRank(std::string_view opcodeName, std::string_view filter) {
    const auto lower = [](std::string_view text) {
        std::string out(text);
        for (char& ch : out) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
        return out;
    };
    const std::string needle = lower(filter);
    if (needle.empty()) return 0;
    const std::string name = lower(opcodeName);
    const std::string display = lower(DisplayName(opcodeName));
    if (name.rfind(needle, 0) == 0 || display.rfind(needle, 0) == 0) return 0;
    for (size_t i = 1; i < display.size(); ++i) {
        if (display[i - 1] == ' ' && display.compare(i, needle.size(), needle) == 0) return 1;
    }
    if (name.find(needle) != std::string::npos || display.find(needle) != std::string::npos) return 2;
    return -1;
}

std::vector<EditorDocumentModel::PrimitiveChoice> EditorDocumentModel::CreatablePrimitives(std::string_view filter) {
    static constexpr const char* kCategories[] = {"Control", "Domain", "Vector", "Primitive",
                                                  "Combine", "Modifier", "Input", "Expression"};
    struct Ranked { int rank; PrimitiveChoice choice; };
    std::vector<Ranked> ranked;
    for (const auto& info : Vixen::SVO::Recipe::SdfOpInfoTable) {
        if (info.category != Vixen::SVO::Recipe::SdfOpCategory::Primitive ||
            !CanMakePrimitive(static_cast<SdfOpCode>(info.opcode))) continue;
        const int rank = FilterRank(info.name, filter);
        if (rank < 0) continue;
        ranked.push_back({rank, {info.name, DisplayName(info.name), kCategories[static_cast<size_t>(info.category)]}});
    }
    std::sort(ranked.begin(), ranked.end(), [](const Ranked& a, const Ranked& b) {
        return a.rank != b.rank ? a.rank < b.rank : a.choice.name < b.choice.name;
    });
    std::vector<PrimitiveChoice> out;
    out.reserve(ranked.size());
    for (auto& entry : ranked) out.push_back(std::move(entry.choice));
    return out;
}

bool EditorDocumentModel::CanMakePrimitive(SdfOpCode primitive, std::string* reason) {
    EditableDocumentLayer scratch;
    DocumentDiagnostic diagnostic;
    const bool ok = MakePrimitiveLayer(primitive, "probe", scratch, diagnostic);
    if (!ok && reason != nullptr) *reason = diagnostic.message;
    return ok;
}

void EditorDocumentModel::DeriveBoundsOf(const Vixen::SVO::RecipeRegistry::RecipeEntry& entry,
                                         std::array<float, 3>& center, float& radius) const {
    // Prefer the kernel analysis service, which owns the certified recipe bound transfer rules.
    // Keep the finite-domain estimator below for position wrappers that the service does not yet
    // certify (for example MirrorX and RepeatLimited).
    constexpr uint32_t kDefaultBakeResolution = 64u;
    center = {0.0f, 0.0f, 0.0f};
    radius = static_cast<float>(kDefaultBakeResolution) * 0.86602540378f;
    std::array<float, 6> maxima{};
    for (uint32_t i = 0; i < ParameterCount(); ++i) {
        const uint32_t slot = ParameterSlot(i);
        if (slot < maxima.size()) maxima[slot] = ParameterMax(i);
    }
    // MaterialRef + Attach are a typed output suffix, not geometry. Strip those generated
    // channel instructions before asking the bounds transfer to classify the shape; otherwise
    // a material-bearing document falls back to the full 64-voxel bake cube while its neutral
    // counterpart receives the tight primitive bounds. The same filtered program therefore
    // drives both stored placement and procedural framing.
    std::vector<SdfInstruction> geometryProgram;
    for (const auto& instruction : Vixen::SVO::Recipe::DrawnProgram(entry)) {
        const auto opcode = static_cast<SdfOpCode>(instruction.opCode);
        if (opcode == SdfOpCode::MaterialRef || opcode == SdfOpCode::Attach) continue;
        geometryProgram.push_back(instruction);
    }

    const auto parameters = EffectiveParameterValues();
    Vixen::SVO::RecipeRegistry::RecipeEntry analysisEntry;
    analysisEntry.bytecode = geometryProgram;
    analysisEntry.parameterValues.assign(parameters.begin(), parameters.end());
    Vixen::SVO::Recipe::RecipeRegistrationOptions analysisOptions;
    analysisOptions.occupancy = false;
    analysisOptions.shells = false;
    const auto analysis = Vixen::SVO::Recipe::AnalyzeRecipeRegistration(
        analysisEntry, radius, 0.9f, 64u, 16u, analysisOptions);
    if (analysis.boundSource == Vixen::SVO::Recipe::RecipeRegistrationAnalysis::BoundSource::Derived &&
        std::isfinite(analysisEntry.boundRadius) && analysisEntry.boundRadius > 0.0f) {
        center = {analysisEntry.boundCenter.x, analysisEntry.boundCenter.y, analysisEntry.boundCenter.z};
        radius = analysisEntry.boundRadius;
        return;
    }

    const auto derived = Vixen::SVO::Recipe::DeriveConservativeBounds(
        geometryProgram.data(), static_cast<uint32_t>(geometryProgram.size()), maxima);
    if (derived.ok && std::isfinite(derived.radius) && derived.radius > 0.0f) {
        center = {derived.center.x, derived.center.y, derived.center.z};
        radius = derived.radius;
        return;
    }

    const uint32_t bakeResolution = entry.bakeResolution != 0u
        ? entry.bakeResolution : kDefaultBakeResolution;
    const auto sampled = Vixen::SVO::Recipe::DeriveSampledBounds(
        geometryProgram.data(), static_cast<uint32_t>(geometryProgram.size()), parameters, bakeResolution);
    if (sampled.ok && std::isfinite(sampled.radius) && sampled.radius > 0.0f) {
        center = {sampled.center.x, sampled.center.y, sampled.center.z};
        radius = sampled.radius;
    }
}

void EditorDocumentModel::DerivePreviewBounds(std::array<float, 3>& center, float& radius) const {
    Vixen::SVO::RecipeRegistry::RecipeEntry entry;
    DocumentDiagnostic ignored;
    // Preview bounds are geometry bounds. Resolve authored material references to a neutral
    // slot only for this analysis so a document with a typed MaterialRef still gets the same
    // flattened geometry as its no-material state; DeriveBoundsOf removes the resulting
    // MaterialRef/Attach suffix before the extent transfer.
    const MaterialReferenceResolver previewMaterialResolver =
        [](const std::string&, uint32_t& resolved) { resolved = 0u; return true; };
    if (!FlattenToRecipeEntry(entry, CaptureBakeSnapshot(), RecipeReferenceResolver{},
                              previewMaterialResolver, true, ignored)) {
        entry.bytecode.clear();  // falls back to the bake domain
    }
    DeriveBoundsOf(entry, center, radius);
}

bool EditorDocumentModel::PlaceNewPrimitive(EditableDocumentLayer& layer, std::optional<uint32_t> selectedLayer,
                                            DocumentDiagnostic& diagnostic) const {
    diagnostic.Clear();
    std::array<float, 3> documentCenter{};
    float documentRadius = 0.0f;
    DerivePreviewBounds(documentCenter, documentRadius);

    // The primitive's own default bound radius (its catalogue defaults stay as they are); a primitive the
    // bound whitelist does not cover counts as unit size.
    float defaultRadius = 1.0f;
    if (const auto own = Vixen::SVO::Recipe::DeriveConservativeBounds(
            layer.program.data(), static_cast<uint32_t>(layer.program.size()));
        own.ok && std::isfinite(own.radius) && own.radius > 0.0f) {
        defaultRadius = own.radius;
    }
    const float scale = kNewPrimitiveBoundsFraction * documentRadius / defaultRadius;

    LayerTransform placement;
    placement.scale = {scale, scale, scale};
    placement.position = documentCenter;
    if (selectedLayer && *selectedLayer < LayerCount()) {
        LayerTransform selected;
        DocumentDiagnostic ignored;
        GetLayerTransform(*selectedLayer, selected, ignored);
        // The selected layer's bound radius: its unwrapped program's bound times its largest axis scale;
        // a layer the whitelist cannot bound lands on the document radius instead.
        const auto& source = view_.layers[*selectedLayer];
        std::vector<SdfInstruction> program(source.instructions, source.instructions + source.header->instructionCount);
        if (HasTransformWrapper(program)) {
            program.pop_back();
            program.erase(program.begin());
        }
        float selectedRadius = documentRadius;
        if (const auto bounds = Vixen::SVO::Recipe::DeriveConservativeBounds(
                program.data(), static_cast<uint32_t>(program.size()));
            bounds.ok && std::isfinite(bounds.radius) && bounds.radius > 0.0f) {
            selectedRadius = bounds.radius * std::max({selected.scale[0], selected.scale[1], selected.scale[2]});
        }
        for (size_t axis = 0; axis < 3; ++axis) {
            placement.position[axis] = selected.position[axis] + kNewPrimitiveAxis[axis] * selectedRadius;
        }
    }
    if (!ValidateLayerTransform(placement, diagnostic)) return false;
    WrapInTransform(layer.program, placement);
    return true;
}

bool EditorDocumentModel::SetLayerOp(uint32_t index, uint8_t layerOp, DocumentDiagnostic& diagnostic) {
    diagnostic.Clear();
    if (index >= LayerCount()) {
        diagnostic = {DocumentDiagnosticCode::InvalidLayerIndex,
                      "layer index " + std::to_string(index) + " is outside the document"};
        return false;
    }
    if (Vixen::SVO::Recipe::FindSdfLayerOp(layerOp) == nullptr) {
        diagnostic = {DocumentDiagnosticCode::InvalidLayerOp,
                      "layer op " + std::to_string(layerOp) + " is not in the layer-op table"};
        return false;
    }
    if (view_.layers[index].header->op == layerOp) return true;
    auto layers = CopyLayers();
    layers[index].op = layerOp;
    const bool oldV5 = v5FeaturesUsed_;
    if (layerOp == 4u) v5FeaturesUsed_ = true;
    if (Rebuild(std::move(layers), CopyParameters(), enabledMask_, diagnostic)) return true;
    v5FeaturesUsed_ = oldV5;
    return false;
}

bool EditorDocumentModel::GetLayerPrimitive(uint32_t index, SdfOpCode& out,
                                            DocumentDiagnostic& diagnostic) const {
    diagnostic.Clear();
    if (index >= LayerCount()) {
        diagnostic = {DocumentDiagnosticCode::InvalidLayerIndex,
                      "layer index " + std::to_string(index) + " is outside the document"};
        return false;
    }
    const auto& layer = view_.layers[index];
    const std::vector<SdfInstruction> program(layer.instructions,
                                              layer.instructions + layer.header->instructionCount);
    const auto at = FindPrimitiveInstruction(program);
    if (!at) {
        diagnostic = NotEditable(index);
        return false;
    }
    out = static_cast<SdfOpCode>(program[*at].opCode);
    return true;
}

bool EditorDocumentModel::GetLayerPrimitiveFields(uint32_t index, std::vector<PrimitiveFieldInfo>& out,
                                                  DocumentDiagnostic& diagnostic) const {
    out.clear();
    SdfOpCode primitive{};
    if (!GetLayerPrimitive(index, primitive, diagnostic)) return false;
    const auto& layer = view_.layers[index];
    const std::vector<SdfInstruction> program(layer.instructions,
                                              layer.instructions + layer.header->instructionCount);
    const SdfInstruction& instruction = program[*FindPrimitiveInstruction(program)];
    for (const auto* argument : EditableArguments(primitive)) {
        PrimitiveFieldInfo field;
        field.name = argument->name;
        field.type = argument->type;
        field.label = argument->label;
        field.width = argument->width;
        field.hasRange = argument->hasRange != 0u;
        field.minimum = argument->minValue;
        field.maximum = argument->maxValue;
        field.hasDefault = argument->hasDefault != 0u;
        for (uint32_t c = 0; c < argument->width && c < 4u; ++c) field.defaultValue[c] = argument->defaultValue[c];
        for (uint32_t c = 0; c < argument->width && c < 4u; ++c) {
            field.value[c] = instruction.data[argument->offset + c];
        }
        out.push_back(field);
    }
    return true;
}

bool EditorDocumentModel::GetLayerPrimitiveField(uint32_t index, const std::string& argumentName,
                                                 std::array<float, 4>& out,
                                                 DocumentDiagnostic& diagnostic) const {
    std::vector<PrimitiveFieldInfo> fields;
    if (!GetLayerPrimitiveFields(index, fields, diagnostic)) return false;
    for (const auto& field : fields) {
        if (argumentName == field.name) {
            out = field.value;
            return true;
        }
    }
    diagnostic = {DocumentDiagnosticCode::InvalidPrimitiveField,
                  "layer " + std::to_string(index) + " primitive has no editable field '" + argumentName + "'"};
    return false;
}

bool EditorDocumentModel::ValidatePrimitiveField(const PrimitiveFieldInfo& field,
                                                 const std::array<float, 4>& value,
                                                 DocumentDiagnostic& diagnostic) {
    diagnostic.Clear();
    for (uint32_t c = 0; c < field.width && c < 4u; ++c) {
        if (!std::isfinite(value[c])) {
            diagnostic = {DocumentDiagnosticCode::InvalidPrimitiveField,
                          std::string("field '") + field.name + "' must be finite"};
            return false;
        }
        if (field.hasRange && (value[c] < field.minimum || value[c] > field.maximum)) {
            diagnostic = {DocumentDiagnosticCode::InvalidPrimitiveField,
                          std::string("field '") + field.name + "' component " + std::to_string(c) + " = " +
                              std::to_string(value[c]) + " is outside the declared range [" +
                              std::to_string(field.minimum) + ", " + std::to_string(field.maximum) + "]"};
            return false;
        }
    }
    return true;
}

bool EditorDocumentModel::SetLayerPrimitiveField(uint32_t index, const std::string& argumentName,
                                                 const std::array<float, 4>& value,
                                                 DocumentDiagnostic& diagnostic) {
    std::vector<PrimitiveFieldInfo> fields;
    if (!GetLayerPrimitiveFields(index, fields, diagnostic)) return false;
    const PrimitiveFieldInfo* field = nullptr;
    for (const auto& candidate : fields) {
        if (argumentName == candidate.name) field = &candidate;
    }
    if (field == nullptr) {
        diagnostic = {DocumentDiagnosticCode::InvalidPrimitiveField,
                      "layer " + std::to_string(index) + " primitive has no editable field '" + argumentName + "'"};
        return false;
    }
    if (!ValidatePrimitiveField(*field, value, diagnostic)) return false;
    auto layers = CopyLayers();
    auto& program = layers[index].program;
    SdfInstruction& instruction = program[*FindPrimitiveInstruction(program)];
    // Locate the argument's data offset again through the table (PrimitiveFieldInfo carries no offset).
    for (const auto* argument : EditableArguments(static_cast<SdfOpCode>(instruction.opCode))) {
        if (argumentName != argument->name) continue;
        for (uint32_t c = 0; c < argument->width; ++c) instruction.data[argument->offset + c] = value[c];
    }
    return Rebuild(std::move(layers), CopyParameters(), enabledMask_, diagnostic);
}

uint32_t EditorDocumentModel::ValidMaskForLayerCount(uint32_t count) {
    if (count == 0u) return 0u;
    if (count >= kMaximumLayerCount) return 0xFFFFFFFFu;
    return (1u << count) - 1u;
}

bool EditorDocumentModel::Load(const std::string& path, DocumentDiagnostic& diagnostic) {
    diagnostic.Clear();

    std::ifstream file(path, std::ios::binary | std::ios::ate);
    if (!file) {
        diagnostic = {DocumentDiagnosticCode::IoError, "cannot open document: " + path};
        return false;
    }

    const std::streamsize size = file.tellg();
    if (size <= 0) {
        diagnostic = {DocumentDiagnosticCode::EmptyDocument, "empty document: " + path};
        return false;
    }

    std::vector<uint8_t> candidateBytes(static_cast<size_t>(size));
    file.seekg(0);
    if (!file.read(reinterpret_cast<char*>(candidateBytes.data()), size)) {
        diagnostic = {DocumentDiagnosticCode::IoError, "failed reading document: " + path};
        return false;
    }

    Yeroket::Sdf::Generated::VoxelDocumentView candidateView{};
    if (!Yeroket::Sdf::Generated::ReadVoxelDocument(
            candidateBytes.data(), candidateBytes.size(), candidateView)) {
        diagnostic = {DocumentDiagnosticCode::MalformedDocument,
                      "malformed VoxelDocument: " + path};
        return false;
    }
    if (candidateView.header.layerCount > kMaximumLayerCount) {
        diagnostic = {DocumentDiagnosticCode::TooManyLayers,
                      "VoxelDocument has " + std::to_string(candidateView.header.layerCount) +
                          " layers; the editor supports at most " +
                          std::to_string(kMaximumLayerCount)};
        return false;
    }
    if (candidateView.header.formatVersion < kVdc1LayerPortVersion &&
        !IsValidMaterialTriple(candidateView.header.majorMaterialId,
                               candidateView.header.minorMaterialId,
                               candidateView.header.majorWeightPercent)) {
        diagnostic = {DocumentDiagnosticCode::InvalidDocumentMaterial,
                      "VoxelDocument contains an invalid document material triple"};
        return false;
    }
    if (candidateView.referenceCount > kMaximumReferences) {
        diagnostic = {DocumentDiagnosticCode::TooManyReferences,
                      "VoxelDocument contains more than 32 recipe references"};
        return false;
    }
    std::vector<std::string> candidateReferences;
    candidateReferences.reserve(candidateView.referenceCount);
    for (uint32_t i = 0; i < candidateView.referenceCount; ++i) {
        const std::string id = DecodeFixedText(candidateView.references[i].id);
        if (!ValidateReferenceId(id, diagnostic)) return false;
        if (std::find(candidateReferences.begin(), candidateReferences.end(), id) !=
            candidateReferences.end()) {
            diagnostic = {DocumentDiagnosticCode::DuplicateReference,
                          "VoxelDocument contains duplicate recipe reference: " + id};
            return false;
        }
        candidateReferences.push_back(id);
    }
    std::string candidateDefaultMaterial;
    if (candidateView.defaultMaterialReference != 0u) {
        if (candidateView.defaultMaterialReference > candidateReferences.size()) {
            diagnostic = {DocumentDiagnosticCode::InvalidDocumentMaterial,
                          "VoxelDocument default material reference is outside the reference table"};
            return false;
        }
        candidateDefaultMaterial = candidateReferences[candidateView.defaultMaterialReference - 1u];
    }

    std::vector<uint32_t> candidateLayerIds(candidateView.header.layerCount);
    uint32_t candidateNextLayerId = candidateView.header.layerCount + 1u;
    bool candidateV5 = candidateView.header.formatVersion >= kVdc1LayerPortVersion;
    if (candidateV5) {
        if (candidateView.layerIdCount != candidateView.header.layerCount ||
            candidateView.nextLayerId == 0u) {
            diagnostic = {DocumentDiagnosticCode::InvalidLayerId,
                          "v5 layer-id table does not match the layer count"};
            return false;
        }
        std::unordered_set<uint32_t> ids;
        ids.reserve(candidateView.layerIdCount);
        uint32_t maximumId = 0u;
        for (uint32_t i = 0; i < candidateView.layerIdCount; ++i) {
            const uint32_t id = candidateView.layerIds[i];
            if (id == 0u || !ids.insert(id).second) {
                diagnostic = {DocumentDiagnosticCode::InvalidLayerId,
                              "v5 layer-id table contains a zero or duplicate id"};
                return false;
            }
            candidateLayerIds[i] = id;
            maximumId = std::max(maximumId, id);
        }
        if (candidateView.nextLayerId <= maximumId) {
            diagnostic = {DocumentDiagnosticCode::InvalidLayerId,
                          "v5 nextLayerId must be greater than every layer id"};
            return false;
        }
        candidateNextLayerId = candidateView.nextLayerId;
    } else {
        for (uint32_t i = 0; i < candidateView.header.layerCount; ++i)
            candidateLayerIds[i] = i + 1u;
    }

    std::vector<LayerWire> candidateWires;
    candidateWires.reserve(candidateView.wireCount);
    for (uint32_t i = 0; i < candidateView.wireCount; ++i) {
        const auto& row = candidateView.wires[i];
        const std::string input = DecodeFixedText(row.input);
        const std::string output = DecodeFixedText(row.output);
        DocumentDiagnostic portDiagnostic;
        if (!ValidatePortName(input, portDiagnostic) || !ValidatePortName(output, portDiagnostic)) {
            diagnostic = portDiagnostic;
            return false;
        }
        if (row.type > static_cast<uint8_t>(LayerPortKind::Grid)) {
            diagnostic = {DocumentDiagnosticCode::InvalidWire,
                          "v5 wire has an unknown port kind"};
            return false;
        }
        candidateWires.push_back(LayerWire{row.readerLayerId, row.sourceLayerId,
                                           static_cast<LayerPortKind>(row.type), input, output, {}});
    }
    std::vector<LayerBinding> candidateBindings;
    candidateBindings.reserve(candidateView.bindingCount);
    for (uint32_t i = 0; i < candidateView.bindingCount; ++i) {
        const auto& row = candidateView.bindings[i];
        const std::string input = DecodeFixedText(row.input);
        const std::string query = DecodeFixedText(row.query);
        DocumentDiagnostic portDiagnostic;
        if (!ValidatePortName(input, portDiagnostic) || query.empty() || query.size() >= kQueryIdBytes) {
            diagnostic = {DocumentDiagnosticCode::InvalidWire,
                          "v5 binding has an invalid input or query id"};
            return false;
        }
        candidateBindings.push_back(LayerBinding{row.layerId, input, query, {}});
    }
    ForEachComment(candidateView, [&](const VoxelDocComment& comment) {
        if (comment.element == VoxelDocElement::Wire)
            candidateWires[comment.index].comments.push_back(DecodeComment(comment));
        else if (comment.element == VoxelDocElement::Binding)
            candidateBindings[comment.index].comments.push_back(DecodeComment(comment));
    });

    uint32_t candidateMask = 0u;
    for (uint32_t i = 0; i < candidateView.header.layerCount; ++i) {
        if (candidateView.layers[i].header->enabled != 0u) {
            candidateMask |= (1u << i);  // Admission caps i at 31 before any mask shift.
        }
    }

    // candidateView contains pointers into candidateBytes. Swapping the vector transfers the
    // allocation without moving its bytes, so those pointers remain valid after the commit.
    rawBytes_.swap(candidateBytes);
    view_ = candidateView;
    sourcePath_ = path;
    enabledMask_ = candidateMask;
    authoredFormatVersion_ = view_.header.formatVersion;
    nextLayerId_ = candidateNextLayerId;
    v5FeaturesUsed_ = candidateV5;
    layerIds_ = std::move(candidateLayerIds);
    wires_ = std::move(candidateWires);
    bindings_ = std::move(candidateBindings);
    soloLayerId_.reset();
    provideFallbackOps_.clear();
    if (view_.header.formatVersion >= kVdc1LayerPortVersion) {
        // In v5 the header major slot is the generated +1 default-reference encoding, not
        // the legacy material-region triple. Keep the legacy accessors clear for the located
        // v1-v4 compatibility note and expose the typed value through DocumentDefaultMaterial().
        majorMaterialId_ = 0u;
        minorMaterialId_ = 0u;
        majorMaterialPercent_ = 0u;
    } else {
        majorMaterialId_ = view_.header.majorMaterialId;
        minorMaterialId_ = view_.header.minorMaterialId;
        majorMaterialPercent_ = view_.header.majorWeightPercent;
    }
    defaultMaterial_ = std::move(candidateDefaultMaterial);
    references_ = std::move(candidateReferences);
    serializationDirty_ = false;
    RefreshLayerGraphs();
    ++revision_;
    MarkSaved();
    return true;
}

bool EditorDocumentModel::HasUnsavedChanges() const {
    if (comparedRevision_ != revision_) {
        std::vector<uint8_t> bytes;
        DocumentDiagnostic diagnostic;
        unsaved_ = !Serialize(bytes, diagnostic) || bytes != savedBytes_;
        comparedRevision_ = revision_;
    }
    return unsaved_;
}

void EditorDocumentModel::MarkSaved() {
    DocumentDiagnostic diagnostic;
    unsaved_ = !Serialize(savedBytes_, diagnostic);
    comparedRevision_ = revision_;
}

void EditorDocumentModel::MarkUnsaved() {
    savedBytes_.clear();
    unsaved_ = true;
    comparedRevision_ = revision_;
}

const Yeroket::Sdf::Generated::VoxelDocumentView& EditorDocumentModel::View() const {
    return view_;
}

const std::string& EditorDocumentModel::SourcePath() const {
    return sourcePath_;
}

uint32_t EditorDocumentModel::LayerCount() const {
    return view_.header.layerCount;
}

uint32_t EditorDocumentModel::EnabledMask() const {
    return enabledMask_;
}

uint64_t EditorDocumentModel::Revision() const {
    return revision_;
}

uint32_t EditorDocumentModel::FormatVersion() const {
    return view_.header.formatVersion;
}

uint32_t EditorDocumentModel::LayerId(uint32_t index) const {
    return index < layerIds_.size() ? layerIds_[index] : 0u;
}

bool EditorDocumentModel::LayerIndexForId(uint32_t id, uint32_t& index) const {
    const auto found = std::find(layerIds_.begin(), layerIds_.end(), id);
    if (found == layerIds_.end()) return false;
    index = static_cast<uint32_t>(found - layerIds_.begin());
    return true;
}

std::vector<std::string> EditorDocumentModel::LayerWarnings(uint32_t layerId) const {
    std::vector<std::string> warnings;

    const auto layerHasOp = [&](uint32_t index, SdfOpCode op) {
        if (index >= LayerCount()) return false;
        const auto& layer = view_.layers[index];
        const std::span<const SdfInstruction> program(
            layer.instructions, layer.header->instructionCount);
        return std::any_of(program.begin(), program.end(), [op](const auto& instruction) {
            return static_cast<SdfOpCode>(instruction.opCode) == op;
        });
    };

    const auto sampleSurfaceHasNoSurface = [&](uint32_t sampleIndex) {
        const uint32_t sampleId = LayerId(sampleIndex);
        for (const auto& inputWire : wires_) {
            if (inputWire.readerLayerId != sampleId || inputWire.input != "surface") continue;
            uint32_t sourceIndex = 0u;
            if (!LayerIndexForId(inputWire.sourceLayerId, sourceIndex)) return true;
            return (enabledMask_ & (1u << sourceIndex)) == 0u;
        }
        return true;
    };

    uint32_t readerIndex = 0u;
    const bool readerIsInstance = LayerIndexForId(layerId, readerIndex) &&
                                  layerHasOp(readerIndex, SdfOpCode::Instance);
    for (const auto& wire : wires_) {
        if (wire.readerLayerId != layerId) continue;
        uint32_t sourceIndex = 0u;
        if (!LayerIndexForId(wire.sourceLayerId, sourceIndex)) {
            if (wire.input == "surface" && layerHasOp(readerIndex, SdfOpCode::SampleSurface)) {
                warnings.push_back("no surface: input surface reads missing layer " +
                                   std::to_string(wire.sourceLayerId));
            } else {
                warnings.push_back("input " + wire.input + " reads missing layer " +
                                   std::to_string(wire.sourceLayerId) + "; using default");
            }
            continue;
        }
        if ((enabledMask_ & (1u << sourceIndex)) == 0u) {
            if (wire.input == "surface" && layerHasOp(readerIndex, SdfOpCode::SampleSurface)) {
                warnings.push_back("no surface: input surface reads disabled layer " +
                                   LayerName(sourceIndex));
            } else {
                warnings.push_back("input " + wire.input + " reads disabled layer " +
                                   LayerName(sourceIndex) + "; using default");
            }
        }

        if (readerIsInstance && wire.input == "at" &&
            layerHasOp(sourceIndex, SdfOpCode::SampleSurface) &&
            sampleSurfaceHasNoSurface(sourceIndex)) {
            warnings.push_back("rivets adds nothing: source set " + LayerName(sourceIndex) +
                               " has no surface");
        }
    }
    return warnings;
}

LayerSetState EditorDocumentModel::GetLayerSetState(uint32_t index) const {
    LayerSetState state;
    if (index >= LayerCount()) return state;
    const auto& layer = view_.layers[index];
    const std::span<const SdfInstruction> program(layer.instructions, layer.header->instructionCount);
    for (const auto& instruction : program) {
        if (static_cast<SdfOpCode>(instruction.opCode) != SdfOpCode::SampleSurface) continue;
        state.producer = true;
        state.offSpine = layer.header->op == 4u;
        const auto& services = Vixen::SVO::Recipe::ResolveRecipeServiceApis(serviceApis_);
        if (!services.planAvailable || !Vixen::SVO::Recipe::RecipePlanAvailable(services)) {
            state.status = "set points unavailable";
            state.diagnostic = Vixen::SVO::Recipe::RecipeServiceAvailabilityMessage(services);
            return state;
        }
        const auto plan = Vixen::SVO::Recipe::DeriveRecipePlan(
            program, LayerName(index), YK_RECIPE_PLAN_BACKEND_STORED, serviceApis_);
        if (!plan.valid() || plan.sets.empty()) {
            state.diagnostic = plan.diagnostic.empty() ? "set plan unavailable" : plan.diagnostic;
            return state;
        }
        const float rawCount = instruction.data[2];
        const uint32_t authoredCount = std::isfinite(rawCount) && rawCount > 0.0f
            ? static_cast<uint32_t>(rawCount) : 0u;
        state.requested = authoredCount;
        // A zero limit is the generated representation of an unbounded set.  Project it to
        // the authored count so the row remains truthful after an author removes the limit.
        state.limit = plan.sets.front().limit == 0u ? authoredCount : plan.sets.front().limit;
        state.produced = std::min(state.limit, authoredCount);
        state.stale = !planPreviewStats_.valid || planPreviewStats_.revision != revision_;
        for (const auto& warning : LayerWarnings(LayerId(index))) {
            if (warning.rfind("no surface:", 0u) == 0u) {
                state.produced = 0u;
                state.status = "no surface";
                state.diagnostic = warning;
                return state;
            }
        }
        const bool limited = state.produced < state.requested;
        state.status = limited
            ? std::to_string(state.produced) + " of " + std::to_string(state.requested) + " points (limit)"
            : std::to_string(state.produced) + " points";
        if (planPreviewStats_.valid && planPreviewStats_.setLayerId == LayerId(index)) {
            state.capacityClass = planPreviewStats_.capacityClass;
            state.producerEvaluations = planPreviewStats_.producerEvaluations;
            state.recomputeMs = planPreviewStats_.recomputeMs;
        }
        for (const auto& diagnostic : plan.diagnostics) {
            if (diagnostic.severity == YK_RECIPE_PLAN_WARNING ||
                diagnostic.severity == YK_RECIPE_PLAN_ERROR) {
                state.diagnostic = diagnostic.message;
                break;
            }
        }
        return state;
    }
    return state;
}

uint32_t EditorDocumentModel::ParameterCount() const {
    return view_.header.formatVersion >= 2u ? view_.header.parameterCount : 0u;
}

std::string EditorDocumentModel::ParameterName(uint32_t index) const {
    if (index >= ParameterCount()) return {};
    return DecodeFixedText(view_.parameters[index].nameBytes);
}

std::string EditorDocumentModel::ParameterUnit(uint32_t index) const {
    if (index >= ParameterCount()) return {};
    return DecodeFixedText(view_.parameters[index].unitBytes);
}

uint32_t EditorDocumentModel::ParameterSlot(uint32_t index) const {
    return index < ParameterCount() ? view_.parameters[index].slot : 0u;
}

float EditorDocumentModel::ParameterValue(uint32_t index) const {
    return index < ParameterCount() ? view_.parameters[index].value : 0.0f;
}

float EditorDocumentModel::ParameterDefault(uint32_t index) const {
    return index < ParameterCount() ? view_.parameters[index].defaultValue : 0.0f;
}

float EditorDocumentModel::ParameterMin(uint32_t index) const {
    return index < ParameterCount() ? view_.parameters[index].minValue : 0.0f;
}

float EditorDocumentModel::ParameterMax(uint32_t index) const {
    return index < ParameterCount() ? view_.parameters[index].maxValue : 0.0f;
}

std::array<float, 6> EditorDocumentModel::EffectiveParameterValues() const {
    std::array<float, 6> values{};
    for (uint32_t i = 0; i < ParameterCount(); ++i) {
        const auto& parameter = view_.parameters[i];
        if (parameter.slot < values.size()) values[parameter.slot] = parameter.value;
    }
    return values;
}

DocumentBakeSnapshot EditorDocumentModel::CaptureBakeSnapshot() const {
    return DocumentBakeSnapshot{revision_, EffectiveParameterValues()};
}

bool EditorDocumentModel::SetDocumentMaterials(uint32_t major, uint32_t minor,
                                               uint32_t majorPercent,
                                               DocumentDiagnostic& diagnostic) {
    diagnostic.Clear();
    if (!IsValidMaterialTriple(major, minor, majorPercent)) {
        diagnostic = {DocumentDiagnosticCode::InvalidDocumentMaterial,
                      "document materials require two nonzero ids and a major percent from 1 to 99"};
        return false;
    }
    if (major == majorMaterialId_ && minor == minorMaterialId_ && majorPercent == majorMaterialPercent_) {
        return true;
    }
    const uint32_t oldMajor = majorMaterialId_;
    const uint32_t oldMinor = minorMaterialId_;
    const uint32_t oldPercent = majorMaterialPercent_;
    majorMaterialId_ = major;
    minorMaterialId_ = minor;
    majorMaterialPercent_ = majorPercent;
    if (Rebuild(CopyLayers(), CopyParameters(), enabledMask_, diagnostic)) return true;
    majorMaterialId_ = oldMajor;
    minorMaterialId_ = oldMinor;
    majorMaterialPercent_ = oldPercent;
    return false;
}

bool EditorDocumentModel::SetDocumentDefaultMaterial(const std::string& material,
                                                     DocumentDiagnostic& diagnostic) {
    diagnostic.Clear();
    if (!material.empty() && !ValidateReferenceId(material, diagnostic)) return false;
    if (material == defaultMaterial_) return true;

    const auto savedReferences = references_;
    const std::string savedDefault = defaultMaterial_;
    const bool savedV5 = v5FeaturesUsed_;
    if (!material.empty() && std::find(references_.begin(), references_.end(), material) == references_.end()) {
        if (references_.size() >= kMaximumReferences) {
            diagnostic = {DocumentDiagnosticCode::TooManyReferences,
                          "a document supports at most 32 recipe and material references"};
            return false;
        }
        references_.push_back(material);
    }
    defaultMaterial_ = material;
    v5FeaturesUsed_ = true;
    if (Rebuild(CopyLayers(), CopyParameters(), enabledMask_, diagnostic)) return true;
    references_ = savedReferences;
    defaultMaterial_ = savedDefault;
    v5FeaturesUsed_ = savedV5;
    return false;
}

bool EditorDocumentModel::ValidateReferenceId(const std::string& id,
                                              DocumentDiagnostic& diagnostic) {
    diagnostic.Clear();
    const size_t colon = id.find(':');
    if (colon == std::string::npos || colon == 0u || colon + 1u >= id.size() ||
        id.find(':', colon + 1u) != std::string::npos || id.size() >= kReferenceIdBytes ||
        id.find('\0') != std::string::npos) {
        diagnostic = {DocumentDiagnosticCode::InvalidReferenceId,
                      "reference id must be <pack>:<recipe> with one colon and at most 63 bytes"};
        return false;
    }
    for (const unsigned char byte : id) {
        if (byte < 0x20u || byte == 0x7Fu) {
            diagnostic = {DocumentDiagnosticCode::InvalidReferenceId,
                          "reference id contains a control character"};
            return false;
        }
    }
    return true;
}

bool EditorDocumentModel::AddReference(const std::string& id, DocumentDiagnostic& diagnostic) {
    if (!ValidateReferenceId(id, diagnostic)) return false;
    if (references_.size() >= kMaximumReferences) {
        diagnostic = {DocumentDiagnosticCode::TooManyReferences,
                      "a document supports at most 32 recipe references"};
        return false;
    }
    if (std::find(references_.begin(), references_.end(), id) != references_.end()) {
        diagnostic = {DocumentDiagnosticCode::DuplicateReference,
                      "recipe reference already exists: " + id};
        return false;
    }
    references_.push_back(id);
    if (Rebuild(CopyLayers(), CopyParameters(), enabledMask_, diagnostic)) return true;
    references_.pop_back();
    return false;
}

bool EditorDocumentModel::RemoveReference(const std::string& id, DocumentDiagnostic& diagnostic) {
    diagnostic.Clear();
    const auto found = std::find(references_.begin(), references_.end(), id);
    if (found == references_.end()) {
        diagnostic = {DocumentDiagnosticCode::ReferenceNotFound,
                      "recipe reference does not exist: " + id};
        return false;
    }
    const uint32_t referenceIndex = static_cast<uint32_t>(found - references_.begin());
    for (uint32_t layerIndex = 0; layerIndex < LayerCount(); ++layerIndex) {
        const auto& layer = view_.layers[layerIndex];
        for (uint32_t instructionIndex = 0; instructionIndex < layer.header->instructionCount;
             ++instructionIndex) {
            const auto& instruction = layer.instructions[instructionIndex];
            if (instruction.opCode != static_cast<uint8_t>(SdfOpCode::InvokeRecipe) &&
                instruction.opCode != static_cast<uint8_t>(SdfOpCode::MaterialRef)) continue;
            const float rawIndex = instruction.data[0];
            if (std::isfinite(rawIndex) && rawIndex >= 0.0f &&
                rawIndex < static_cast<float>(std::numeric_limits<uint32_t>::max()) &&
                std::floor(rawIndex) == rawIndex &&
                static_cast<uint32_t>(rawIndex) == referenceIndex) {
                diagnostic = {DocumentDiagnosticCode::ReferenceInUse,
                              "cannot remove reference used by layer " +
                                  std::to_string(layerIndex)};
                return false;
            }
        }
    }
    const std::string saved = *found;
    references_.erase(found);
    if (Rebuild(CopyLayers(), CopyParameters(), enabledMask_, diagnostic)) return true;
    references_.insert(references_.begin() + referenceIndex, saved);
    return false;
}

bool EditorDocumentModel::IsMaterialReference(const std::string& id) const {
    // The v5 document default shares the reference table with layer MaterialRef nodes,
    // but has no layer instruction to mark it. Keep pack-recursive registration from
    // mistaking a persisted default material for a recipe dependency after reopen.
    if (!defaultMaterial_.empty() && defaultMaterial_ == id) return true;
    const auto found = std::find(references_.begin(), references_.end(), id);
    if (found == references_.end()) return false;
    const uint32_t referenceIndex = static_cast<uint32_t>(found - references_.begin());
    for (uint32_t layerIndex = 0; layerIndex < LayerCount(); ++layerIndex) {
        const auto& layer = view_.layers[layerIndex];
        for (uint32_t instructionIndex = 0; instructionIndex < layer.header->instructionCount;
             ++instructionIndex) {
            const auto& instruction = layer.instructions[instructionIndex];
            if (instruction.opCode != static_cast<uint8_t>(SdfOpCode::MaterialRef)) continue;
            uint32_t index = 0u;
            if (ReadReferenceIndex(instruction, index) && index == referenceIndex) return true;
        }
    }
    return false;
}

bool EditorDocumentModel::MakeRecipeReferenceLayer(const std::string& id, const std::string& name,
                                                   EditableDocumentLayer& out,
                                                   DocumentDiagnostic& diagnostic) const {
    diagnostic.Clear();
    const auto found = std::find(references_.begin(), references_.end(), id);
    if (found == references_.end()) {
        diagnostic = {DocumentDiagnosticCode::ReferenceNotFound,
                      "recipe reference does not exist: " + id};
        return false;
    }
    if (!ValidateLayerName(name, diagnostic)) return false;
    const size_t index = static_cast<size_t>(found - references_.begin());
    SdfInstruction instruction{};
    instruction.opCode = static_cast<uint8_t>(SdfOpCode::InvokeRecipe);
    instruction.data[0] = static_cast<float>(index);
    out = EditableDocumentLayer{};
    out.name = name;
    out.program.push_back(instruction);
    return true;
}

bool EditorDocumentModel::IsRecipeReferenceLayer(uint32_t index, std::string* id,
                                                 DocumentDiagnostic& diagnostic) const {
    diagnostic.Clear();
    if (index >= LayerCount()) {
        diagnostic = {DocumentDiagnosticCode::InvalidLayerIndex,
                      "layer index " + std::to_string(index) + " is outside the document"};
        return false;
    }
    const auto& layer = view_.layers[index];
    std::vector<SdfInstruction> program(layer.instructions,
                                         layer.instructions + layer.header->instructionCount);
    uint32_t tableIndex = 0u;
    if (!IsRecipeInstruction(program, tableIndex) || tableIndex >= references_.size()) {
        diagnostic = {DocumentDiagnosticCode::InvalidReferenceLayer,
                      "layer " + std::to_string(index) + " is not a valid recipe reference layer"};
        return false;
    }
    if (id != nullptr) *id = references_[tableIndex];
    return true;
}

bool EditorDocumentModel::GetLayerMaterial(uint32_t layerId, std::string& out,
                                           DocumentDiagnostic& diagnostic) const {
    diagnostic.Clear();
    uint32_t index = 0u;
    if (!LayerIndexForId(layerId, index)) {
        diagnostic = {DocumentDiagnosticCode::InvalidLayerId,
                      "layer id " + std::to_string(layerId) + " does not exist"};
        return false;
    }
    const auto& source = view_.layers[index];
    const std::vector<SdfInstruction> program(source.instructions,
                                              source.instructions + source.header->instructionCount);
    size_t suffixIndex = 0u;
    uint32_t tableIndex = 0u;
    if (!MaterialSuffix(program, suffixIndex, tableIndex)) {
        out.clear();
        return true;
    }
    if (tableIndex >= references_.size()) {
        diagnostic = {DocumentDiagnosticCode::InvalidDocumentMaterial,
                      "layer " + std::to_string(layerId) + " has an invalid material reference"};
        return false;
    }
    out = references_[tableIndex];
    return true;
}

bool EditorDocumentModel::HasLayerMaterials() const {
    for (uint32_t layerIndex = 0; layerIndex < LayerCount(); ++layerIndex) {
        const auto& layer = view_.layers[layerIndex];
        for (uint32_t instructionIndex = 0; instructionIndex < layer.header->instructionCount;
             ++instructionIndex) {
            if (layer.instructions[instructionIndex].opCode == static_cast<uint8_t>(SdfOpCode::MaterialRef)) {
                return true;
            }
        }
    }
    return false;
}

bool EditorDocumentModel::SetLayerMaterial(uint32_t layerId, const std::string& material,
                                           DocumentDiagnostic& diagnostic) {
    diagnostic.Clear();
    if (!ValidateReferenceId(material, diagnostic)) return false;
    uint32_t index = 0u;
    if (!LayerIndexForId(layerId, index)) {
        diagnostic = {DocumentDiagnosticCode::InvalidLayerId,
                      "layer id " + std::to_string(layerId) + " does not exist"};
        return false;
    }

    std::string current;
    if (!GetLayerMaterial(layerId, current, diagnostic)) return false;
    if (current == material) return true;

    const auto savedReferences = references_;
    auto layers = CopyLayers();
    auto& program = layers[index].program;
    size_t suffixIndex = 0u;
    uint32_t ignoredIndex = 0u;
    if (MaterialSuffix(program, suffixIndex, ignoredIndex)) {
        program.erase(program.begin() + static_cast<std::ptrdiff_t>(suffixIndex), program.end());
    }
    PruneTrailingUnusedReferences(layers, references_, defaultMaterial_);

    auto found = std::find(references_.begin(), references_.end(), material);
    uint32_t referenceIndex = 0u;
    if (found == references_.end()) {
        if (references_.size() >= kMaximumReferences) {
            diagnostic = {DocumentDiagnosticCode::TooManyReferences,
                          "a document supports at most 32 recipe and material references"};
            return false;
        }
        references_.push_back(material);
        referenceIndex = static_cast<uint32_t>(references_.size() - 1u);
    } else {
        referenceIndex = static_cast<uint32_t>(found - references_.begin());
    }

    SdfInstruction materialRef{};
    materialRef.opCode = static_cast<uint8_t>(SdfOpCode::MaterialRef);
    materialRef.data[0] = static_cast<float>(referenceIndex);
    SdfInstruction attach{};
    attach.opCode = static_cast<uint8_t>(SdfOpCode::Attach);
    program.push_back(materialRef);
    program.push_back(attach);
    if (Rebuild(std::move(layers), CopyParameters(), enabledMask_, diagnostic)) return true;
    references_ = savedReferences;
    return false;
}

bool EditorDocumentModel::ClearLayerMaterial(uint32_t layerId,
                                             DocumentDiagnostic& diagnostic) {
    diagnostic.Clear();
    uint32_t index = 0u;
    if (!LayerIndexForId(layerId, index)) {
        diagnostic = {DocumentDiagnosticCode::InvalidLayerId,
                      "layer id " + std::to_string(layerId) + " does not exist"};
        return false;
    }
    auto layers = CopyLayers();
    auto& program = layers[index].program;
    size_t suffixIndex = 0u;
    uint32_t ignoredIndex = 0u;
    if (!MaterialSuffix(program, suffixIndex, ignoredIndex)) return true;
    program.erase(program.begin() + static_cast<std::ptrdiff_t>(suffixIndex), program.end());
    const auto savedReferences = references_;
    PruneTrailingUnusedReferences(layers, references_, defaultMaterial_);
    if (Rebuild(std::move(layers), CopyParameters(), enabledMask_, diagnostic)) return true;
    references_ = savedReferences;
    return false;
}

bool EditorDocumentModel::SetLayerEnabled(uint32_t index, bool enabled,
                                          DocumentDiagnostic& diagnostic) {
    diagnostic.Clear();
    if (index >= LayerCount()) {
        diagnostic = {DocumentDiagnosticCode::InvalidLayerIndex,
                      "layer index " + std::to_string(index) + " is outside the document"};
        return false;
    }

    const uint32_t bit = 1u << index;  // LayerCount is bounded to 32 at admission.
    const bool wasEnabled = (enabledMask_ & bit) != 0u;
    if (enabled) {
        enabledMask_ |= bit;
    } else {
        enabledMask_ &= ~bit;
    }
    if (wasEnabled != enabled) {
        serializationDirty_ = true;
        ++revision_;
    }
    return true;
}

bool EditorDocumentModel::SetEnabledMask(uint32_t mask, DocumentDiagnostic& diagnostic) {
    diagnostic.Clear();
    if ((mask & ~ValidMaskForLayerCount(LayerCount())) != 0u) {
        diagnostic = {DocumentDiagnosticCode::InvalidLayerMask,
                      "enabled-layer mask contains bits outside the document layer range"};
        return false;
    }
    if (enabledMask_ != mask) {
        enabledMask_ = mask;
        serializationDirty_ = true;
        ++revision_;
    }
    return true;
}

std::vector<EditableDocumentLayer> EditorDocumentModel::CopyLayers() const {
    std::vector<EditableDocumentLayer> layers;
    layers.reserve(LayerCount());
    for (uint32_t i = 0; i < LayerCount(); ++i) {
        const auto& source = view_.layers[i];
        EditableDocumentLayer layer;
        layer.id = LayerId(i);
        layer.type = source.header->type;
        layer.op = source.header->op;
        layer.enabled = ((enabledMask_ >> i) & 1u) != 0u;
        layer.blendRadius = source.header->blendRadius;
        layer.name = DecodeFixedText(source.header->nameBytes);
        layer.program.assign(source.instructions,
                             source.instructions + source.header->instructionCount);
        layers.push_back(std::move(layer));
    }
    ForEachComment(view_, [&](const VoxelDocComment& comment) {
        if (comment.element == VoxelDocElement::Layer) {
            layers[comment.index].comments.push_back(DecodeComment(comment));
        } else if (comment.element == VoxelDocElement::Instruction) {
            auto& layer = layers[comment.index];
            layer.instructionComments.resize(layer.program.size());
            layer.instructionComments[comment.instruction].push_back(DecodeComment(comment));
        }
    });
    return layers;
}

bool EditorDocumentModel::AppendEditSection(const std::vector<EditableDocumentLayer>& layers,
                                            const std::vector<DocumentParameter>& inputs,
                                            std::vector<uint8_t>& document,
                                            DocumentDiagnostic& diagnostic) const {
    if (view_.edit.sourceHash == nullptr) return true;
    std::vector<VoxelDocComment> rows;
    const auto add = [&](const DocumentComments& comments, VoxelDocElement element, size_t index,
                         size_t instruction = 0u) {
        for (const auto& comment : comments)
            rows.push_back({element, comment.place, static_cast<uint32_t>(index),
                            static_cast<uint32_t>(instruction),
                            comment.field.data(), static_cast<uint32_t>(comment.field.size()),
                            comment.text.data(), static_cast<uint32_t>(comment.text.size())});
    };
    // No edit adds or removes channels, so their comments keep their address.
    ForEachComment(view_, [&](const VoxelDocComment& comment) {
        if (comment.element == VoxelDocElement::Document || comment.element == VoxelDocElement::Channel)
            rows.push_back(comment);
    });
    for (size_t p = 0; p < inputs.size(); ++p) add(inputs[p].comments, VoxelDocElement::Parameter, p);
    for (size_t l = 0; l < layers.size(); ++l) {
        add(layers[l].comments, VoxelDocElement::Layer, l);
        for (size_t i = 0; i < layers[l].instructionComments.size(); ++i)
            add(layers[l].instructionComments[i], VoxelDocElement::Instruction, l, i);
    }
    for (size_t w = 0; w < wires_.size(); ++w) add(wires_[w].comments, VoxelDocElement::Wire, w);
    for (size_t b = 0; b < bindings_.size(); ++b) add(bindings_[b].comments, VoxelDocElement::Binding, b);

    VoxelDocumentView written{};
    std::vector<uint8_t> section;
    size_t required = 0;
    const auto write = [&] {
        return Yeroket::Sdf::Generated::WriteVoxelDocEditSection(
            written, view_.edit.sourceHash, rows.data(), static_cast<uint32_t>(rows.size()),
            section.data(), section.size(), required);
    };
    if (!Yeroket::Sdf::Generated::ReadVoxelDocument(document.data(), document.size(), written)) {
        diagnostic = {DocumentDiagnosticCode::MalformedDocument,
                      "edited document did not pass generated VoxelDocument validation"};
        return false;
    }
    write();
    section.resize(required);
    if (required == 0u || !write()) {
        diagnostic = {DocumentDiagnosticCode::WriteError, "a comment does not fit the edited document"};
        return false;
    }
    document.insert(document.end(), section.begin(), section.end());
    return true;
}

std::vector<DocumentParameter> EditorDocumentModel::CopyParameters() const {
    std::vector<DocumentParameter> inputs(ParameterCount());
    for (size_t i = 0; i < inputs.size(); ++i) inputs[i].header = view_.parameters[i];
    ForEachComment(view_, [&](const VoxelDocComment& comment) {
        if (comment.element == VoxelDocElement::Parameter)
            inputs[comment.index].comments.push_back(DecodeComment(comment));
    });
    return inputs;
}

std::vector<Yeroket::Sdf::Generated::VoxelDocReference>
EditorDocumentModel::CopyReferences() const {
    std::vector<Yeroket::Sdf::Generated::VoxelDocReference> references(references_.size());
    for (size_t i = 0; i < references_.size(); ++i) {
        EncodeFixedText(references_[i], references[i].id);
    }
    return references;
}

std::vector<Yeroket::Sdf::Generated::VoxelDocBinding>
EditorDocumentModel::CopyBindings() const {
    std::vector<Yeroket::Sdf::Generated::VoxelDocBinding> rows(bindings_.size());
    for (size_t i = 0; i < bindings_.size(); ++i) {
        rows[i].layerId = bindings_[i].layerId;
        EncodeFixedText(bindings_[i].input, rows[i].input);
        EncodeFixedText(bindings_[i].query, rows[i].query);
    }
    return rows;
}

LayerPortKind EditorDocumentModel::InferPortKind(std::string_view name) {
    std::string lower;
    lower.reserve(name.size());
    for (const unsigned char c : name) lower.push_back(static_cast<char>(std::tolower(c)));
    if (lower.find("field") != std::string::npos || lower == "sdf" || lower == "distance" ||
        lower == "surface" || lower == "element") return LayerPortKind::Field;
    if (lower.find("set") != std::string::npos || lower == "points" || lower == "at")
        return LayerPortKind::Set;
    if (lower.find("channel") != std::string::npos || lower == "material" || lower == "color")
        return LayerPortKind::Channel;
    if (lower.find("vector") != std::string::npos || lower == "normal" || lower == "position")
        return LayerPortKind::Vector;
    if (lower.find("grid") != std::string::npos) return LayerPortKind::Grid;
    if (lower == "radius" || lower == "count" || lower == "seed" || lower == "size" ||
        lower == "value" || lower == "scalar" || lower == "parameter") return LayerPortKind::Scalar;
    return LayerPortKind::Unknown;
}

bool EditorDocumentModel::ValidatePortName(std::string_view name, DocumentDiagnostic& diagnostic) {
    diagnostic.Clear();
    if (name.empty() || name.size() >= kPortNameBytes || name.find('\0') != std::string_view::npos) {
        diagnostic = {DocumentDiagnosticCode::InvalidWire,
                      "port names must be 1..31 bytes and contain no NUL"};
        return false;
    }
    for (const unsigned char byte : name) {
        if (byte < 0x20u || byte == 0x7Fu) {
            diagnostic = {DocumentDiagnosticCode::InvalidWire,
                          "port names may not contain control characters"};
            return false;
        }
    }
    return true;
}

bool EditorDocumentModel::ValidateWireSet(const std::vector<LayerWire>& wires,
                                          const std::vector<EditableDocumentLayer>& layers,
                                          DocumentDiagnostic& diagnostic) const {
    diagnostic.Clear();
    if (wires.size() > kMaximumWires) {
        diagnostic = {DocumentDiagnosticCode::WireCapacityExceeded,
                      "a document supports at most 64 layer wires"};
        return false;
    }
    std::unordered_set<uint32_t> ids;
    ids.reserve(layers.size());
    std::unordered_map<uint32_t, uint32_t> positions;
    positions.reserve(layers.size());
    for (uint32_t i = 0; i < layers.size(); ++i) {
        if (layers[i].id == 0u || !ids.insert(layers[i].id).second) {
            diagnostic = {DocumentDiagnosticCode::InvalidLayerId,
                          "layer ids must be nonzero and unique"};
            return false;
        }
        positions.emplace(layers[i].id, i);
    }
    std::unordered_set<std::string> keys;
    keys.reserve(wires.size());
    for (const auto& wire : wires) {
        DocumentDiagnostic nameDiagnostic;
        if (!ValidatePortName(wire.input, nameDiagnostic) ||
            !ValidatePortName(wire.output, nameDiagnostic)) {
            diagnostic = nameDiagnostic;
            return false;
        }
        const auto reader = positions.find(wire.readerLayerId);
        const auto source = positions.find(wire.sourceLayerId);
        if (reader == positions.end() || source == positions.end()) {
            // A file may contain a dangling wire. It remains detached and is surfaced by the
            // located warning, but a newly authored wire must always name admitted layers.
            if (v5FeaturesUsed_) continue;
            diagnostic = {DocumentDiagnosticCode::InvalidWire,
                          "wire names a layer that is not in the document"};
            return false;
        }
        if (reader->second <= source->second) {
            diagnostic = {DocumentDiagnosticCode::LayerDependencyOrder,
                          "wire " + wire.input + " reads " + wire.output +
                              " from a layer below it; reorder would move the source above the reader"};
            return false;
        }
        if (wire.type > LayerPortKind::Grid) {
            diagnostic = {DocumentDiagnosticCode::InvalidWire, "wire has an unknown port kind"};
            return false;
        }
        const LayerPortKind expected = InferPortKind(wire.input);
        const LayerPortKind actual = InferPortKind(wire.output);
        if (expected != LayerPortKind::Unknown && actual != LayerPortKind::Unknown && expected != actual) {
            diagnostic = {DocumentDiagnosticCode::WireTypeMismatch,
                          "wire " + wire.input + " expects " + std::to_string(static_cast<int>(expected)) +
                              " but " + wire.output + " provides " +
                              std::to_string(static_cast<int>(actual))};
            return false;
        }
        const std::string key = std::to_string(wire.readerLayerId) + "\n" + wire.input;
        if (!keys.insert(key).second) {
            diagnostic = {DocumentDiagnosticCode::WireAlreadyExists,
                          "layer input already has a wire: " + wire.input};
            return false;
        }
    }
    return true;
}

bool EditorDocumentModel::BuildEvaluationMask(std::vector<uint8_t>& mask,
                                              DocumentDiagnostic& diagnostic) const {
    diagnostic.Clear();
    mask.assign(LayerCount(), 0u);
    if (!soloLayerId_) {
        for (uint32_t i = 0; i < LayerCount(); ++i)
            mask[i] = static_cast<uint8_t>((enabledMask_ >> i) & 1u);
        return true;
    }
    uint32_t soloIndex = 0u;
    if (!LayerIndexForId(*soloLayerId_, soloIndex)) {
        diagnostic = {DocumentDiagnosticCode::InvalidLayerId, "solo layer no longer exists"};
        return false;
    }
    std::vector<uint32_t> pending{soloIndex};
    while (!pending.empty()) {
        const uint32_t index = pending.back();
        pending.pop_back();
        if (mask[index] != 0u) continue;
        mask[index] = 1u;
        const uint32_t id = LayerId(index);
        for (const auto& wire : wires_) {
            if (wire.readerLayerId != id) continue;
            uint32_t source = 0u;
            if (LayerIndexForId(wire.sourceLayerId, source) &&
                (enabledMask_ & (1u << source)) != 0u) pending.push_back(source);
        }
    }
    return true;
}

bool EditorDocumentModel::Rebuild(
    std::vector<EditableDocumentLayer> layers,
    std::vector<DocumentParameter> inputs,
    uint32_t enabledMask, DocumentDiagnostic& diagnostic) {
    using namespace Yeroket::Sdf::Generated;
    diagnostic.Clear();
    if (layers.size() > kMaximumLayerCount) {
        diagnostic = {DocumentDiagnosticCode::TooManyLayers,
                      "the editor supports at most " + std::to_string(kMaximumLayerCount) +
                          " document layers"};
        return false;
    }
    if ((enabledMask & ~ValidMaskForLayerCount(static_cast<uint32_t>(layers.size()))) != 0u) {
        diagnostic = {DocumentDiagnosticCode::InvalidLayerMask,
                      "enabled-layer mask contains bits outside the document layer range"};
        return false;
    }

    std::unordered_set<uint32_t> usedIds;
    usedIds.reserve(layers.size());
    uint32_t candidateNextLayerId = nextLayerId_ == 0u ? 1u : nextLayerId_;
    for (auto& layer : layers) {
        if (layer.id == 0u) {
            while (candidateNextLayerId == 0u || usedIds.contains(candidateNextLayerId)) ++candidateNextLayerId;
            layer.id = candidateNextLayerId++;
        }
        if (!usedIds.insert(layer.id).second) {
            diagnostic = {DocumentDiagnosticCode::InvalidLayerId,
                          "layer ids must be nonzero and unique"};
            return false;
        }
        candidateNextLayerId = std::max(candidateNextLayerId, layer.id + 1u);
    }
    for (auto& layer : layers) {
        if (layer.instructionComments.empty() || layer.instructionComments.size() == layer.program.size()) continue;
        uint32_t accepted = 0u;
        if (!LayerIndexForId(layer.id, accepted)) { layer.instructionComments.clear(); continue; }
        const auto& before = view_.layers[accepted];
        layer.instructionComments = CarryComments({before.instructions, before.header->instructionCount},
                                                  std::move(layer.instructionComments), layer.program);
    }
    const bool hasV5 = v5FeaturesUsed_ || !wires_.empty() || !bindings_.empty() ||
                       std::any_of(layers.begin(), layers.end(), [](const EditableDocumentLayer& layer) {
                           return layer.op == 4u;
                       });
    if (hasV5 && layers.size() > kMaximumLayerCount) {
        diagnostic = {DocumentDiagnosticCode::TooManyLayers,
                      "v5 documents support at most 32 layers"};
        return false;
    }
    if (!ValidateWireSet(wires_, layers, diagnostic)) return false;

    std::vector<VoxelDocLayerHeader> headers(layers.size());
    std::vector<VoxelDocLayerWrite> writes(layers.size());
    for (size_t i = 0; i < layers.size(); ++i) {
        const auto& source = layers[i];
        if (source.type != 0u || Vixen::SVO::Recipe::FindSdfLayerOp(source.op) == nullptr ||
            !std::isfinite(source.blendRadius)) {
            diagnostic = {DocumentDiagnosticCode::InvalidProgramField,
                          "layer type, operation, or blend radius is invalid"};
            return false;
        }
        auto& header = headers[i];
        header.type = source.type;
        header.op = source.op;
        header.enabled = static_cast<uint8_t>((enabledMask >> i) & 1u);
        header.blendRadius = source.blendRadius;
        header.instructionCount = static_cast<uint32_t>(source.program.size());
        EncodeFixedText(source.name, header.nameBytes);
        writes[i].header = header;
        writes[i].instructions = source.program.data();
    }

    std::vector<VoxelDocParameterHeader> parameters(inputs.size());
    std::transform(inputs.begin(), inputs.end(), parameters.begin(),
                   [](const DocumentParameter& input) { return input.header; });
    const auto referenceRows = CopyReferences();
    const auto defaultReference = std::find(references_.begin(), references_.end(), defaultMaterial_);
    const uint32_t defaultMaterialReference = defaultMaterial_.empty()
        ? 0u
        : (defaultReference == references_.end()
               ? 0u
               : static_cast<uint32_t>(defaultReference - references_.begin()) + 1u);
    std::vector<uint32_t> idsForWrite;
    idsForWrite.reserve(layers.size());
    for (const auto& layer : layers) idsForWrite.push_back(layer.id);
    std::vector<VoxelDocWire> wireRows(wires_.size());
    for (size_t i = 0; i < wires_.size(); ++i) {
        wireRows[i].readerLayerId = wires_[i].readerLayerId;
        wireRows[i].sourceLayerId = wires_[i].sourceLayerId;
        wireRows[i].type = static_cast<uint8_t>(wires_[i].type);
        EncodeFixedText(wires_[i].input, wireRows[i].input);
        EncodeFixedText(wires_[i].output, wireRows[i].output);
    }
    const auto bindingRows = CopyBindings();
    size_t required = 0;
    if (hasV5) {
        WriteVoxelDocumentV5(view_.channels, view_.header.channelCount,
                             parameters.data(), static_cast<uint32_t>(parameters.size()),
                             writes.data(), static_cast<uint32_t>(writes.size()),
                             referenceRows.data(), static_cast<uint32_t>(referenceRows.size()),
                             candidateNextLayerId, idsForWrite.data(), static_cast<uint32_t>(idsForWrite.size()),
                             wireRows.data(), static_cast<uint32_t>(wireRows.size()),
                             bindingRows.data(), static_cast<uint32_t>(bindingRows.size()),
                             defaultMaterialReference, 0u, 0u,
                             nullptr, 0, required, authoredFormatVersion_);
    } else {
        WriteVoxelDocument(view_.channels, view_.header.channelCount,
                           parameters.data(), static_cast<uint32_t>(parameters.size()),
                           writes.data(), static_cast<uint32_t>(writes.size()),
                           referenceRows.data(), static_cast<uint32_t>(referenceRows.size()),
                           majorMaterialId_, minorMaterialId_, majorMaterialPercent_,
                           nullptr, 0, required, authoredFormatVersion_);
    }
    std::vector<uint8_t> candidateBytes(required);
    size_t written = 0;
    const bool wrote = hasV5
        ? WriteVoxelDocumentV5(view_.channels, view_.header.channelCount,
                               parameters.data(), static_cast<uint32_t>(parameters.size()),
                               writes.data(), static_cast<uint32_t>(writes.size()),
                               referenceRows.data(), static_cast<uint32_t>(referenceRows.size()),
                               candidateNextLayerId, idsForWrite.data(), static_cast<uint32_t>(idsForWrite.size()),
                               wireRows.data(), static_cast<uint32_t>(wireRows.size()),
                               bindingRows.data(), static_cast<uint32_t>(bindingRows.size()),
                               defaultMaterialReference, 0u, 0u,
                               candidateBytes.data(), candidateBytes.size(), written, authoredFormatVersion_)
        : WriteVoxelDocument(view_.channels, view_.header.channelCount,
                             parameters.data(), static_cast<uint32_t>(parameters.size()),
                             writes.data(), static_cast<uint32_t>(writes.size()),
                             referenceRows.data(), static_cast<uint32_t>(referenceRows.size()),
                             majorMaterialId_, minorMaterialId_, majorMaterialPercent_,
                             candidateBytes.data(), candidateBytes.size(), written, authoredFormatVersion_);
    if (!wrote) {
        diagnostic = {DocumentDiagnosticCode::WriteError,
                      hasV5 ? "WriteVoxelDocumentV5 failed to rebuild the candidate document"
                            : "WriteVoxelDocument failed to rebuild the candidate document"};
        return false;
    }
    candidateBytes.resize(written);
    if (!AppendEditSection(layers, inputs, candidateBytes, diagnostic)) return false;

    VoxelDocumentView candidateView{};
    if (!ReadVoxelDocument(candidateBytes.data(), candidateBytes.size(), candidateView)) {
        diagnostic = {DocumentDiagnosticCode::MalformedDocument,
                      "edited document did not pass generated VoxelDocument validation"};
        return false;
    }
    rawBytes_.swap(candidateBytes);
    view_ = candidateView;
    enabledMask_ = enabledMask;
    nextLayerId_ = candidateNextLayerId;
    v5FeaturesUsed_ = hasV5;
    if (hasV5) {
        majorMaterialId_ = 0u;
        minorMaterialId_ = 0u;
        majorMaterialPercent_ = 0u;
    }
    layerIds_ = std::move(idsForWrite);
    // The plan service memory is caller-owned and keyed by the previous instruction shape and
    // set lineage.  A successful document rebuild may change SampleSurface/Instance operands
    // while retaining the same layer names, so retaining that memory would make a later flatten
    // depend on the edit history instead of the serialized VDC1 state. Recreate it at this
    // boundary; incremental stale evaluation remains available between unchanged flattens.
    planWorkspace_.reset();
    planPreviewStats_ = {};
    serializationDirty_ = true;
    RefreshLayerGraphs();
    ++revision_;
    return true;
}

bool EditorDocumentModel::GetLayer(uint32_t index, EditableDocumentLayer& out,
                                   DocumentDiagnostic& diagnostic) const {
    diagnostic.Clear();
    if (index >= LayerCount()) {
        diagnostic = {DocumentDiagnosticCode::InvalidLayerIndex,
                      "layer index " + std::to_string(index) + " is outside the document"};
        return false;
    }
    out = CopyLayers()[index];
    return true;
}

bool EditorDocumentModel::CanInsertLayer(uint32_t index, DocumentDiagnostic& diagnostic) const {
    if (index > LayerCount()) {
        diagnostic = {DocumentDiagnosticCode::InvalidLayerIndex,
                      "insert index " + std::to_string(index) + " is outside the document"};
        return false;
    }
    if (LayerCount() >= kMaximumLayerCount) {
        diagnostic = {DocumentDiagnosticCode::TooManyLayers,
                      "the editor supports at most " + std::to_string(kMaximumLayerCount) +
                          " document layers"};
        return false;
    }
    return true;
}

bool EditorDocumentModel::RebuildKeepingEnabled(std::vector<EditableDocumentLayer> layers,
                                                DocumentDiagnostic& diagnostic) {
    uint32_t mask = 0u;
    for (uint32_t i = 0; i < layers.size(); ++i)
        if (layers[i].enabled) mask |= (1u << i);
    return Rebuild(std::move(layers), CopyParameters(), mask, diagnostic);
}

bool EditorDocumentModel::InsertLayer(uint32_t index, const EditableDocumentLayer& layer,
                                      DocumentDiagnostic& diagnostic) {
    diagnostic.Clear();
    if (!CanInsertLayer(index, diagnostic)) return false;
    auto layers = CopyLayers();
    layers.insert(layers.begin() + index, layer);
    return RebuildKeepingEnabled(std::move(layers), diagnostic);
}

bool EditorDocumentModel::CanDeleteLayer(uint32_t index, DocumentDiagnostic& diagnostic) const {
    diagnostic.Clear();
    if (index >= LayerCount()) {
        diagnostic = {DocumentDiagnosticCode::InvalidLayerIndex,
                      "layer index " + std::to_string(index) + " is outside the document"};
        return false;
    }
    for (const LayerWire& wire : wires_) {
        uint32_t reader = 0u;
        if (wire.sourceLayerId != LayerId(index) || !LayerIndexForId(wire.readerLayerId, reader)) continue;
        diagnostic = {DocumentDiagnosticCode::InvalidLayerId,
                      "layer '" + LayerName(index) + "' is read by layer '" + LayerName(reader) +
                          "'; remove that link first"};
        return false;
    }
    return true;
}

bool EditorDocumentModel::DeleteLayer(uint32_t index, EditableDocumentLayer* removed,
                                      DocumentDiagnostic& diagnostic) {
    if (!CanDeleteLayer(index, diagnostic)) return false;

    auto layers = CopyLayers();
    EditableDocumentLayer deleted = std::move(layers[index]);
    layers.erase(layers.begin() + index);
    const auto savedWires = wires_;
    const auto savedBindings = bindings_;
    const std::vector<size_t> kept = WiresOfOtherReaders(savedWires, deleted.id);
    wires_.clear();
    for (const size_t position : kept) wires_.push_back(savedWires[position]);
    std::erase_if(bindings_, [&deleted](const LayerBinding& binding) { return binding.layerId == deleted.id; });
    MapWireIndices(layers, [&kept](size_t position) {
        return static_cast<size_t>(std::lower_bound(kept.begin(), kept.end(), position) - kept.begin());
    });
    if (!RebuildKeepingEnabled(std::move(layers), diagnostic)) {
        wires_ = savedWires;
        bindings_ = savedBindings;
        return false;
    }
    if (soloLayerId_ == deleted.id) soloLayerId_.reset();
    if (removed) *removed = std::move(deleted);
    return true;
}

bool EditorDocumentModel::GetLayerSnapshot(uint32_t index, LayerSnapshot& out,
                                           DocumentDiagnostic& diagnostic) const {
    if (!GetLayer(index, out.layer, diagnostic)) return false;
    out.index = index;
    out.wires = wires_;
    out.bindings = bindings_;
    return true;
}

bool EditorDocumentModel::InsertLayer(const LayerSnapshot& snapshot, DocumentDiagnostic& diagnostic) {
    diagnostic.Clear();
    if (!CanInsertLayer(snapshot.index, diagnostic)) return false;
    const std::vector<size_t> others = WiresOfOtherReaders(snapshot.wires, snapshot.layer.id);
    if (others.size() != wires_.size()) {
        diagnostic = {DocumentDiagnosticCode::InvalidWire,
                      "the links of the document changed since layer '" + snapshot.layer.name + "' was taken from it"};
        return false;
    }

    auto layers = CopyLayers();
    MapWireIndices(layers, [&others](size_t position) {
        return position < others.size() ? others[position] : position;
    });
    layers.insert(layers.begin() + snapshot.index, snapshot.layer);
    const auto savedWires = std::exchange(wires_, snapshot.wires);
    const auto savedBindings = std::exchange(bindings_, snapshot.bindings);
    if (RebuildKeepingEnabled(std::move(layers), diagnostic)) return true;
    wires_ = savedWires;
    bindings_ = savedBindings;
    return false;
}

// "Tank" and "Tank 2" both give "Tank 3" when those two are taken.
std::string EditorDocumentModel::NameForCopy(const std::string& name) const {
    std::string base = name;
    const size_t space = base.rfind(' ');
    if (space != std::string::npos && space != 0u && space + 1u < base.size() &&
        base.find_first_not_of("0123456789", space + 1u) == std::string::npos) {
        base.resize(space);
    }
    std::unordered_set<std::string> taken;
    for (uint32_t i = 0; i < LayerCount(); ++i) taken.insert(LayerName(i));
    for (uint32_t number = 2u;; ++number) {
        const std::string suffix = " " + std::to_string(number);
        std::string candidate = base;
        while (candidate.size() + suffix.size() > kMaximumLayerNameBytes) {
            // Cut whole characters: a UTF-8 continuation byte never starts one.
            do candidate.pop_back(); while ((static_cast<unsigned char>(base[candidate.size()]) & 0xC0u) == 0x80u);
        }
        candidate += suffix;
        if (!taken.contains(candidate)) return candidate;
    }
}

bool EditorDocumentModel::MakeDuplicate(uint32_t index, LayerSnapshot& out,
                                        DocumentDiagnostic& diagnostic) const {
    LayerSnapshot copy;
    if (!GetLayerSnapshot(index, copy, diagnostic) || !CanInsertLayer(index + 1u, diagnostic)) return false;
    const uint32_t originalId = copy.layer.id;
    copy.index = index + 1u;
    copy.layer.id = nextLayerId_;
    copy.layer.name = NameForCopy(copy.layer.name);

    std::unordered_map<size_t, size_t> copiedWire;
    for (size_t i = 0; i < wires_.size(); ++i) {
        if (wires_[i].readerLayerId != originalId) continue;
        copiedWire.emplace(i, copy.wires.size());
        copy.wires.push_back(wires_[i]);
        copy.wires.back().readerLayerId = copy.layer.id;
    }
    for (const LayerBinding& binding : bindings_) {
        if (binding.layerId != originalId) continue;
        copy.bindings.push_back(binding);
        copy.bindings.back().layerId = copy.layer.id;
    }
    std::vector<EditableDocumentLayer> copied{std::move(copy.layer)};
    MapWireIndices(copied, [&copiedWire](size_t position) {
        const auto found = copiedWire.find(position);
        return found == copiedWire.end() ? position : found->second;
    });
    copy.layer = std::move(copied.front());

    auto layers = CopyLayers();
    layers.insert(layers.begin() + copy.index, copy.layer);
    if (!ValidateWireSet(copy.wires, layers, diagnostic)) return false;
    out = std::move(copy);
    return true;
}

bool EditorDocumentModel::MoveLayer(uint32_t from, uint32_t to,
                                    DocumentDiagnostic& diagnostic) {
    diagnostic.Clear();
    if (from >= LayerCount() || to >= LayerCount()) {
        diagnostic = {DocumentDiagnosticCode::InvalidLayerIndex,
                      "move indices must identify layers in the document"};
        return false;
    }
    if (from == to) return true;

    auto layers = CopyLayers();
    EditableDocumentLayer moved = std::move(layers[from]);
    layers.erase(layers.begin() + from);
    layers.insert(layers.begin() + to, std::move(moved));
    return RebuildKeepingEnabled(std::move(layers), diagnostic);
}

bool EditorDocumentModel::SetLayerProvide(uint32_t layerId, bool provide,
                                          DocumentDiagnostic& diagnostic) {
    diagnostic.Clear();
    uint32_t index = 0u;
    if (!LayerIndexForId(layerId, index)) {
        diagnostic = {DocumentDiagnosticCode::InvalidLayerId,
                      "layer id " + std::to_string(layerId) + " does not exist"};
        return false;
    }
    const uint8_t requested = provide
        ? 4u
        : (provideFallbackOps_.contains(layerId) ? provideFallbackOps_.at(layerId) : 0u);
    if (view_.layers[index].header->op == requested) return true;
    auto layers = CopyLayers();
    if (provide && layers[index].op != 4u) provideFallbackOps_[layerId] = layers[index].op;
    layers[index].op = requested;
    const bool oldV5 = v5FeaturesUsed_;
    v5FeaturesUsed_ = true;
    if (Rebuild(std::move(layers), CopyParameters(), enabledMask_, diagnostic)) {
        if (!provide) provideFallbackOps_.erase(layerId);
        return true;
    }
    v5FeaturesUsed_ = oldV5;
    if (provide) provideFallbackOps_.erase(layerId);
    return false;
}

bool EditorDocumentModel::AddWire(uint32_t readerLayerId, const std::string& input,
                                  uint32_t sourceLayerId, const std::string& port,
                                  DocumentDiagnostic& diagnostic) {
    diagnostic.Clear();
    uint32_t readerIndex = 0u;
    uint32_t sourceIndex = 0u;
    if (!LayerIndexForId(readerLayerId, readerIndex) || !LayerIndexForId(sourceLayerId, sourceIndex)) {
        diagnostic = {DocumentDiagnosticCode::InvalidLayerId,
                      "wire reader and source must name existing layers"};
        return false;
    }
    if (readerLayerId == sourceLayerId || sourceIndex >= readerIndex) {
        diagnostic = {DocumentDiagnosticCode::LayerDependencyOrder,
                      "wire source '" + port + "' must be below reader input '" + input + "'"};
        return false;
    }
    if (wires_.size() >= kMaximumWires) {
        diagnostic = {DocumentDiagnosticCode::WireCapacityExceeded,
                      "a document supports at most 64 layer wires"};
        return false;
    }
    const LayerPortKind inputKind = InferPortKind(input);
    const LayerPortKind portKind = InferPortKind(port);
    if (inputKind != LayerPortKind::Unknown && portKind != LayerPortKind::Unknown && inputKind != portKind) {
        diagnostic = {DocumentDiagnosticCode::WireTypeMismatch,
                      "wire input '" + input + "' and source port '" + port + "' have different types"};
        return false;
    }
    DocumentDiagnostic nameDiagnostic;
    if (!ValidatePortName(input, nameDiagnostic) || !ValidatePortName(port, nameDiagnostic)) {
        diagnostic = nameDiagnostic;
        return false;
    }
    for (const auto& wire : wires_) {
        if (wire.readerLayerId == readerLayerId && wire.input == input) {
            diagnostic = {DocumentDiagnosticCode::WireAlreadyExists,
                          "layer input already has a wire: " + input};
            return false;
        }
    }
    const auto saved = wires_;
    const LayerPortKind wireKind = portKind == LayerPortKind::Unknown ? inputKind : portKind;
    auto candidateLayers = CopyLayers();
    const size_t wireIndex = wires_.size();
    wires_.push_back(LayerWire{readerLayerId, sourceLayerId,
                               wireKind == LayerPortKind::Unknown ? LayerPortKind::Field : wireKind,
                               input, port});
    BindWireIndex(candidateLayers, readerIndex, input, wireIndex);
    const bool oldV5 = v5FeaturesUsed_;
    v5FeaturesUsed_ = true;
    if (Rebuild(std::move(candidateLayers), CopyParameters(), enabledMask_, diagnostic)) return true;
    wires_ = saved;
    v5FeaturesUsed_ = oldV5;
    return false;
}

bool EditorDocumentModel::RemoveWire(uint32_t readerLayerId, const std::string& input,
                                     DocumentDiagnostic& diagnostic) {
    diagnostic.Clear();
    const auto found = std::find_if(wires_.begin(), wires_.end(),
                                    [readerLayerId, &input](const LayerWire& wire) {
                                        return wire.readerLayerId == readerLayerId && wire.input == input;
                                    });
    if (found == wires_.end()) {
        diagnostic = {DocumentDiagnosticCode::WireNotFound,
                      "no wire exists for layer input: " + input};
        return false;
    }
    const auto saved = wires_;
    const size_t removedIndex = static_cast<size_t>(found - wires_.begin());
    auto candidateLayers = CopyLayers();
    wires_.erase(found);
    RewriteWireIndices(candidateLayers, removedIndex);
    if (Rebuild(std::move(candidateLayers), CopyParameters(), enabledMask_, diagnostic)) return true;
    wires_ = saved;
    return false;
}

bool EditorDocumentModel::RestoreWires(const std::vector<LayerWire>& wires,
                                       DocumentDiagnostic& diagnostic) {
    diagnostic.Clear();
    const auto saved = wires_;
    wires_ = wires;
    const bool oldV5 = v5FeaturesUsed_;
    v5FeaturesUsed_ = oldV5 || !wires.empty();
    if (Rebuild(CopyLayers(), CopyParameters(), enabledMask_, diagnostic)) return true;
    wires_ = saved;
    v5FeaturesUsed_ = oldV5;
    return false;
}

bool EditorDocumentModel::InsertPortRead(uint32_t layerId, uint32_t afterNode,
                                         const std::string& source,
                                         DocumentDiagnostic& diagnostic) {
    diagnostic.Clear();
    const size_t dot = source.find('.');
    if (dot == std::string::npos || dot == 0u || dot + 1u >= source.size()) {
        diagnostic = {DocumentDiagnosticCode::InvalidWire,
                      "port read source must be <layerName>.<port>"};
        return false;
    }
    uint32_t layerIndex = 0u;
    if (!LayerIndexForId(layerId, layerIndex)) {
        diagnostic = {DocumentDiagnosticCode::InvalidLayerId,
                      "layer id " + std::to_string(layerId) + " does not exist"};
        return false;
    }
    const std::string layerName = source.substr(0u, dot);
    const std::string port = source.substr(dot + 1u);
    uint32_t sourceIndex = 0u;
    bool found = false;
    for (uint32_t i = 0; i < LayerCount(); ++i) {
        if (LayerName(i) == layerName) {
            if (found) {
                diagnostic = {DocumentDiagnosticCode::InvalidWire,
                              "port read layer name is ambiguous: " + layerName};
                return false;
            }
            sourceIndex = i;
            found = true;
        }
    }
    if (!found || sourceIndex >= layerIndex) {
        diagnostic = {DocumentDiagnosticCode::LayerDependencyOrder,
                      "port read source must name a unique layer below the reader"};
        return false;
    }
    if (!AddWire(layerId, "read", LayerId(sourceIndex), port, diagnostic)) return false;
    auto layers = CopyLayers();
    auto& program = layers[layerIndex].program;
    if (afterNode >= program.size()) {
        RemoveWire(layerId, "read", diagnostic);
        diagnostic = {DocumentDiagnosticCode::InvalidGraphEdit,
                      "port read insertion node is outside the layer program"};
        return false;
    }
    SdfInstruction read{};
    read.opCode = static_cast<uint8_t>(SdfOpCode::ReadPort);
    const auto wire = std::find_if(wires_.begin(), wires_.end(),
                                   [layerId](const LayerWire& row) {
                                       return row.readerLayerId == layerId && row.input == "read";
                                   });
    read.data[0] = wire == wires_.end() ? 0.0f
                                        : static_cast<float>(wire - wires_.begin());
    const auto originalProgram = program;
    std::vector<SdfInstruction> candidate(originalProgram.begin(), originalProgram.end());
    if (candidate.size() == 1u && afterNode == 0u) {
        // A ReadPort is itself a complete Field-producing node. Replacing the seed primitive keeps
        // the render program valid in the same action; exposing [primitive, ReadPort] would leave
        // two values on the recipe stack and can reach the live evaluator before a follow-up edit.
        candidate.front() = read;
    } else {
        candidate.insert(candidate.begin() + afterNode + 1u, read);
    }
    Vixen::SVO::Recipe::SdfGraphDiagnostic graphDiagnostic{};
    if (!Vixen::SVO::Recipe::ValidateSdfGraphProgram(
            std::span<const SdfInstruction>(candidate.data(), candidate.size()), graphDiagnostic)) {
        // A selected domain wrapper may precede the actual Field producer. Replace the first
        // zero-input Field-producing instruction while retaining its Transform/RestorePos frame.
        candidate.assign(originalProgram.begin(), originalProgram.end());
        bool replaced = false;
        for (size_t instructionIndex = 0u; instructionIndex < candidate.size(); ++instructionIndex) {
            const auto* info = Vixen::SVO::Recipe::FindSdfOpInfo(
                static_cast<SdfOpCode>(candidate[instructionIndex].opCode));
            if (info == nullptr || info->valuePop != 0 || info->valuePush != 1 ||
                static_cast<SdfOpCode>(candidate[instructionIndex].opCode) == SdfOpCode::ReadPort) continue;
            candidate[instructionIndex] = read;
            replaced = true;
            break;
        }
        if (!replaced || !Vixen::SVO::Recipe::ValidateSdfGraphProgram(
                std::span<const SdfInstruction>(candidate.data(), candidate.size()), graphDiagnostic)) {
            RemoveWire(layerId, "read", diagnostic);
            diagnostic = {DocumentDiagnosticCode::InvalidGraphEdit,
                          "port read would leave an invalid program: " +
                              GraphDiagnosticMessage(graphDiagnostic)};
            return false;
        }
    }
    program = std::move(candidate);
    if (Rebuild(std::move(layers), CopyParameters(), enabledMask_, diagnostic)) return true;
    RemoveWire(layerId, "read", diagnostic);
    return false;
}

bool EditorDocumentModel::SetSoloLayer(uint32_t layerId, DocumentDiagnostic& diagnostic) {
    diagnostic.Clear();
    if (layerId != 0u) {
        uint32_t index = 0u;
        if (!LayerIndexForId(layerId, index)) {
            diagnostic = {DocumentDiagnosticCode::InvalidLayerId,
                          "layer id " + std::to_string(layerId) + " does not exist"};
            return false;
        }
    }
    soloLayerId_ = layerId == 0u ? std::nullopt : std::optional<uint32_t>(layerId);
    return true;
}

bool EditorDocumentModel::GetLayerProgramField(uint32_t layerIndex,
                                               uint32_t instructionIndex,
                                               uint32_t fieldIndex, float& out,
                                               DocumentDiagnostic& diagnostic) const {
    diagnostic.Clear();
    if (layerIndex >= LayerCount()) {
        diagnostic = {DocumentDiagnosticCode::InvalidLayerIndex,
                      "layer index " + std::to_string(layerIndex) + " is outside the document"};
        return false;
    }
    const auto& layer = view_.layers[layerIndex];
    if (instructionIndex >= layer.header->instructionCount || fieldIndex >= 35u) {
        diagnostic = {DocumentDiagnosticCode::InvalidProgramField,
                      "instruction or program-field index is outside the layer"};
        return false;
    }
    const auto& instruction = layer.instructions[instructionIndex];
    switch (fieldIndex) {
        case 0: out = static_cast<float>(instruction.opCode); break;
        case 1: out = static_cast<float>(instruction.inputMask); break;
        case 2: out = static_cast<float>(instruction.paramMask); break;
        default: out = instruction.data[fieldIndex - 3u]; break;
    }
    return true;
}

bool EditorDocumentModel::SetLayerProgramField(uint32_t layerIndex,
                                               uint32_t instructionIndex,
                                               uint32_t fieldIndex, float value,
                                               DocumentDiagnostic& diagnostic) {
    diagnostic.Clear();
    if (layerIndex >= LayerCount()) {
        diagnostic = {DocumentDiagnosticCode::InvalidLayerIndex,
                      "layer index " + std::to_string(layerIndex) + " is outside the document"};
        return false;
    }
    if (!std::isfinite(value)) {
        diagnostic = {DocumentDiagnosticCode::InvalidProgramField,
                      "program fields must be finite"};
        return false;
    }

    auto layers = CopyLayers();
    if (instructionIndex >= layers[layerIndex].program.size() || fieldIndex >= 35u) {
        diagnostic = {DocumentDiagnosticCode::InvalidProgramField,
                      "instruction or program-field index is outside the layer"};
        return false;
    }
    auto& instruction = layers[layerIndex].program[instructionIndex];
    switch (fieldIndex) {
        case 0:
            if (!IsByteValue(value)) break;
            instruction.opCode = static_cast<uint8_t>(value);
            break;
        case 1:
            if (!IsByteValue(value)) break;
            instruction.inputMask = static_cast<uint8_t>(value);
            break;
        case 2:
            if (!IsByteValue(value)) break;
            instruction.paramMask = static_cast<uint8_t>(value);
            break;
        default:
            instruction.data[fieldIndex - 3u] = value;
            break;
    }
    if (fieldIndex < 3u && !IsByteValue(value)) {
        diagnostic = {DocumentDiagnosticCode::InvalidProgramField,
                      "opcode and masks must be whole-byte values"};
        return false;
    }
    return Rebuild(std::move(layers), CopyParameters(), enabledMask_, diagnostic);
}

bool EditorDocumentModel::SetParameterValue(uint32_t index, float value,
                                            DocumentDiagnostic& diagnostic) {
    diagnostic.Clear();
    if (index >= ParameterCount()) {
        diagnostic = {DocumentDiagnosticCode::InvalidParameterValue,
                      "parameter index " + std::to_string(index) + " is outside the document"};
        return false;
    }
    const auto& current = view_.parameters[index];
    if (!std::isfinite(value) || value < current.minValue || value > current.maxValue) {
        diagnostic = {DocumentDiagnosticCode::InvalidParameterValue,
                      "parameter value must be finite and within its declared range"};
        return false;
    }
    if (value == current.value) return true;
    auto inputs = CopyParameters();
    inputs[index].header.value = value;
    return Rebuild(CopyLayers(), std::move(inputs), enabledMask_, diagnostic);
}

bool EditorDocumentModel::MakeParameter(const std::string& name, DocumentParameter& out,
                                        DocumentDiagnostic& diagnostic) const {
    out = DocumentParameter{};
    if (!SetParameterName(out, name, diagnostic)) return false;
    out.header.defaultValue = out.header.value = 1.0f;
    out.header.maxValue = 32.0f;
    const auto taken = [&](uint32_t slot) {
        for (uint32_t i = 0; i < ParameterCount(); ++i)
            if (ParameterSlot(i) == slot) return true;
        return false;
    };
    while (out.header.slot < kMaximumParameterCount && taken(out.header.slot)) ++out.header.slot;
    return CanHoldParameter(out, std::nullopt, diagnostic);
}

bool EditorDocumentModel::SetParameterName(DocumentParameter& parameter, const std::string& name,
                                           DocumentDiagnostic& diagnostic) {
    // Checked here, because the fixed bytes hold only the start of a longer name.
    if (!CheckParameterName(name, diagnostic)) return false;
    EncodeFixedText(name, parameter.header.nameBytes);
    return true;
}

bool EditorDocumentModel::GetParameter(uint32_t index, DocumentParameter& out,
                                       DocumentDiagnostic& diagnostic) const {
    diagnostic.Clear();
    auto inputs = CopyParameters();
    if (index >= inputs.size()) {
        diagnostic = {DocumentDiagnosticCode::InvalidParameterIndex,
                      "input " + std::to_string(index) + " is outside the document"};
        return false;
    }
    out = std::move(inputs[index]);
    return true;
}

bool EditorDocumentModel::CanHoldParameter(const DocumentParameter& parameter, std::optional<uint32_t> replaced,
                                           DocumentDiagnostic& diagnostic) const {
    const auto& header = parameter.header;
    const std::string name = DecodeFixedText(header.nameBytes);
    if (!CheckParameterName(name, diagnostic)) return false;
    if (!replaced && ParameterCount() >= kMaximumParameterCount) {
        diagnostic = {DocumentDiagnosticCode::TooManyParameters,
                      "a document has at most " + std::to_string(kMaximumParameterCount) + " inputs"};
        return false;
    }
    for (uint32_t i = 0; i < ParameterCount(); ++i) {
        if (i == replaced || (ParameterName(i) != name && ParameterSlot(i) != header.slot)) continue;
        diagnostic = {DocumentDiagnosticCode::InvalidParameterName,
                      ParameterName(i) == name ? "the document already has an input '" + name + "'"
                                               : "the slot of input '" + name + "' is taken by '" + ParameterName(i) + "'"};
        return false;
    }
    if (!std::isfinite(header.minValue) || !std::isfinite(header.maxValue) ||
        !(header.minValue <= std::min(header.value, header.defaultValue)) ||
        !(std::max(header.value, header.defaultValue) <= header.maxValue)) {
        diagnostic = {DocumentDiagnosticCode::InvalidParameterValue,
                      "the range of input '" + name + "' must hold its value and its default"};
        return false;
    }
    return true;
}

bool EditorDocumentModel::InsertParameter(uint32_t index, const DocumentParameter& parameter,
                                          DocumentDiagnostic& diagnostic) {
    if (!CanHoldParameter(parameter, std::nullopt, diagnostic)) return false;
    auto inputs = CopyParameters();
    if (index > inputs.size()) {
        diagnostic = {DocumentDiagnosticCode::InvalidParameterIndex,
                      "an input cannot be put at " + std::to_string(index)};
        return false;
    }
    inputs.insert(inputs.begin() + index, parameter);
    return Rebuild(CopyLayers(), std::move(inputs), enabledMask_, diagnostic);
}

bool EditorDocumentModel::SetParameter(uint32_t index, const DocumentParameter& parameter,
                                       DocumentDiagnostic& diagnostic) {
    DocumentParameter current;
    if (!GetParameter(index, current, diagnostic) || !CanHoldParameter(parameter, index, diagnostic)) return false;
    auto inputs = CopyParameters();
    inputs[index] = parameter;
    return Rebuild(CopyLayers(), std::move(inputs), enabledMask_, diagnostic);
}

bool EditorDocumentModel::CanDeleteParameter(uint32_t index, DocumentDiagnostic& diagnostic) const {
    DocumentParameter parameter;
    if (!GetParameter(index, parameter, diagnostic)) return false;
    for (uint32_t layer = 0; layer < LayerCount(); ++layer) {
        const std::span program(view_.layers[layer].instructions, view_.layers[layer].header->instructionCount);
        if (std::none_of(program.begin(), program.end(), [&](const SdfInstruction& instruction) {
                return ReadsParameterSlot(instruction, parameter.header.slot);
            })) continue;
        diagnostic = {DocumentDiagnosticCode::ParameterInUse,
                      "input '" + ParameterName(index) + "' is read by layer '" + LayerName(layer) +
                          "'; remove that read first"};
        return false;
    }
    return true;
}

bool EditorDocumentModel::DeleteParameter(uint32_t index, DocumentDiagnostic& diagnostic) {
    if (!CanDeleteParameter(index, diagnostic)) return false;
    auto inputs = CopyParameters();
    inputs.erase(inputs.begin() + index);
    return Rebuild(CopyLayers(), std::move(inputs), enabledMask_, diagnostic);
}

bool EditorDocumentModel::MakeGrownProgram(uint32_t layerIndex, uint32_t nodeIndex, uint32_t parameterIndex,
                                           std::vector<SdfInstruction>& program,
                                           DocumentDiagnostic& diagnostic) const {
    DocumentParameter parameter;
    if (!GetParameter(parameterIndex, parameter, diagnostic)) return false;
    const LayerGraph* graph = GetLayerGraph(layerIndex, diagnostic);
    if (graph == nullptr) return false;
    if (graph->raw || nodeIndex >= graph->view.nodeCount) {
        diagnostic = {DocumentDiagnosticCode::InvalidGraphEdit,
                      graph->raw ? "generated graph diagnostic: " + GraphDiagnosticMessage(graph->diagnostic)
                                 : "node " + std::to_string(nodeIndex) + " is outside the layer"};
        return false;
    }
    if (!HasShape(graph->view, nodeIndex)) {
        diagnostic = {DocumentDiagnosticCode::InvalidGraphEdit, "this node has no shape that can grow"};
        return false;
    }
    SdfInstruction read{};
    read.opCode = static_cast<uint8_t>(SdfOpCode::ReadParam);
    read.paramMask = 1u;
    read.data[0] = static_cast<float>(parameter.header.slot);
    SdfInstruction subtract{};
    subtract.opCode = static_cast<uint8_t>(SdfOpCode::MathSub);
    const auto& layer = view_.layers[layerIndex];
    program.assign(layer.instructions, layer.instructions + layer.header->instructionCount);
    const auto after = program.begin() + graph->view.nodes[nodeIndex].instructionIndex + 1;
    program.insert(after, {read, subtract});
    Vixen::SVO::Recipe::SdfGraphDiagnostic graphDiagnostic{};
    if (!Vixen::SVO::Recipe::ValidateSdfGraphProgram(program, graphDiagnostic)) {
        diagnostic = {DocumentDiagnosticCode::InvalidGraphEdit,
                      "this node has no shape that can grow: " + GraphDiagnosticMessage(graphDiagnostic)};
        return false;
    }
    return true;
}

bool EditorDocumentModel::ValidateBlendRadius(float radius, DocumentDiagnostic& diagnostic) {
    diagnostic.Clear();
    if (!std::isfinite(radius) || radius < 0.0f) {
        diagnostic = {DocumentDiagnosticCode::InvalidBlendRadius,
                      "layer blend radius must be finite and not negative"};
        return false;
    }
    return true;
}

bool EditorDocumentModel::ValidateLayerName(const std::string& name,
                                            DocumentDiagnostic& diagnostic) {
    diagnostic.Clear();
    if (name.empty() || name.size() > kMaximumLayerNameBytes ||
        name.find('\0') != std::string::npos) {
        diagnostic = {DocumentDiagnosticCode::InvalidLayerName,
                      "layer name must be 1 to " + std::to_string(kMaximumLayerNameBytes) +
                          " bytes without NUL (got " + std::to_string(name.size()) + " bytes)"};
        return false;
    }
    return true;
}

bool EditorDocumentModel::ValidateLayerTransform(const LayerTransform& transform,
                                                 DocumentDiagnostic& diagnostic) {
    diagnostic.Clear();
    if (!AllFinite(transform.position) || !AllFinite(transform.rotationDegrees) ||
        !AllFinite(transform.scale) || transform.scale[0] <= 0.0f ||
        transform.scale[1] <= 0.0f || transform.scale[2] <= 0.0f) {
        diagnostic = {DocumentDiagnosticCode::InvalidTransform,
                      "layer transform values must be finite and the scale positive on every axis"};
        return false;
    }
    return true;
}

bool EditorDocumentModel::SetLayerBlendRadius(uint32_t index, float radius,
                                              DocumentDiagnostic& diagnostic) {
    diagnostic.Clear();
    if (index >= LayerCount()) {
        diagnostic = {DocumentDiagnosticCode::InvalidLayerIndex,
                      "layer index " + std::to_string(index) + " is outside the document"};
        return false;
    }
    if (!ValidateBlendRadius(radius, diagnostic)) return false;
    if (radius == view_.layers[index].header->blendRadius) return true;
    auto layers = CopyLayers();
    layers[index].blendRadius = radius;
    return Rebuild(std::move(layers), CopyParameters(), enabledMask_, diagnostic);
}

bool EditorDocumentModel::SetLayerName(uint32_t index, const std::string& name,
                                       DocumentDiagnostic& diagnostic) {
    diagnostic.Clear();
    if (index >= LayerCount()) {
        diagnostic = {DocumentDiagnosticCode::InvalidLayerIndex,
                      "layer index " + std::to_string(index) + " is outside the document"};
        return false;
    }
    if (!ValidateLayerName(name, diagnostic)) return false;
    if (name == LayerName(index)) return true;
    auto layers = CopyLayers();
    layers[index].name = name;
    return Rebuild(std::move(layers), CopyParameters(), enabledMask_, diagnostic);
}

bool EditorDocumentModel::GetLayerTransform(uint32_t index, LayerTransform& out,
                                            DocumentDiagnostic& diagnostic) const {
    diagnostic.Clear();
    if (index >= LayerCount()) {
        diagnostic = {DocumentDiagnosticCode::InvalidLayerIndex,
                      "layer index " + std::to_string(index) + " is outside the document"};
        return false;
    }
    out = LayerTransform{};
    const auto& layer = view_.layers[index];
    const std::vector<SdfInstruction> program(layer.instructions,
                                              layer.instructions + layer.header->instructionCount);
    if (!HasTransformWrapper(program)) return true;
    const SdfInstruction& xform = program.front();
    out.position = {xform.data[0], xform.data[1], xform.data[2]};
    const auto euler = EulerFromQuaternion(
        {-xform.data[4], -xform.data[5], -xform.data[6], xform.data[7]});
    // + 0.0f turns a decoded -0 into +0, so an untouched axis reads 0 and not -0.
    out.rotationDegrees = {euler[0] * kRadiansToDegrees + 0.0f, euler[1] * kRadiansToDegrees + 0.0f,
                           euler[2] * kRadiansToDegrees + 0.0f};
    out.scale = {1.0f / xform.data[8], 1.0f / xform.data[9], 1.0f / xform.data[10]};
    return true;
}

bool EditorDocumentModel::SetLayerTransform(uint32_t index, const LayerTransform& transform,
                                            DocumentDiagnostic& diagnostic) {
    diagnostic.Clear();
    if (index >= LayerCount()) {
        diagnostic = {DocumentDiagnosticCode::InvalidLayerIndex,
                      "layer index " + std::to_string(index) + " is outside the document"};
        return false;
    }
    if (!ValidateLayerTransform(transform, diagnostic)) return false;

    auto layers = CopyLayers();
    auto& program = layers[index].program;
    const bool wrapped = HasTransformWrapper(program);
    if (wrapped && program.front().paramMask != 0u) {
        diagnostic = {DocumentDiagnosticCode::InvalidTransform,
                      "layer " + std::to_string(index) +
                          " has a parameter-driven Transform; edit its parameters instead"};
        return false;
    }
    if (wrapped) {
        program.pop_back();
        program.erase(program.begin());
    }
    WrapInTransform(program, transform);
    return Rebuild(std::move(layers), CopyParameters(), enabledMask_, diagnostic);
}

bool EditorDocumentModel::SetLayerProgram(uint32_t index,
                                          const std::vector<SdfInstruction>& program,
                                          DocumentDiagnostic& diagnostic) {
    diagnostic.Clear();
    if (index >= LayerCount()) {
        diagnostic = {DocumentDiagnosticCode::InvalidLayerIndex,
                      "layer index " + std::to_string(index) + " is outside the document"};
        return false;
    }
    for (const auto& instruction : program) {
        for (const float value : instruction.data) {
            if (!std::isfinite(value)) {
                diagnostic = {DocumentDiagnosticCode::InvalidProgramField,
                              "program fields must be finite"};
                return false;
            }
        }
    }
    auto layers = CopyLayers();
    layers[index].program = program;
    return Rebuild(std::move(layers), CopyParameters(), enabledMask_, diagnostic);
}

namespace {

const char* GraphDiagnosticCodeName(Vixen::SVO::Recipe::SdfGraphDiagnosticCode code) {
    using Code = Vixen::SVO::Recipe::SdfGraphDiagnosticCode;
    switch (code) {
        case Code::None: return "None";
        case Code::UnknownOpcode: return "UnknownOpcode";
        case Code::ValueStackUnderflow: return "ValueStackUnderflow";
        case Code::ValueStackLeftover: return "ValueStackLeftover";
        case Code::ValueTypeMismatch: return "ValueTypeMismatch";
        case Code::PositionStackUnderflow: return "PositionStackUnderflow";
        case Code::UnbalancedDomainFrame: return "UnbalancedDomainFrame";
        case Code::ArgumentOutOfRange: return "ArgumentOutOfRange";
        case Code::BufferTooSmall: return "BufferTooSmall";
        case Code::InvalidEdit: return "InvalidEdit";
        case Code::DanglingSocket: return "DanglingSocket";
    }
    return "Unknown";
}

const char* GraphValueTypeName(Vixen::SVO::Recipe::SdfGraphValueType type) {
    using Type = Vixen::SVO::Recipe::SdfGraphValueType;
    switch (type) {
        case Type::Float: return "Float";
        case Type::U32: return "U32";
        case Type::Q16_16: return "Q16_16";
        case Type::Field: return "Field";
        case Type::Scalar: return "Scalar";
        case Type::Vector: return "Vector";
        case Type::Channel: return "Channel";
        case Type::Set: return "Set";
        case Type::Grid: return "Grid";
        case Type::Unknown: return "Unknown";
    }
    return "Unknown";
}

}  // namespace

std::string EditorDocumentModel::GraphDiagnosticMessage(
    const Vixen::SVO::Recipe::SdfGraphDiagnostic& graphDiagnostic) {
    std::string text = std::string(GraphDiagnosticCodeName(graphDiagnostic.code)) +
                       " at instruction " + std::to_string(graphDiagnostic.instructionIndex);
    if (graphDiagnostic.argumentName != nullptr && graphDiagnostic.argumentName[0] != '\0') {
        text += " (";
        text += graphDiagnostic.argumentName;
        text += ")";
    }
    if (graphDiagnostic.expected != Vixen::SVO::Recipe::SdfGraphValueType::Unknown ||
        graphDiagnostic.actual != Vixen::SVO::Recipe::SdfGraphValueType::Unknown) {
        text += ": expected ";
        text += GraphValueTypeName(graphDiagnostic.expected);
        text += ", actual ";
        text += GraphValueTypeName(graphDiagnostic.actual);
    }
    return text;
}

void EditorDocumentModel::RefreshLayerGraphs() {
    const uint32_t count = LayerCount();
    layerGraphs_.resize(count);
    layerGraphNodes_.resize(count);
    layerGraphInputs_.resize(count);
    layerGraphOutputs_.resize(count);
    for (uint32_t layerIndex = 0; layerIndex < count; ++layerIndex) {
        const auto& layer = view_.layers[layerIndex];
        const uint32_t instructionCount = layer.header->instructionCount;
        auto& nodes = layerGraphNodes_[layerIndex];
        auto& inputs = layerGraphInputs_[layerIndex];
        auto& outputs = layerGraphOutputs_[layerIndex];
        nodes.resize(instructionCount);
        inputs.resize(Vixen::SVO::Recipe::SdfGraphInputCapacityFor(instructionCount));
        outputs.resize(Vixen::SVO::Recipe::SdfGraphOutputCapacityFor(instructionCount));

        Vixen::SVO::Recipe::SdfGraphBuffers buffers{
            std::span<Vixen::SVO::Recipe::SdfGraphNode>(nodes.data(), nodes.size()),
            std::span<Vixen::SVO::Recipe::SdfGraphInputSocket>(inputs.data(), inputs.size()),
            std::span<Vixen::SVO::Recipe::SdfGraphOutputSocket>(outputs.data(), outputs.size())};
        auto& graph = layerGraphs_[layerIndex];
        Vixen::SVO::Recipe::ClearSdfGraphDiagnostic(graph.diagnostic);
        graph.raw = !Vixen::SVO::Recipe::DeriveSdfGraph(
            std::span<const SdfInstruction>(layer.instructions, instructionCount), buffers,
            graph.view, graph.diagnostic);
    }
}

std::vector<int> EditorDocumentModel::NodeDepths(const LayerGraph& graph) {
    std::vector<int> depths;
    depths.reserve(graph.view.nodeCount);
    int open = 0;
    for (uint32_t n = 0; n < graph.view.nodeCount; ++n) {
        const auto& info = *graph.view.nodes[n].opcodeInfo;
        open -= info.positionPop;
        depths.push_back(open);
        open += info.positionPush;
    }
    return depths;
}

std::vector<EditorDocumentModel::WrapChoice> EditorDocumentModel::WrapChoices(uint32_t layerIndex) const {
    std::vector<WrapChoice> choices;
    DocumentDiagnostic ignored;
    const LayerGraph* graph = GetLayerGraph(layerIndex, ignored);
    if (graph == nullptr || graph->raw) return choices;
    const auto& layer = view_.layers[layerIndex];
    const std::span<const SdfInstruction> program(layer.instructions, layer.header->instructionCount);
    // The whole shape is wrapped. A shorter range could close the layer's own Transform early and move the shapes
    // after it. The material pair stays outside, because a layer's material is its last instruction.
    uint32_t end = graph->view.nodeCount;
    while (end > 0u && (graph->view.nodes[end - 1u].opcode == static_cast<uint8_t>(SdfOpCode::Attach) ||
                        graph->view.nodes[end - 1u].opcode == static_cast<uint8_t>(SdfOpCode::MaterialRef))) --end;
    if (end == 0u) return choices;
    std::vector<SdfInstruction> candidate(program.size() + 2u);
    for (const auto& info : Vixen::SVO::Recipe::SdfOpInfoTable) {
        if (info.opensDomainFrame == 0u) continue;
        uint32_t candidateCount = 0u;
        Vixen::SVO::Recipe::SdfGraphDiagnostic refused{};
        if (Vixen::SVO::Recipe::WrapInDomain(
                program, graph->view.nodes[0].instructionIndex, graph->view.nodes[end - 1u].instructionIndex, info.opcode,
                std::span<SdfInstruction>(candidate.data(), candidate.size()), candidateCount, refused))
            choices.push_back({0u, end - 1u, info.name});
    }
    return choices;
}

const LayerGraph* EditorDocumentModel::GetLayerGraph(uint32_t index,
                                                     DocumentDiagnostic& diagnostic) const {
    diagnostic.Clear();
    if (index >= LayerCount()) {
        diagnostic = {DocumentDiagnosticCode::InvalidLayerIndex,
                      "layer index " + std::to_string(index) + " is outside the document"};
        return nullptr;
    }
    return &layerGraphs_[index];
}

bool EditorDocumentModel::SetNodeArgument(uint32_t layerIndex, uint32_t nodeIndex,
                                          std::string_view argumentName,
                                          const std::array<float, 4>& value,
                                          DocumentDiagnostic& diagnostic) {
    diagnostic.Clear();
    const LayerGraph* graph = GetLayerGraph(layerIndex, diagnostic);
    if (graph == nullptr) return false;
    auto reject = [&](const Vixen::SVO::Recipe::SdfGraphDiagnostic& graphDiagnostic) {
        diagnostic = {DocumentDiagnosticCode::InvalidGraphEdit,
                      "generated graph diagnostic: " + GraphDiagnosticMessage(graphDiagnostic)};
        return false;
    };
    // A VDC1 authored set node has its external ports in the document wire table, not as
    // explicit ReadPort instructions.  It is intentionally renderable and flattenable, but
    // DeriveSdfGraph reports the one-instruction value stack as raw.  Keep the edit seam usable
    // for this authored form by targeting its instruction directly; generated graph programs
    // continue through the stricter graph path below.
    const bool authoredSetNode = graph->raw &&
        graph->diagnostic.code == Vixen::SVO::Recipe::SdfGraphDiagnosticCode::ValueStackLeftover &&
        nodeIndex < view_.layers[layerIndex].header->instructionCount &&
        (static_cast<SdfOpCode>(view_.layers[layerIndex].instructions[nodeIndex].opCode) ==
             SdfOpCode::SampleSurface ||
         static_cast<SdfOpCode>(view_.layers[layerIndex].instructions[nodeIndex].opCode) ==
             SdfOpCode::Instance);
    if (graph->raw && !authoredSetNode) return reject(graph->diagnostic);
    if (!authoredSetNode && nodeIndex >= graph->view.nodeCount) {
        Vixen::SVO::Recipe::SdfGraphDiagnostic invalid{};
        Vixen::SVO::Recipe::SetSdfGraphDiagnostic(
            invalid, Vixen::SVO::Recipe::SdfGraphDiagnosticCode::InvalidEdit, nodeIndex);
        return reject(invalid);
    }
    const auto* opcodeInfo = authoredSetNode
        ? Vixen::SVO::Recipe::FindSdfOpInfo(
              static_cast<SdfOpCode>(view_.layers[layerIndex].instructions[nodeIndex].opCode))
        : graph->view.nodes[nodeIndex].opcodeInfo;
    const uint32_t instructionIndex = authoredSetNode ? nodeIndex : graph->view.nodes[nodeIndex].instructionIndex;
    std::string_view catalogueName = argumentName;
    uint32_t componentOnly = 4u;
    if (argumentName.size() > 2u && argumentName[argumentName.size() - 2u] == '.') {
        const char component = argumentName.back();
        if (component == 'x' || component == 'y' || component == 'z' || component == 'w') {
            componentOnly = static_cast<uint32_t>(component == 'x' ? 0u : component == 'y' ? 1u : component == 'z' ? 2u : 3u);
            catalogueName = argumentName.substr(0, argumentName.size() - 2u);
        }
    }
    const auto* argument = [&]() -> const Vixen::SVO::Recipe::SdfOpArgument* {
        const auto* args = Vixen::SVO::Recipe::SdfOpArguments(*opcodeInfo);
        for (uint32_t i = 0; i < opcodeInfo->argumentCount; ++i) {
            if (args[i].source == Vixen::SVO::Recipe::SdfArgumentSource::InstructionData &&
                catalogueName == args[i].name) {
                return &args[i];
            }
        }
        return nullptr;
    }();
    if (argument == nullptr || argument->width == 0u || argument->width > 4u) {
        diagnostic = {DocumentDiagnosticCode::FieldNotEditable,
                      "node " + std::to_string(nodeIndex) + " has no editable argument '" +
                          std::string(argumentName) + "'"};
        return false;
    }
    if (componentOnly < argument->width && !std::isfinite(value[componentOnly])) {
        diagnostic = {DocumentDiagnosticCode::InvalidPrimitiveField,
                      "node argument '" + std::string(argumentName) + "' must be finite"};
        return false;
    }
    for (uint32_t component = 0; component < argument->width && componentOnly == 4u; ++component) {
        if (!std::isfinite(value[component])) {
            diagnostic = {DocumentDiagnosticCode::InvalidPrimitiveField,
                          "node argument '" + std::string(argumentName) + "' must be finite"};
            return false;
        }
    }

    auto layers = CopyLayers();
    auto& program = layers[layerIndex].program;
    if (instructionIndex >= program.size()) {
        Vixen::SVO::Recipe::SdfGraphDiagnostic invalid{};
        Vixen::SVO::Recipe::SetSdfGraphDiagnostic(
            invalid, Vixen::SVO::Recipe::SdfGraphDiagnosticCode::InvalidEdit, instructionIndex);
        return reject(invalid);
    }
    if (componentOnly < argument->width) {
        program[instructionIndex].data[argument->offset + static_cast<int16_t>(componentOnly)] = value[componentOnly];
    } else {
        for (uint32_t component = 0; component < argument->width; ++component) {
            program[instructionIndex].data[argument->offset + static_cast<int16_t>(component)] = value[component];
        }
    }
    if (!authoredSetNode) {
        Vixen::SVO::Recipe::SdfGraphDiagnostic graphDiagnostic{};
        if (!Vixen::SVO::Recipe::ValidateSdfGraphProgram(
                std::span<const SdfInstruction>(program.data(), program.size()), graphDiagnostic)) {
            return reject(graphDiagnostic);
        }
    }
    return Rebuild(std::move(layers), CopyParameters(), enabledMask_, diagnostic);
}

bool EditorDocumentModel::HasSameSource(const EditorDocumentModel& other) const {
    const auto* mine = view_.edit.sourceHash;
    const auto* theirs = other.view_.edit.sourceHash;
    return mine != nullptr && theirs != nullptr &&
           std::equal(mine, mine + Yeroket::Sdf::Generated::kVoxelDocSourceHashBytes, theirs);
}

void EditorDocumentModel::AdoptSourceHash(const EditorDocumentModel& saved) {
    if (view_.edit.sourceHash == nullptr || saved.view_.edit.sourceHash == nullptr) return;
    const auto adopt = [&](std::vector<uint8_t>& bytes, const uint8_t* hash) {
        std::copy_n(saved.view_.edit.sourceHash, Yeroket::Sdf::Generated::kVoxelDocSourceHashBytes,
                    bytes.begin() + (hash - bytes.data()));
    };
    adopt(rawBytes_, view_.edit.sourceHash);
    VoxelDocumentView savedView{};
    if (Yeroket::Sdf::Generated::ReadVoxelDocument(savedBytes_.data(), savedBytes_.size(), savedView) &&
        savedView.edit.sourceHash != nullptr) adopt(savedBytes_, savedView.edit.sourceHash);
}

bool EditorDocumentModel::RestoreLayerProgram(uint32_t index, const EditableDocumentLayer& before,
                                              DocumentDiagnostic& diagnostic) {
    diagnostic.Clear();
    if (index >= LayerCount()) {
        diagnostic = {DocumentDiagnosticCode::InvalidLayerIndex,
                      "layer index " + std::to_string(index) + " is outside the document"};
        return false;
    }
    auto layers = CopyLayers();
    layers[index].program = before.program;
    layers[index].instructionComments = before.instructionComments;
    return Rebuild(std::move(layers), CopyParameters(), enabledMask_, diagnostic);
}

bool EditorDocumentModel::InsertNodeAfter(uint32_t layerIndex, uint32_t nodeIndex,
                                          std::string_view opcode,
                                          DocumentDiagnostic& diagnostic) {
    diagnostic.Clear();
    const LayerGraph* graph = GetLayerGraph(layerIndex, diagnostic);
    if (graph == nullptr) return false;
    if (graph->raw) {
        diagnostic = {DocumentDiagnosticCode::InvalidGraphEdit,
                      "generated graph diagnostic: " + GraphDiagnosticMessage(graph->diagnostic)};
        return false;
    }
    Vixen::SVO::Recipe::SdfOpCode op{};
    if (!Vixen::SVO::Recipe::FindSdfOpCode(opcode, op)) {
        diagnostic = {DocumentDiagnosticCode::InvalidGraphEdit,
                      "generated graph diagnostic: unknown opcode '" + std::string(opcode) + "'"};
        return false;
    }
    if (nodeIndex >= graph->view.nodeCount) {
        diagnostic = {DocumentDiagnosticCode::InvalidGraphEdit,
                      "generated graph diagnostic: InvalidEdit at node " + std::to_string(nodeIndex)};
        return false;
    }
    const auto& source = view_.layers[layerIndex];
    const std::span<const SdfInstruction> program(source.instructions,
                                                   source.header->instructionCount);
    std::vector<SdfInstruction> candidate(program.size() + 1u);
    uint32_t candidateCount = 0u;
    Vixen::SVO::Recipe::SdfGraphDiagnostic graphDiagnostic{};
    if (!Vixen::SVO::Recipe::InsertNodeAfter(
            program, graph->view.nodes[nodeIndex].instructionIndex, static_cast<uint8_t>(op),
            std::span<SdfInstruction>(candidate.data(), candidate.size()), candidateCount,
            graphDiagnostic)) {
        diagnostic = {DocumentDiagnosticCode::InvalidGraphEdit,
                      "generated graph diagnostic: " + GraphDiagnosticMessage(graphDiagnostic)};
        return false;
    }
    candidate.resize(candidateCount);
    return SetLayerProgram(layerIndex, candidate, diagnostic);
}

bool EditorDocumentModel::RemoveNode(uint32_t layerIndex, uint32_t nodeIndex,
                                     DocumentDiagnostic& diagnostic) {
    diagnostic.Clear();
    const LayerGraph* graph = GetLayerGraph(layerIndex, diagnostic);
    if (graph == nullptr) return false;
    // DeriveSdfGraph retains ReadPort nodes before reporting the surrounding program's leftover
    // stack. Let removal validate the candidate in that partial view; empty/raw programs remain
    // rejected here.
    if (graph->raw && graph->view.nodeCount == 0u) {
        diagnostic = {DocumentDiagnosticCode::InvalidGraphEdit,
                      "generated graph diagnostic: " + GraphDiagnosticMessage(graph->diagnostic)};
        return false;
    }
    if (nodeIndex >= graph->view.nodeCount) {
        diagnostic = {DocumentDiagnosticCode::InvalidGraphEdit,
                      "generated graph diagnostic: InvalidEdit at node " + std::to_string(nodeIndex)};
        return false;
    }
    const auto& source = view_.layers[layerIndex];
    const std::span<const SdfInstruction> program(source.instructions,
                                                   source.header->instructionCount);
    std::vector<SdfInstruction> candidate(program.size() > 0u ? program.size() - 1u : 0u);
    uint32_t candidateCount = 0u;
    Vixen::SVO::Recipe::SdfGraphDiagnostic graphDiagnostic{};
    const uint32_t instructionIndex = graph->view.nodes[nodeIndex].instructionIndex;
    const bool removesPortRead = static_cast<SdfOpCode>(program[instructionIndex].opCode) == SdfOpCode::ReadPort;
    const bool removed = Vixen::SVO::Recipe::RemoveNode(
        program, instructionIndex, std::span<SdfInstruction>(candidate.data(), candidate.size()), candidateCount,
        graphDiagnostic);
    if (!removed && !removesPortRead) {
        diagnostic = {DocumentDiagnosticCode::InvalidGraphEdit,
                      "generated graph diagnostic: " + GraphDiagnosticMessage(graphDiagnostic)};
        return false;
    }
    candidate.resize(candidateCount);
    if (removesPortRead) {
        // Removing a read inside a generated Transform/RestorePos wrapper must keep the frame
        // balanced. Prefer the declared-default transport in place of the node; if the read was
        // an unwrapped stack term, the generated removal below may still produce the smaller valid
        // program.
        std::vector<SdfInstruction> fallback(program.begin(), program.end());
        fallback[instructionIndex] = {};
        fallback[instructionIndex].opCode =
            static_cast<uint8_t>(SdfOpCode::PushParam);
        Vixen::SVO::Recipe::SdfGraphDiagnostic fallbackDiagnostic{};
        if (Vixen::SVO::Recipe::ValidateSdfGraphProgram(
                std::span<const SdfInstruction>(fallback.data(), fallback.size()), fallbackDiagnostic)) {
            candidate = std::move(fallback);
            candidateCount = static_cast<uint32_t>(candidate.size());
        }
    }
    const auto savedWires = wires_;
    size_t removedWire = wires_.size();
    if (removesPortRead) {
        const float rawWire = program[graph->view.nodes[nodeIndex].instructionIndex].data[0];
        if (std::isfinite(rawWire) && rawWire >= 0.0f && std::floor(rawWire) == rawWire &&
            rawWire < static_cast<float>(wires_.size())) {
            removedWire = static_cast<size_t>(rawWire);
            wires_.erase(wires_.begin() + static_cast<std::ptrdiff_t>(removedWire));
        }
    }
    auto candidateLayers = CopyLayers();
    candidateLayers[layerIndex].program = std::move(candidate);
    auto& comments = candidateLayers[layerIndex].instructionComments;
    // A port read may be replaced instead of removed; its comment then stays with the replacement.
    if (candidateLayers[layerIndex].program.size() < comments.size()) comments.erase(comments.begin() + instructionIndex);
    if (removedWire != savedWires.size()) RewriteWireIndices(candidateLayers, removedWire);
    if (Rebuild(std::move(candidateLayers), CopyParameters(), enabledMask_, diagnostic)) return true;
    wires_ = savedWires;
    return false;
}

bool EditorDocumentModel::WrapNodes(uint32_t layerIndex, uint32_t firstNode, uint32_t lastNode,
                                    std::string_view domainOpcode,
                                    DocumentDiagnostic& diagnostic) {
    diagnostic.Clear();
    const LayerGraph* graph = GetLayerGraph(layerIndex, diagnostic);
    if (graph == nullptr) return false;
    if (graph->raw) {
        diagnostic = {DocumentDiagnosticCode::InvalidGraphEdit,
                      "generated graph diagnostic: " + GraphDiagnosticMessage(graph->diagnostic)};
        return false;
    }
    Vixen::SVO::Recipe::SdfOpCode op{};
    if (!Vixen::SVO::Recipe::FindSdfOpCode(domainOpcode, op)) {
        diagnostic = {DocumentDiagnosticCode::InvalidGraphEdit,
                      "generated graph diagnostic: unknown opcode '" + std::string(domainOpcode) + "'"};
        return false;
    }
    if (firstNode > lastNode || lastNode >= graph->view.nodeCount) {
        diagnostic = {DocumentDiagnosticCode::InvalidGraphEdit,
                      "generated graph diagnostic: InvalidEdit at node " + std::to_string(firstNode)};
        return false;
    }
    const auto& source = view_.layers[layerIndex];
    const std::span<const SdfInstruction> program(source.instructions,
                                                   source.header->instructionCount);
    std::vector<SdfInstruction> candidate(program.size() + 2u);
    uint32_t candidateCount = 0u;
    Vixen::SVO::Recipe::SdfGraphDiagnostic graphDiagnostic{};
    if (!Vixen::SVO::Recipe::WrapInDomain(
            program, graph->view.nodes[firstNode].instructionIndex,
            graph->view.nodes[lastNode].instructionIndex, static_cast<uint8_t>(op),
            std::span<SdfInstruction>(candidate.data(), candidate.size()), candidateCount,
            graphDiagnostic)) {
        diagnostic = {DocumentDiagnosticCode::InvalidGraphEdit,
                      "generated graph diagnostic: " + GraphDiagnosticMessage(graphDiagnostic)};
        return false;
    }
    candidate.resize(candidateCount);
    return SetLayerProgram(layerIndex, candidate, diagnostic);
}

std::string EditorDocumentModel::LayerName(uint32_t i) const {
    if (i >= LayerCount()) return {};
    const auto* header = view_.layers[i].header;
    // name is fixed uint8[32], UTF-8, NUL-padded.
    const char* bytes = reinterpret_cast<const char*>(header->nameBytes);
    size_t len = 0;
    while (len < sizeof(header->nameBytes) && bytes[len] != '\0') ++len;
    return std::string(bytes, len);
}

const char* EditorDocumentModel::OpName(uint8_t op) {
    const auto* entry = Vixen::SVO::Recipe::FindSdfLayerOp(op);
    return entry != nullptr ? entry->name : "unknown";
}

bool EditorDocumentModel::Flatten(std::vector<uint8_t>& outVrc1Blob,
                                  DocumentDiagnostic& diagnostic) const {
    return Flatten(outVrc1Blob, MaterialReferenceResolver{}, diagnostic);
}

bool EditorDocumentModel::Flatten(
    std::vector<uint8_t>& outVrc1Blob,
    const MaterialReferenceResolver& materialResolver,
    DocumentDiagnostic& diagnostic) const {
    diagnostic.Clear();
    std::vector<uint8_t> enabledOverride(LayerCount());
    if (!BuildEvaluationMask(enabledOverride, diagnostic)) return false;
    // The container holds one program and no copies of a set, so writing it would lose them without a word.
    for (uint32_t layerIndex = 0u; layerIndex < LayerCount(); ++layerIndex) {
        if (enabledOverride[layerIndex] == 0u || !PlacesCopies(view_.layers[layerIndex])) continue;
        diagnostic = {DocumentDiagnosticCode::FlattenError,
                      "layer '" + LayerName(layerIndex) + "' places copies of another layer, and the game cannot "
                      "show placed copies yet. Turn the layer off to export the recipe without them."};
        return false;
    }

    const DocumentBakeSnapshot snapshot = CaptureBakeSnapshot();
    Vixen::SVO::RecipeRegistry::RecipeEntry entry;
    uint32_t ignoredDefaultMaterial = 0u;
    if (!FlattenToRecipeEntry(entry, snapshot, RecipeReferenceResolver{}, materialResolver,
                              false, ignoredDefaultMaterial, diagnostic)) {
        return false;
    }
    // The preview entry keeps ReadParam dynamic so a parameter edit can update the viewport without
    // recompiling; the generated authoring flattener resolves the same scalar reads to PushParam bytes.
    if (!WriteOutParameterReads(entry, diagnostic)) return false;
    WriteDefaultMaterial(entry);
    using namespace Yeroket::Sdf::Generated;
    RecipeContainerHeader header{};
    header.magic = kRecipeContainerMagic;
    header.formatVersion = kRecipeContainerVersion;
    header.instructionCount = static_cast<uint32_t>(entry.bytecode.size());
    header.bakeResolution = entry.bakeResolution;
    header.bandVoxels = entry.bandVoxels;
    header.brickDepth = entry.brickDepth;
    outVrc1Blob.resize(sizeof(header) + entry.bytecode.size() * sizeof(SdfInstruction));
    std::memcpy(outVrc1Blob.data(), &header, sizeof(header));
    if (!entry.bytecode.empty()) {
        std::memcpy(outVrc1Blob.data() + sizeof(header), entry.bytecode.data(),
                    entry.bytecode.size() * sizeof(SdfInstruction));
    }
    return true;
}

bool EditorDocumentModel::FlattenToRecipeEntry(
    Vixen::SVO::RecipeRegistry::RecipeEntry& outEntry,
    DocumentDiagnostic& diagnostic) const {
    return FlattenToRecipeEntry(outEntry, CaptureBakeSnapshot(), diagnostic);
}

bool EditorDocumentModel::FlattenToRecipeEntry(
    Vixen::SVO::RecipeRegistry::RecipeEntry& outEntry,
    const DocumentBakeSnapshot& snapshot,
    DocumentDiagnostic& diagnostic) const {
    return FlattenToRecipeEntry(outEntry, snapshot, RecipeReferenceResolver{}, false, diagnostic);
}

bool EditorDocumentModel::FlattenToRecipeEntry(
    Vixen::SVO::RecipeRegistry::RecipeEntry& outEntry,
    const DocumentBakeSnapshot& snapshot,
    const RecipeReferenceResolver& resolver,
    bool skipUnresolvedReferences,
    DocumentDiagnostic& diagnostic) const {
    return FlattenToRecipeEntry(outEntry, snapshot, resolver, MaterialReferenceResolver{},
                                skipUnresolvedReferences, diagnostic);
}

bool EditorDocumentModel::FlattenToRecipeEntry(
    Vixen::SVO::RecipeRegistry::RecipeEntry& outEntry,
    const DocumentBakeSnapshot& snapshot,
    const RecipeReferenceResolver& recipeResolver,
    const MaterialReferenceResolver& materialResolver,
    bool skipUnresolvedReferences,
    DocumentDiagnostic& diagnostic) const {
    uint32_t ignoredDefaultMaterial = 0u;
    return FlattenToRecipeEntry(outEntry, snapshot, recipeResolver, materialResolver,
                                skipUnresolvedReferences, ignoredDefaultMaterial, diagnostic);
}

bool EditorDocumentModel::FlattenToRecipeEntry(
    Vixen::SVO::RecipeRegistry::RecipeEntry& outEntry,
    const DocumentBakeSnapshot& snapshot,
    const RecipeReferenceResolver& recipeResolver,
    const MaterialReferenceResolver& materialResolver,
    bool skipUnresolvedReferences,
    uint32_t& documentDefaultMaterial,
    DocumentDiagnostic& diagnostic) const {
    using Yeroket::Sdf::Generated::SdfInstruction;
    using Vixen::SVO::Recipe::SdfOpCode;

    diagnostic.Clear();
    documentDefaultMaterial = 0u;
    if (!defaultMaterial_.empty()) {
        if (!materialResolver || !materialResolver(defaultMaterial_, documentDefaultMaterial)) {
            diagnostic = {DocumentDiagnosticCode::FlattenError,
                          "unknown document default material '" + defaultMaterial_ + "'"};
            return false;
        }
    }
    if (snapshot.revision != revision_) {
        diagnostic = {DocumentDiagnosticCode::StaleBakeSnapshot,
                      "bake snapshot revision does not match the accepted document revision"};
        return false;
    }
    std::vector<uint8_t> enabledOverride(LayerCount());
    if (!BuildEvaluationMask(enabledOverride, diagnostic)) return false;

    std::function<bool(uint32_t, std::vector<SdfInstruction>&, std::vector<uint32_t>&)> expandLayer;
    expandLayer = [&](uint32_t layerIndex, std::vector<SdfInstruction>& output,
                      std::vector<uint32_t>& path) -> bool {
        if (std::find(path.begin(), path.end(), layerIndex) != path.end()) {
            diagnostic = {DocumentDiagnosticCode::InvalidWire,
                          "layer-port wire cycle while flattening layer " +
                              std::to_string(LayerId(layerIndex))};
            return false;
        }
        path.push_back(layerIndex);
        const auto& source = view_.layers[layerIndex];
        for (uint32_t instructionIndex = 0; instructionIndex < source.header->instructionCount;
             ++instructionIndex) {
            const SdfInstruction& instruction = source.instructions[instructionIndex];
            if (static_cast<SdfOpCode>(instruction.opCode) != SdfOpCode::ReadPort) {
                output.push_back(instruction);
                continue;
            }
            const float rawWire = instruction.data[0];
            if (!std::isfinite(rawWire) || rawWire < 0.0f || std::floor(rawWire) != rawWire ||
                rawWire >= static_cast<float>(wires_.size())) {
                diagnostic = {DocumentDiagnosticCode::InvalidWire,
                              "ReadPort at layer " + std::to_string(LayerId(layerIndex)) +
                                  " names an invalid wire"};
                path.pop_back();
                return false;
            }
            const LayerWire& wire = wires_[static_cast<size_t>(rawWire)];
            uint32_t sourceIndex = 0u;
            if (!LayerIndexForId(wire.sourceLayerId, sourceIndex) || enabledOverride[sourceIndex] == 0u) {
                // The generated default transport is PushParam. A wire does not store a sampled
                // value; zero is the neutral fallback for an unbound Field read and the located
                // warning remains available through LayerWarnings().
                SdfInstruction fallback{};
                fallback.opCode = static_cast<uint8_t>(SdfOpCode::PushParam);
                fallback.data[0] = 0.0f;
                output.push_back(fallback);
                continue;
            }
            std::vector<SdfInstruction> sourceProgram;
            if (!expandLayer(sourceIndex, sourceProgram, path)) {
                path.pop_back();
                return false;
            }
            output.insert(output.end(), sourceProgram.begin(), sourceProgram.end());
        }
        path.pop_back();
        return true;
    };

    const auto findWireSource = [&](uint32_t readerLayerId, std::string_view input,
                                    uint32_t& sourceIndex) -> bool {
        for (const auto& wire : wires_) {
            if (wire.readerLayerId != readerLayerId || wire.input != input) continue;
            if (!LayerIndexForId(wire.sourceLayerId, sourceIndex)) return false;
            return enabledOverride[sourceIndex] != 0u;
        }
        return false;
    };

    // Turns the document's reference indexes in one layer's program into the ids the resolvers give.
    const auto resolveReferences = [&](uint32_t layerIndex, std::vector<SdfInstruction>& program,
                                       bool& skipLayer) -> bool {
        if (view_.header.formatVersion < kVdc1ReferenceVersion) return true;
        for (uint32_t instructionIndex = 0; instructionIndex < program.size(); ++instructionIndex) {
            auto& instruction = program[instructionIndex];
            const SdfOpCode opcode = static_cast<SdfOpCode>(instruction.opCode);
            if (opcode != SdfOpCode::InvokeRecipe && opcode != SdfOpCode::MaterialRef) continue;
            const float rawIndex = instruction.data[0];
            if (!std::isfinite(rawIndex) || rawIndex < 0.0f ||
                rawIndex >= static_cast<float>(std::numeric_limits<uint32_t>::max()) ||
                std::floor(rawIndex) != rawIndex ||
                static_cast<uint32_t>(rawIndex) >= references_.size()) {
                diagnostic = {DocumentDiagnosticCode::FlattenError,
                              "layer " + std::to_string(layerIndex) + " instruction " +
                                  std::to_string(instructionIndex) + ": invalid reference index"};
                return false;
            }
            const std::string& reference = references_[static_cast<uint32_t>(rawIndex)];
            uint32_t resolvedId = 0u;
            const bool resolved = opcode == SdfOpCode::InvokeRecipe
                ? (recipeResolver && recipeResolver(reference, resolvedId))
                : (materialResolver && materialResolver(reference, resolvedId));
            if (!resolved) {
                uint32_t recipeTableIndex = 0u;
                if (opcode == SdfOpCode::InvokeRecipe && skipUnresolvedReferences &&
                    IsRecipeInstruction(program, recipeTableIndex)) {
                    diagnostic = {DocumentDiagnosticCode::FlattenError,
                                  "layer " + std::to_string(layerIndex) + ": recipe '" + reference +
                                      "' is inert until its pack is available"};
                    skipLayer = true;
                    break;
                }
                diagnostic = {DocumentDiagnosticCode::FlattenError,
                              "layer " + std::to_string(layerIndex) + " instruction " +
                                  std::to_string(instructionIndex) + ": unknown " +
                                  (opcode == SdfOpCode::MaterialRef ? "material '" : "recipe '") +
                                  reference + "'"};
                return false;
            }
            instruction.data[0] = static_cast<float>(resolvedId);
            if (static_cast<double>(instruction.data[0]) != static_cast<double>(resolvedId)) {
                diagnostic = {DocumentDiagnosticCode::FlattenError,
                              "layer " + std::to_string(layerIndex) + ": '" + reference + "' has the number " +
                                  std::to_string(resolvedId) + ", which a program cannot hold exactly"};
                return false;
            }
        }
        return true;
    };

    // A set consumer is authored as a layer-port graph. Build the generated plan's consumer view
    // from its wired source/element layers and evaluate it into the workspace's generated set
    // layout. The expanded copies are retained separately on RecipeEntry; do not splice them into the
    // ordinary field bytecode as well.
    auto expandSetConsumer = [&](uint32_t layerIndex, std::vector<SdfInstruction>& copies) -> bool {
        const auto& consumerLayer = view_.layers[layerIndex];

        uint32_t setIndex = 0u;
        uint32_t surfaceIndex = 0u;
        uint32_t elementIndex = 0u;
        if (!findWireSource(LayerId(layerIndex), "at", setIndex) || view_.layers[setIndex].header->op != 4u) {
            diagnostic = {DocumentDiagnosticCode::FlattenError,
                          "an Instance consumer needs an enabled Provide set layer"};
            return false;
        }
        if (!findWireSource(LayerId(layerIndex), "element", elementIndex) ||
            view_.layers[elementIndex].header->op != 4u) {
            diagnostic = {DocumentDiagnosticCode::FlattenError,
                          "Instance must reference an enabled Provide element layer by stable layer id"};
            return false;
        }
        if (!findWireSource(LayerId(setIndex), "surface", surfaceIndex)) {
            diagnostic = {DocumentDiagnosticCode::FlattenError,
                          "set producer has no enabled surface source"};
            return false;
        }

        std::vector<SdfInstruction> surfaceProgram;
        std::vector<uint32_t> surfacePath;
        if (!expandLayer(surfaceIndex, surfaceProgram, surfacePath)) return false;
        std::vector<SdfInstruction> sampleProgram;
        std::vector<uint32_t> samplePath;
        if (!expandLayer(setIndex, sampleProgram, samplePath)) return false;

        const auto isSample = [](const auto& instruction) {
            return static_cast<SdfOpCode>(instruction.opCode) == SdfOpCode::SampleSurface;
        };
        const auto sampleIt = std::find_if(sampleProgram.begin(), sampleProgram.end(), isSample);
        if (std::count_if(sampleProgram.begin(), sampleProgram.end(), isSample) != 1) {
            diagnostic = {DocumentDiagnosticCode::FlattenError,
                          "the selected Provide plan source must contain exactly one SampleSurface"};
            return false;
        }
        std::vector<SdfInstruction> elementProgram;
        std::vector<uint32_t> elementPath;
        if (!expandLayer(elementIndex, elementProgram, elementPath)) return false;
        if (elementProgram.empty()) {
            diagnostic = {DocumentDiagnosticCode::FlattenError,
                          "Instance element Provide layer has no field instructions"};
            return false;
        }
        bool unresolvedRecipe = false;
        if (!resolveReferences(elementIndex, elementProgram, unresolvedRecipe)) return false;

        SdfInstruction instance = consumerLayer.instructions[0];
        instance.data[2] = static_cast<float>(surfaceProgram.size() + 1u);
        instance.data[3] = static_cast<float>(elementProgram.size());
        std::vector<SdfInstruction> consumer;
        consumer.reserve(surfaceProgram.size() + 1u + elementProgram.size() + 1u);
        consumer.insert(consumer.end(), surfaceProgram.begin(), surfaceProgram.end());
        consumer.push_back(*sampleIt);
        consumer.insert(consumer.end(), elementProgram.begin(), elementProgram.end());
        consumer.push_back(instance);

        // The set producer is flattened while the document preview bounds are being derived.
        // Calling DerivePreviewBounds here would re-enter FlattenToRecipeEntry through the same
        // Instance layer and recurse until the stack is exhausted. The surface program is already
        // expanded above, so derive the sampling envelope directly from that source instead.
        std::array<float, 3> center{};
        float radius = 0.0f;
        Vixen::SVO::RecipeRegistry::RecipeEntry surfaceEntry;
        surfaceEntry.bytecode = surfaceProgram;
        DeriveBoundsOf(surfaceEntry, center, radius);
        const std::array<float, 3> boundsMin{
            center[0] - radius, center[1] - radius, center[2] - radius};
        const std::array<float, 3> boundsMax{
            center[0] + radius, center[1] + radius, center[2] + radius};
        if (!planWorkspace_) {
            planWorkspace_ = std::make_unique<Vixen::SVO::Recipe::RecipePlanWorkspace>(serviceApis_);
        }
        auto expanded = planWorkspace_->EvaluateAndExpand(
            consumer, LayerName(setIndex), LayerName(elementIndex), consumerLayer.header->op,
            consumerLayer.header->blendRadius, surfaceProgram,
            std::span<const float>(snapshot.parameterValues.data(), snapshot.parameterValues.size()),
            boundsMin, boundsMax);
        if (!expanded.valid()) {
            diagnostic = {DocumentDiagnosticCode::FlattenError,
                          expanded.diagnostic.empty() ? "set consumer evaluation failed" : expanded.diagnostic};
            return false;
        }
        planPreviewStats_.setLayerId = LayerId(setIndex);
        planPreviewStats_.capacityClass = expanded.capacityClass;
        planPreviewStats_.producerEvaluations = expanded.producerCount;
        planPreviewStats_.recomputeMs = expanded.recomputeMs;
        planPreviewStats_.revision = snapshot.revision;
        planPreviewStats_.valid = true;
        copies = std::move(expanded.tape);
        return true;
    };

    std::vector<SdfInstruction> instructions;
    std::vector<uint32_t> instructionLayers;
    uint32_t planConsumerLayer = std::numeric_limits<uint32_t>::max();
    std::vector<SdfInstruction> planProgram;
    for (uint32_t layerIndex = 0u; layerIndex < LayerCount(); ++layerIndex) {
        if (enabledOverride[layerIndex] == 0u) continue;
        if (!PlacesCopies(view_.layers[layerIndex])) continue;
        if (planConsumerLayer != std::numeric_limits<uint32_t>::max()) {
            diagnostic = {DocumentDiagnosticCode::FlattenError,
                          "multiple Instance consumers cannot be lowered into one recipe plan"};
            return false;
        }
        planConsumerLayer = layerIndex;
    }
    if (planConsumerLayer != std::numeric_limits<uint32_t>::max()) {
        const auto& consumer = view_.layers[planConsumerLayer];
        if (consumer.header->instructionCount != 1u ||
            static_cast<SdfOpCode>(consumer.instructions[0].opCode) != SdfOpCode::Instance) {
            diagnostic = {DocumentDiagnosticCode::FlattenError,
                          "an Instance consumer must be the only instruction on its layer"};
            return false;
        }
        if (!expandSetConsumer(planConsumerLayer, planProgram)) return false;
    }
    int sp = 0;
    int psp = 0;
    bool haveBase = false;
    for (uint32_t layerIndex = 0; layerIndex < LayerCount(); ++layerIndex) {
        if (enabledOverride[layerIndex] == 0) continue;
        const auto& layer = view_.layers[layerIndex];
        if (layer.header->op == 4u) continue;  // Provide is a readable source, never a spine term.
        const uint32_t count = layer.header->instructionCount;
        std::vector<SdfInstruction> layerProgram(layer.instructions, layer.instructions + count);
        std::vector<SdfInstruction> expandedProgram;
        std::vector<uint32_t> path;
        if (v5FeaturesUsed_ && !expandLayer(layerIndex, expandedProgram, path)) return false;
        if (v5FeaturesUsed_) layerProgram = std::move(expandedProgram);
        // The plan-aware shader combines the generated plan with the ordinary field result using
        // planLayerOp. Keeping the consumer out of bytecode avoids baking that same geometry twice.
        if (v5FeaturesUsed_ && layerIndex == planConsumerLayer) continue;
        // SampleSurface is a set producer, not a field-spine instruction. During graph authoring
        // the node can exist for a few dispatches before Provide is toggled; keep that located
        // incomplete state evaluable instead of leaking SampleSurface into the GLSL field splice.
        // A neutral value lets the author finish wiring the node without a shader/compiler error.
        if (std::any_of(layerProgram.begin(), layerProgram.end(), [](const auto& instruction) {
                return static_cast<SdfOpCode>(instruction.opCode) == SdfOpCode::SampleSurface;
            })) {
            if (layer.header->op != 4u) {
                SdfInstruction neutral{};
                neutral.opCode = static_cast<uint8_t>(SdfOpCode::PushParam);
                layerProgram.assign(1u, neutral);
            }
        }
        bool skipLayer = false;
        if (!resolveReferences(layerIndex, layerProgram, skipLayer)) return false;
        if (skipLayer) continue;
        std::string error;
        if (!Vixen::SVO::GeneratedRecipePipelineDetail::ValidateProgram(
                layerProgram.data(), static_cast<uint32_t>(layerProgram.size()), sp, psp, error)) {
            diagnostic = {DocumentDiagnosticCode::FlattenError, std::move(error)};
            return false;
        }
        if (!haveBase) {
            instructions.insert(instructions.end(), layerProgram.begin(), layerProgram.end());
            instructionLayers.insert(instructionLayers.end(), layerProgram.size(), layerIndex);
            haveBase = true;
            continue;
        }

        SdfOpCode combineOpcode{};
        if (!Vixen::SVO::GeneratedRecipePipelineDetail::LayerCombineOpcode(
                layer.header->op, combineOpcode)) {
            diagnostic = {
                DocumentDiagnosticCode::FlattenError,
                "unknown layer op " + std::to_string(layer.header->op) +
                    " on layer index " + std::to_string(layerIndex)};
            return false;
        }
        instructions.insert(instructions.end(), layerProgram.begin(), layerProgram.end());
        instructionLayers.insert(instructionLayers.end(), layerProgram.size(), layerIndex);
        SdfInstruction combine{};
        combine.opCode = static_cast<uint8_t>(combineOpcode);
        combine.inputMask = 3;
        combine.data[2] = layer.header->blendRadius;
        if (!Vixen::SVO::GeneratedRecipePipelineDetail::ValidateProgram(
                &combine, 1, sp, psp, error)) {
            diagnostic = {DocumentDiagnosticCode::FlattenError, std::move(error)};
            return false;
        }
        instructions.push_back(combine);
        instructionLayers.push_back(layerIndex);
    }
    if (!haveBase) {
        diagnostic = {DocumentDiagnosticCode::FlattenError,
                      "zero enabled layers — nothing to render"};
        return false;
    }

    outEntry = Vixen::SVO::RecipeRegistry::RecipeEntry{};
    outEntry.bytecode = std::move(instructions);
    if (planConsumerLayer != std::numeric_limits<uint32_t>::max()) {
        outEntry.planProgram = std::move(planProgram);
        outEntry.planLayerOp = view_.layers[planConsumerLayer].header->op;
        outEntry.planBlendRadius = view_.layers[planConsumerLayer].header->blendRadius;
    }
    outEntry.parameterValues.assign(snapshot.parameterValues.begin(),
                                    snapshot.parameterValues.end());
    outEntry.defaultMaterialId = documentDefaultMaterial;
    outEntry.bakeResolution = 64u;
    outEntry.bandVoxels = 2.5f;
    outEntry.brickDepth = 3u;
    return true;
}

bool EditorDocumentModel::Serialize(std::vector<uint8_t>& bytes,
                                    DocumentDiagnostic& diagnostic) const {
    using namespace Yeroket::Sdf::Generated;

    diagnostic.Clear();
    if (!serializationDirty_ && !rawBytes_.empty()) {
        bytes = rawBytes_;
        return true;
    }
    std::vector<VoxelDocLayerHeader> headers(LayerCount());
    std::vector<VoxelDocLayerWrite> writes(LayerCount());
    for (uint32_t i = 0; i < LayerCount(); ++i) {
        headers[i] = *view_.layers[i].header;
        headers[i].enabled = static_cast<uint8_t>((enabledMask_ >> i) & 1u);
        writes[i].header = headers[i];
        writes[i].instructions = view_.layers[i].instructions;
    }
    const std::span<const VoxelDocParameterHeader> parameters(view_.parameters, ParameterCount());
    const auto referenceRows = CopyReferences();
    const auto defaultReference = std::find(references_.begin(), references_.end(), defaultMaterial_);
    const uint32_t defaultMaterialReference = defaultMaterial_.empty()
        ? 0u
        : (defaultReference == references_.end()
               ? 0u
               : static_cast<uint32_t>(defaultReference - references_.begin()) + 1u);
    std::vector<VoxelDocWire> wireRows(wires_.size());
    for (size_t i = 0; i < wires_.size(); ++i) {
        wireRows[i].readerLayerId = wires_[i].readerLayerId;
        wireRows[i].sourceLayerId = wires_[i].sourceLayerId;
        wireRows[i].type = static_cast<uint8_t>(wires_[i].type);
        EncodeFixedText(wires_[i].input, wireRows[i].input);
        EncodeFixedText(wires_[i].output, wireRows[i].output);
    }
    const auto bindingRows = CopyBindings();
    // The id that the text of this document gives its next layer. nextLayerId_ also counts the ids that this
    // session gave to layers that are gone again, which is no difference between two documents.
    const uint32_t nextFreeId = layerIds_.empty() ? 1u : *std::max_element(layerIds_.begin(), layerIds_.end()) + 1u;

    size_t required = 0;
    if (v5FeaturesUsed_) {
        WriteVoxelDocumentV5(view_.channels, view_.header.channelCount,
                             parameters.data(), static_cast<uint32_t>(parameters.size()),
                             writes.data(), LayerCount(),
                             referenceRows.data(), static_cast<uint32_t>(referenceRows.size()),
                             nextFreeId, layerIds_.data(), static_cast<uint32_t>(layerIds_.size()),
                             wireRows.data(), static_cast<uint32_t>(wireRows.size()),
                             bindingRows.data(), static_cast<uint32_t>(bindingRows.size()),
                             defaultMaterialReference, 0u, 0u,
                             nullptr, 0, required, authoredFormatVersion_);
    } else {
        WriteVoxelDocument(view_.channels, view_.header.channelCount,
                           parameters.data(), static_cast<uint32_t>(parameters.size()),
                           writes.data(), LayerCount(),
                           referenceRows.data(), static_cast<uint32_t>(referenceRows.size()),
                           majorMaterialId_, minorMaterialId_, majorMaterialPercent_,
                           nullptr, 0, required, authoredFormatVersion_);
    }
    bytes.assign(required, 0u);
    size_t written = 0;
    const bool wrote = v5FeaturesUsed_
        ? WriteVoxelDocumentV5(view_.channels, view_.header.channelCount,
                               parameters.data(), static_cast<uint32_t>(parameters.size()),
                               writes.data(), LayerCount(),
                               referenceRows.data(), static_cast<uint32_t>(referenceRows.size()),
                               nextFreeId, layerIds_.data(), static_cast<uint32_t>(layerIds_.size()),
                               wireRows.data(), static_cast<uint32_t>(wireRows.size()),
                               bindingRows.data(), static_cast<uint32_t>(bindingRows.size()),
                               defaultMaterialReference, 0u, 0u,
                               bytes.data(), bytes.size(), written, authoredFormatVersion_)
        : WriteVoxelDocument(view_.channels, view_.header.channelCount,
                             parameters.data(), static_cast<uint32_t>(parameters.size()),
                             writes.data(), LayerCount(),
                             referenceRows.data(), static_cast<uint32_t>(referenceRows.size()),
                             majorMaterialId_, minorMaterialId_, majorMaterialPercent_,
                             bytes.data(), bytes.size(), written, authoredFormatVersion_);
    if (!wrote) {
        diagnostic = {DocumentDiagnosticCode::WriteError,
                      v5FeaturesUsed_ ? "WriteVoxelDocumentV5 failed sizing/writing the document"
                                     : "WriteVoxelDocument failed sizing/writing the document"};
        return false;
    }
    bytes.resize(written);
    // Every edit that touches a comment's element rebuilds, so the accepted section is current.
    return AppendEditSection(CopyLayers(), CopyParameters(), bytes, diagnostic);
}

bool EditorDocumentModel::Save(const std::string& outPath,
                               DocumentDiagnostic& diagnostic) const {
    std::vector<uint8_t> bytes;
    if (!Serialize(bytes, diagnostic)) return false;

    std::ofstream file(outPath, std::ios::binary | std::ios::trunc);
    if (!file) {
        diagnostic = {DocumentDiagnosticCode::IoError, "cannot open output path: " + outPath};
        return false;
    }
    file.write(reinterpret_cast<const char*>(bytes.data()),
               static_cast<std::streamsize>(bytes.size()));
    if (!file.good()) {
        diagnostic = {DocumentDiagnosticCode::IoError, "failed writing output path: " + outPath};
        return false;
    }
    return true;
}

bool WriteOutRecipeCalls(Vixen::SVO::RecipeRegistry::RecipeEntry& entry, const Vixen::SVO::RecipeRegistry& callees,
                         DocumentDiagnostic& diagnostic) {
    bool calls = false;
    bool placesCopies = !entry.planProgram.empty();
    for (const auto* program : {&entry.bytecode, &entry.planProgram}) {
        for (const auto& instruction : *program) {
            if (static_cast<SdfOpCode>(instruction.opCode) != SdfOpCode::InvokeRecipe) continue;
            calls = true;
            const auto* callee = callees.Get(static_cast<uint32_t>(instruction.data[0]));
            if (callee != nullptr && !callee->planProgram.empty()) placesCopies = true;
        }
    }
    if (!calls) return true;
    if (placesCopies) {
        // The same refusal as in the pack build: a set operation names the start and length of the programs it reads.
        diagnostic = {DocumentDiagnosticCode::FlattenError,
                      "the recipe invokes another recipe, and one of the two places copies of a layer; a recipe cannot "
                      "hold both yet. Fix: write the invoked shapes into this recipe, or turn the layer with the copies off"};
        return false;
    }
    std::vector<SdfInstruction> writtenOut;
    std::string error;
    if (!Vixen::SVO::UnrollRecipeInstructions(entry.bytecode.data(), static_cast<uint32_t>(entry.bytecode.size()),
                                              callees, writtenOut, error)) {
        diagnostic = {DocumentDiagnosticCode::FlattenError, std::move(error)};
        return false;
    }
    entry.bytecode = std::move(writtenOut);
    return true;
}

bool WriteOutParameterReads(Vixen::SVO::RecipeRegistry::RecipeEntry& entry, DocumentDiagnostic& diagnostic) {
    for (auto& instruction : entry.bytecode) {
        const auto op = static_cast<SdfOpCode>(instruction.opCode);
        if (op == SdfOpCode::ReadParamFloat3 || op == SdfOpCode::ReadParamU32 || op == SdfOpCode::ReadParamQ16) {
            diagnostic = {DocumentDiagnosticCode::FlattenError,
                          "the recipe reads a vector, whole or fixed-point parameter, and an exported or called recipe can "
                          "only hold single values. Use a ReadParam node for each value."};
            return false;
        }
        if (op != SdfOpCode::ReadParam) continue;
        const float rawSlot = instruction.data[0];
        if (!std::isfinite(rawSlot) || rawSlot < 0.0f || std::floor(rawSlot) != rawSlot ||
            rawSlot >= static_cast<float>(entry.parameterValues.size())) {
            diagnostic = {DocumentDiagnosticCode::FlattenError,
                          "ReadParam export slot is outside the document parameter table"};
            return false;
        }
        instruction = {};
        instruction.opCode = static_cast<uint8_t>(SdfOpCode::PushParam);
        instruction.data[0] = entry.parameterValues[static_cast<size_t>(rawSlot)];
    }
    return true;
}

void WriteDefaultMaterial(Vixen::SVO::RecipeRegistry::RecipeEntry& entry) {
    const auto find = [](const std::vector<SdfInstruction>& program, SdfOpCode op) {
        return std::find_if(program.begin(), program.end(), [op](const SdfInstruction& instruction) {
            return static_cast<SdfOpCode>(instruction.opCode) == op;
        }) - program.begin();
    };
    const auto missing = [&](const std::vector<SdfInstruction>& program) {
        return find(program, SdfOpCode::Attach) == static_cast<std::ptrdiff_t>(program.size());
    };
    if (entry.defaultMaterialId == Vixen::SVO::kMaterialRefNone || !missing(entry.bytecode) || !missing(entry.planProgram))
        return;
    // One material reaches every shape, because a shape without one takes its neighbour's. It goes in front of the
    // first glow value: attaching a material takes away the glow that a shape already has.
    auto at = find(entry.bytecode, SdfOpCode::AttachEmission);
    if (at < static_cast<std::ptrdiff_t>(entry.bytecode.size())) {
        for (int values = 1; values > 0 && at > 0;) {
            const auto* info = Vixen::SVO::Recipe::FindSdfOpInfo(
                static_cast<SdfOpCode>(entry.bytecode[static_cast<size_t>(--at)].opCode));
            if (info != nullptr) values += info->valuePop - info->valuePush;
        }
    }
    SdfInstruction materialRef{}, attach{};
    materialRef.opCode = static_cast<uint8_t>(SdfOpCode::MaterialRef);
    materialRef.data[0] = static_cast<float>(entry.defaultMaterialId);
    attach.opCode = static_cast<uint8_t>(SdfOpCode::Attach);
    entry.bytecode.insert(entry.bytecode.begin() + at, {materialRef, attach});
}

void DeriveFilledCells(Vixen::SVO::RecipeRegistry::RecipeEntry entry, EditorCameraFrame& frame) {
    constexpr uint32_t kCells = 32u;  // a thin document needs small cells to fill a wide window
    frame.cells.clear();
    entry.occupancyGridValues.clear();
    static_cast<void>(Vixen::SVO::Recipe::AnalyzeRecipeRegistration(entry, entry.boundRadius, entry.stepRelaxation, kCells, kCells));
    const uint32_t dim = entry.occupancyGridDim;
    frame.cellSize = entry.occupancyGridCellSize;
    const glm::vec3 first = frame.center - entry.boundCenter + entry.occupancyGridAabbMin + 0.5f * frame.cellSize;
    for (uint32_t i = 0u; i < entry.occupancyGridValues.size(); ++i)
        if (entry.occupancyGridValues[i] <= 0.0f)
            frame.cells.push_back(first + frame.cellSize * glm::vec3(i % dim, i / dim % dim, i / dim / dim));
}

}  // namespace Vixen::Editor
