#include "EditorApplication.h"

// Include-order gotcha (see BuildRenderGraph.cpp's file header): BodyOctreeSceneNode.h /
// RecipeBaker.h transitively pull gaia.h (ShellOctree -> LaineKarrasOctree -> ISVOStructure),
// whose std::hash<> specialisations must be visible BEFORE RmlUi's bundled robin_hood.h wraps
// them, or robin_hood's Table<> instantiations fail with "std::hash<T> has no operator()".
#include "Recipe/RecipeRegistry.h"
#include "Recipe/RecipeBaker.h"
#include "Recipe/SdfRecipeEval.h"
#include "RuntimeMaterialTable.h"
#include "Recipe/RecipeBounds.h"
#include "SdfRecipes.h"
#include "EditorDocumentFraming.h"
#include "ShellOctreeGpu.h"
#include "Nodes/UIRenderNode.h"               // AFTER the Recipe/gaia includes above
#include "Nodes/UISelectionProviderNode.h"
#include "Nodes/DeviceNode.h"                 // CaptureFrameToPng's live device lookup
#include "Nodes/BodyOctreeSceneNode.h"
#include "Nodes/CameraNode.h"
#include "Nodes/InputNode.h"                  // camera input translation reads the live InputState
#include "graph/LookdevSceneDefinition.h"
#include "Nodes/LightingConfigNode.h"
#include "Nodes/SwapChainNode.h"
#include "graph/LookdevSceneDefinition.h"
#include "Data/Nodes/CameraNodeConfig.h"
#include "Core/RenderGraph.h"
#include "Debug/RenderTargetReadback.h"       // shared IRenderTarget -> PNG readback
#include "KeyMap.h"                           // Inc-4 R5a: GLFW keycode -> typed KeyId
#include "CameraInputTranslation.h"             // R765: raw mouse/axis input -> camera actions
#include "AppFlowBlobFile.h"                   // T1.2: external AppFlow watch/reload
#include "GaiaLayerViewDataProvider.h"        // Inc-B: view->model seam, Gaia-backed provider
#include "VixenHash.h"
#include <Logger.h>
#include <magic_enum.hpp>
#include <nlohmann/json.hpp>
#include <RmlUi/Core.h>
#include <stb_image_write.h>
#include "Ui/UiKit.h"

#include <cstdlib>
#include <atomic>
#include <any>
#include <charconv>
#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <string_view>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <limits>
#include <memory>
#include <stdexcept>
#include <sstream>
#include <string_view>
#include <thread>
#include <type_traits>

#define GLFW_INCLUDE_NONE   // don't pull in <GL/gl.h> (absent on headless/WSL builds)
#include <GLFW/glfw3.h>

#ifndef VIXEN_EDITOR_APPFLOW_PATH
#define VIXEN_EDITOR_APPFLOW_PATH "assets/AppFlow.appflow"
#endif

namespace {
constexpr uint32_t kEditorBakeResolution = 64u;

std::chrono::seconds EditorReadbackTimeout() {
    constexpr uint64_t kDefaultSeconds = 90;
    constexpr uint64_t kMaximumSeconds = 600;
    uint64_t seconds = kDefaultSeconds;
    if (const char* value = std::getenv("VIXEN_EDITOR_READBACK_TIMEOUT_SECONDS"); value && *value) {
        const char* end = value + std::strlen(value);
        uint64_t parsed = 0;
        const auto result = std::from_chars(value, end, parsed);
        if (result.ec == std::errc{} && result.ptr == end && parsed > 0 && parsed <= kMaximumSeconds) {
            seconds = parsed;
        }
    }
    return std::chrono::seconds(seconds);
}

bool ForceEditorReadbackFenceTimeout() {
    const char* value = std::getenv("VIXEN_EDITOR_READBACK_FORCE_FENCE_TIMEOUT");
    return value && std::string_view(value) == "1";
}

// R872.5: producer-facing labels are declared once at the editor catalogue boundary. The
// underlying opcode remains available to selectors and diagnostics, but never leaks into a
// panel's node title as an implementation/category pair.
struct EditorNodeLabel {
    std::string_view opcode;
    std::string_view label;
    std::string_view category;
};

const EditorNodeLabel* ProducerNodeLabel(std::string_view opcode) {
    static constexpr EditorNodeLabel kLabels[] = {
        {"MaterialRef", "Material", "Material"},
        {"Attach", "Surface", "Surface"},
        {"ReadParam", "Input", "Input"},
        {"Instance", "Place on points", "Placement"},
    };
    for (const auto& label : kLabels)
        if (label.opcode == opcode) return &label;
    return nullptr;
}

// R463 capture instrumentation only; steady timestamps correlate with shared backend spans.
void TraceEditorLatency(const char* phase, const char* edge, long tick, int action = -1) {
#if UNDERSET_NATIVE_BENCHMARK
    if (!std::getenv("VIXEN_EDITOR_LATENCY_TRACE")) return;
    const auto wallUs = std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
    std::fprintf(stderr, "[RECIPE/latency] phase=%s edge=%s tick=%ld action=%d wall_us=%lld\n",
        phase, edge, tick, action, static_cast<long long>(wallUs));
#else
    (void)phase;
    (void)edge;
    (void)tick;
    (void)action;
#endif
}

// Parses "0,45,75,105" into frame numbers. Malformed entries are skipped with a warning (same
// never-abort contract as the rest of the capture controls).
std::vector<long> ParseCaptureFrames(const std::string& spec, Vixen::Log::Logger* logger) {
    std::vector<long> frames;
    std::stringstream ss(spec);
    std::string token;
    while (std::getline(ss, token, ',')) {
        if (token.empty()) continue;
        if (token.find_first_not_of("0123456789") != std::string::npos) {
            if (logger) VIXEN_LOG_WARNING(logger, "[EditorApplication] VIXEN_EDITOR_CAPTURE_FRAMES: skipping non-numeric entry: " + token);
            continue;
        }
        frames.push_back(std::strtol(token.c_str(), nullptr, 10));
    }
    return frames;
}
}  // namespace

namespace {
// Reads a named param out of a resolved BoundAction's {name,value} vector (BindingStore.h:21).
// Returns 0 if absent or non-numeric -- ToggleLayer's only param is "layerIndex", extracted
// as a string by BindingStore's pattern match (see AppFlowElementTrigger's paramName), so the
// handler is the one place that parses it back to a uint32_t.
uint32_t ParseParam(const Vixen::AppFlow::AppFlowRuntime::Params& params, const char* name) {
    for (const auto& [n, v] : params) {
        if (n == name && !v.empty() && v.find_first_not_of("0123456789") == std::string::npos) {
            return static_cast<uint32_t>(std::strtoul(v.c_str(), nullptr, 10));
        }
    }
    return 0;
}

// Float twin of ParseParam; a missing, malformed or non-finite value is rejected (nullopt), never defaulted.
std::optional<float> ParseFloatParam(const Vixen::AppFlow::AppFlowRuntime::Params& params, const char* name) {
    for (const auto& [n, v] : params) {
        if (n != name || v.empty()) continue;
        char* end = nullptr;
        const float parsed = std::strtof(v.c_str(), &end);
        if (end != v.c_str() + v.size() || !std::isfinite(parsed)) return std::nullopt;
        return parsed;
    }
    return std::nullopt;
}

// Formats a float for an AppFlow param string with round-trip precision.
std::string FloatParamText(float value) {
    char buffer[32];
    // The shortest text that reads back as the same float, so 24.8 is shown as 24.8 and not as 24.7999992.
    return {buffer, std::to_chars(buffer, buffer + sizeof(buffer), value).ptr};
}

// Typed-param readers for the E3 layer edits. Unlike ParseParam they report absence/garbage, so a
// malformed dispatch is refused instead of becoming "layer 0" or "0.0".
bool ParseIndexParam(const Vixen::AppFlow::AppFlowRuntime::Params& params, const char* name, uint32_t& out) {
    for (const auto& [n, v] : params) {
        if (n != name) continue;
        const auto parsed = std::from_chars(v.data(), v.data() + v.size(), out);
        return !v.empty() && parsed.ec == std::errc{} && parsed.ptr == v.data() + v.size();
    }
    return false;
}

bool ParseFloatParam(const Vixen::AppFlow::AppFlowRuntime::Params& params, const char* name, float& out) {
    for (const auto& [n, v] : params) {
        if (n != name) continue;
        const auto parsed = std::from_chars(v.data(), v.data() + v.size(), out);
        return !v.empty() && parsed.ec == std::errc{} && parsed.ptr == v.data() + v.size();
    }
    return false;
}

std::vector<Vixen::App::EditorPrimitiveData> PickerPrimitives(const std::string& filter) {
    std::vector<Vixen::App::EditorPrimitiveData> out;
    for (auto& choice : Vixen::Editor::EditorDocumentModel::CreatablePrimitives(filter)) {
        out.push_back({std::move(choice.name), std::move(choice.display), std::move(choice.category)});
    }
    return out;
}

std::vector<Vixen::App::EditorPackRecipeData> PickerPackRecipes(
    const Vixen::Editor::PackRecipeSource& pack, const std::string& openRecipe,
    const std::string& filter) {
    std::vector<Vixen::App::EditorPackRecipeData> out;
    const auto* info = Vixen::SVO::Recipe::FindSdfOpInfo(Vixen::SVO::Recipe::SdfOpCode::InvokeRecipe);
    // The generated InsertRecipeReference action and the document model own the reference contract;
    // the catalogue lookup only guards a build that genuinely lacks the InvokeRecipe opcode. Do not
    // duplicate that contract by inspecting a spelling/type string here: that gate hid the pack rows
    // after the generated catalogue's argument metadata changed shape.
    if (!pack.Configured() || info == nullptr) return out;
    struct Ranked { int rank; std::string id; };
    std::vector<Ranked> ranked;
    for (const auto& recipe : pack.Recipes()) {
        if (recipe.id == openRecipe) continue;
        const int rank = Vixen::Editor::EditorDocumentModel::FilterRank(recipe.id, filter);
        if (rank >= 0) ranked.push_back({rank, recipe.id});
    }
    std::sort(ranked.begin(), ranked.end(), [](const Ranked& a, const Ranked& b) {
        return a.rank != b.rank ? a.rank < b.rank : a.id < b.id;
    });
    out.reserve(ranked.size());
    for (auto& recipe : ranked) out.push_back({std::move(recipe.id)});
    return out;
}

bool IsPortArgument(Vixen::SVO::Recipe::SdfArgumentSource source) {
    using Source = Vixen::SVO::Recipe::SdfArgumentSource;
    return source == Source::FieldPort || source == Source::SetPort;
}

const char* PortArgumentKind(Vixen::SVO::Recipe::SdfArgumentSource source) {
    return source == Vixen::SVO::Recipe::SdfArgumentSource::SetPort ? "Set" : "Field";
}

const char* PortArgumentName(Vixen::SVO::Recipe::SdfArgumentSource source) {
    return source == Vixen::SVO::Recipe::SdfArgumentSource::SetPort ? "set" : "field";
}

bool ParseTextParam(const Vixen::AppFlow::AppFlowRuntime::Params& params, const char* name, std::string& out) {
    for (const auto& [n, v] : params) {
        if (n != name) continue;
        out = v;
        return true;
    }
    return false;
}

std::string MaterialColorHex(uint32_t srgbColor) {
    char buffer[8];
    std::snprintf(buffer, sizeof(buffer), "#%06X", srgbColor & 0x00FFFFFFu);
    return buffer;
}

struct MateriallessLayerCoverageInput {
    uint32_t id = 0;
    std::string name;
    std::vector<Yeroket::Sdf::Generated::SdfInstruction> program;
};

std::shared_ptr<const EditorMaterialCoverageSnapshot> MeasureMaterialCoverage(
    const Vixen::SVO::BakedRecipeOutputSet& output,
    const std::array<float, 6>& parameters,
    const std::vector<MateriallessLayerCoverageInput>& materiallessLayers,
    const std::unordered_map<uint32_t, std::string>& authoredMaterialLayers,
    uint32_t defaultMaterial,
    const std::string& defaultMaterialName) {
    auto snapshot = std::make_shared<EditorMaterialCoverageSnapshot>();
    const Vixen::SVO::Recipe::RecipeOutputDescriptor* distance = nullptr;
    const Vixen::SVO::Recipe::RecipeOutputDescriptor* material = nullptr;
    for (const auto& descriptor : output.outputs) {
        const auto* spec = Vixen::SVO::FindRecipeOutputChannelForDescriptor(
            descriptor.channel, descriptor.materialSidecar || descriptor.emissionSidecar);
        if (spec == nullptr) continue;
        if (spec->fieldKind == Vixen::SVO::FK_DISTANCE) distance = &descriptor;
        if (spec->semantic == Vixen::SVO::SEM_MATERIAL_ID) material = &descriptor;
    }
    if (distance == nullptr || material == nullptr || output.resolution <= 0) return snapshot;

    std::unordered_map<uint32_t, std::unordered_map<std::string, uint64_t>> sourceCounts;
    constexpr float kBakeCenter = 32.0f;
    constexpr float kRecipeUnitsPerVoxel = 0.25f;
    for (int z = 0; z < output.resolution; ++z) {
        for (int y = 0; y < output.resolution; ++y) {
            for (int x = 0; x < output.resolution; ++x) {
                const float* values = output.sample({x, y, z});
                if (values == nullptr || !std::isfinite(values[distance->valueOffset]) ||
                    std::abs(values[distance->valueOffset]) > 0.5f) continue;
                const float rawMaterial = values[material->valueOffset];
                if (!std::isfinite(rawMaterial) || rawMaterial < 0.0f ||
                    std::floor(rawMaterial) != rawMaterial) continue;
                ++snapshot->counts[static_cast<uint32_t>(rawMaterial)];
                ++snapshot->totalSurfaceSamples;

                // The stored sample set is the source of truth for this revision. Attribute a
                // materialless layer by the layer field that is actually closest to the sampled
                // surface, rather than guessing from document order or aggregate coverage.
                if (!materiallessLayers.empty()) {
                    const glm::vec3 point =
                        (glm::vec3(static_cast<float>(x), static_cast<float>(y), static_cast<float>(z)) -
                         glm::vec3(kBakeCenter)) * kRecipeUnitsPerVoxel;
                    uint32_t owner = 0u;
                    float bestDistance = std::numeric_limits<float>::infinity();
                    for (const auto& layer : materiallessLayers) {
                        if (layer.program.empty()) continue;
                        const float layerDistance = Vixen::SVO::Recipe::evalRecipe(
                            layer.program.data(), static_cast<uint32_t>(layer.program.size()), point,
                            std::span<const float>(parameters.data(), parameters.size()));
                        if (!std::isfinite(layerDistance)) continue;
                        const float absolute = std::abs(layerDistance);
                        if (absolute < bestDistance) {
                            bestDistance = absolute;
                            owner = layer.id;
                        }
                    }
                    if (owner != 0u) {
                        const uint32_t materialId = static_cast<uint32_t>(rawMaterial);
                        std::string source = "none";
                        const auto authored = authoredMaterialLayers.find(materialId);
                        if (authored != authoredMaterialLayers.end()) {
                            source = "from " + authored->second;
                        } else if (materialId == defaultMaterial && defaultMaterial != 0u) {
                            source = "default (" + defaultMaterialName + ")";
                        }
                        ++sourceCounts[owner][source];
                    }
                }
            }
        }
    }
    for (const auto& [layerId, counts] : sourceCounts) {
        const auto best = std::max_element(
            counts.begin(), counts.end(), [](const auto& left, const auto& right) {
                return left.second < right.second;
            });
        if (best != counts.end()) snapshot->layerSources[layerId] = best->first;
    }
    return snapshot;
}

std::string CoveragePercent(uint64_t count, uint64_t total) {
    if (total == 0u) return {};
    return std::to_string((count * 100u + total / 2u) / total) + "%";
}

// One stepper click of the E3 layer fields (the same fixed-step shape as the program-field buttons).
constexpr float kBlendStep = 0.25f;
constexpr float kPrimitiveStep = 0.25f;
constexpr float kPositionStep = 0.25f;
constexpr float kRotationStepDegrees = 15.0f;
constexpr float kScaleStep = 0.25f;
constexpr float kMinimumScale = 0.25f;

constexpr uint32_t kEditorProceduralRecipeId = 0xE0D17001u;

template <typename Enum>
nlohmann::json EnumRecord(Enum value) {
    using Underlying = std::underlying_type_t<Enum>;
    return {{"id", static_cast<Underlying>(value)}, {"name", std::string(magic_enum::enum_name(value))}};
}

const char* ParamTypeName(Vixen::AppFlow::Generated::FlowParamType type) {
    using Vixen::AppFlow::Generated::FlowParamType;
    switch (type) {
        case FlowParamType::String: return "string";
        case FlowParamType::Int: return "integer";
        case FlowParamType::Float: return "number";
        case FlowParamType::EntityRef: return "entityRef";
    }
    return "unknown";
}

std::string RequestKey(const nlohmann::json& id) {
    return id.is_string() ? id.get<std::string>() : id.dump();
}

Vixen::AppFlow::Generated::FlowActionId ParseActionId(const nlohmann::json& value) {
    using Vixen::AppFlow::Generated::FlowActionId;
    if (value.is_number_unsigned() || value.is_number_integer()) {
        const auto raw = value.get<int64_t>();
        if (raw < 0 || raw > std::numeric_limits<uint16_t>::max()) {
            throw std::runtime_error("actionId is outside the generated action range");
        }
        const auto id = static_cast<FlowActionId>(raw);
        for (const auto& decl : Vixen::AppFlow::Generated::kActionDecls) {
            if (decl.id == id) return id;
        }
        throw std::runtime_error("actionId is not declared by the generated AppFlow schema");
    }
    if (value.is_string()) {
        const auto parsed = magic_enum::enum_cast<FlowActionId>(value.get<std::string>());
        if (parsed) {
            for (const auto& decl : Vixen::AppFlow::Generated::kActionDecls) {
                if (decl.id == *parsed) return *parsed;
            }
        }
    }
    throw std::runtime_error("actionId must name a generated action id");
}

std::string ParamValueAsString(const nlohmann::json& value,
                               Vixen::AppFlow::Generated::FlowParamType type) {
    using Vixen::AppFlow::Generated::FlowParamType;
    switch (type) {
        case FlowParamType::String:
            if (!value.is_string()) throw std::runtime_error("expected a string parameter");
            return value.get<std::string>();
        case FlowParamType::Int:
            if (!value.is_number_integer() || value.is_boolean()) {
                throw std::runtime_error("expected an integer parameter");
            }
            return value.dump();
        case FlowParamType::Float:
            if (!value.is_number() || value.is_boolean()) {
                throw std::runtime_error("expected a number parameter");
            }
            return value.dump();
        case FlowParamType::EntityRef:
            if (!value.is_object()) throw std::runtime_error("expected a typed entity reference object");
            if (!value.contains("type") || !value.at("type").is_string() ||
                !value.contains("id") || !(value.at("id").is_string() || value.at("id").is_number_integer())) {
                throw std::runtime_error("entityRef requires string type and string/integer id fields");
            }
            return value.dump();
    }
    throw std::runtime_error("unsupported generated parameter type");
}

std::string Base64Encode(const uint8_t* bytes, size_t size) {
    static constexpr char alphabet[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string encoded;
    encoded.reserve(((size + 2) / 3) * 4);
    for (size_t i = 0; i < size; i += 3) {
        const uint32_t a = bytes[i];
        const uint32_t b = i + 1 < size ? bytes[i + 1] : 0;
        const uint32_t c = i + 2 < size ? bytes[i + 2] : 0;
        const uint32_t value = (a << 16) | (b << 8) | c;
        encoded.push_back(alphabet[(value >> 18) & 63]);
        encoded.push_back(alphabet[(value >> 12) & 63]);
        encoded.push_back(i + 1 < size ? alphabet[(value >> 6) & 63] : '=');
        encoded.push_back(i + 2 < size ? alphabet[value & 63] : '=');
    }
    return encoded;
}

void AppendPngBytes(void* context, void* data, int size) {
    if (!context || !data || size <= 0) return;
    auto* output = static_cast<std::vector<uint8_t>*>(context);
    const auto* bytes = static_cast<const uint8_t*>(data);
    output->insert(output->end(), bytes, bytes + size);
}

void ApplyEditorPreviewBounds(Vixen::SVO::RecipeRegistry::RecipeEntry& entry,
                              const Vixen::Editor::EditorDocumentModel& document) {
    std::array<float, 3> center{};
    float radius = 0.0f;
    document.DeriveBoundsOf(entry, center, radius);
    entry.boundCenter = glm::vec3(center[0], center[1], center[2]);
    entry.boundRadius = radius;
    entry.stepRelaxation = 0.9f;
}

bool HasDrawableEditorProgram(const Vixen::SVO::RecipeRegistry::RecipeEntry& entry) {
    using Vixen::SVO::Recipe::SdfOpCode;
    for (const auto& instruction : entry.bytecode) {
        switch (static_cast<SdfOpCode>(instruction.opCode)) {
            case SdfOpCode::PushParam:
            case SdfOpCode::ReadParam:
            case SdfOpCode::MaterialRef:
            case SdfOpCode::Attach:
                continue;
            default:
                return true;
        }
    }
    return false;
}

Vixen::Editor::EditorCameraFrame FrameEditorDocument(const Vixen::SVO::RecipeRegistry::RecipeEntry& entry) {
    auto frame = Vixen::Editor::FitEditorCameraToWorldBounds(entry.boundCenter + Vixen::App::Lookdev::kStageAnchor,
                                                             entry.boundRadius, /*verticalFovDegrees=*/60.0f,
                                                             /*padding=*/1.15f);
    Vixen::Editor::DeriveFilledCells(entry, frame);
    return frame;
}

bool SameProgram(const std::vector<Yeroket::Sdf::Generated::SdfInstruction>& a,
                 const std::vector<Yeroket::Sdf::Generated::SdfInstruction>& b) {
    return a.size() == b.size() && (a.empty() ||
        std::memcmp(a.data(), b.data(), a.size() * sizeof(a.front())) == 0);
}

// MaterialRef/Attach are carried by the runtime tape, not by generated shader source. Keep
// edits to an existing material suffix on the data-only path, but treat adding/removing that
// suffix as structural: the generated tape and its descriptor allocation grow or shrink. The
// instruction shape must therefore remain identical; only the operand bytes of an existing
// MaterialRef/Attach pair may differ.
bool SameProceduralShaderProgram(
    const std::vector<Yeroket::Sdf::Generated::SdfInstruction>& a,
    const std::vector<Yeroket::Sdf::Generated::SdfInstruction>& b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) {
        const auto op = static_cast<Vixen::SVO::Recipe::SdfOpCode>(a[i].opCode);
        if (a[i].opCode != b[i].opCode || a[i].inputMask != b[i].inputMask ||
            a[i].paramMask != b[i].paramMask || a[i]._pad1 != b[i]._pad1) return false;
        if (op != Vixen::SVO::Recipe::SdfOpCode::MaterialRef &&
            op != Vixen::SVO::Recipe::SdfOpCode::Attach &&
            std::memcmp(a[i].data, b[i].data, sizeof(a[i].data)) != 0) return false;
    }
    return true;
}
}  // namespace

EditorApplication::EditorApplication(std::string documentPath)
    : documentPath_(std::move(documentPath)) {
    VIXEN_LOGGER_CREATE(logger_, "editor", true);
    // R6a fix-loop finding: logger_ was constructed enabled=true but terminalOutput_ defaults
    // false (Logger.h) and nothing ever called SetTerminalOutput on it (only main.cpp's
    // SEPARATE mainLogger got that call) -- every [EditorApplication] Info/Error line, including
    // the pre-existing "Saved document to ..." one, was silently buffered into logEntries and
    // never reached stdout/the redirected run_editor_script.log. Mirrors main.cpp:56.
    VIXEN_LOGGER_SET_TERMINAL(logger_, true);
    if (const char* overridePath = std::getenv("VIXEN_EDITOR_APPFLOW_PATH")) {
        appFlowPath_ = overridePath;
    } else {
        appFlowPath_ = VIXEN_EDITOR_APPFLOW_PATH;
    }
}

EditorApplication::~EditorApplication() {
    // The graph's workers read this object (the material bake of an edit does), so they end while it is whole. The base
    // destructor would shut down too, but only after the members are gone.
    EditorApplication::DeInitialize();
    // Complete-type destroy through the bridge -- see EditorLayersViewBridge.h's file header and
    // ~EditorApplication()'s declaration comment in EditorApplication.h.
    Vixen::App::DestroyEditorLayersView(layersView_);
}

void EditorApplication::DeInitialize() {
    // A session that ends without a window close (frame limit, failed Prepare) still has its device here, and the
    // base teardown destroys it. A window close destroys it earlier: BuildRenderGraph orders that release.
    appFlowReadback_.reset();
    VulkanGraphApplication::DeInitialize();
}

void EditorApplication::RefreshLayersView() {
    std::vector<Vixen::App::EditorLayerData> layers;
    layers.reserve(doc_.LayerCount());
    const auto layerMaterialCoverage = std::atomic_load_explicit(&materialCoverage_, std::memory_order_acquire);
    const bool materialCoverageReady = layerMaterialCoverage && !layerMaterialCoverage->stale &&
        layerMaterialCoverage->revision == doc_.Revision();
    const auto layerNameForId = [this](uint32_t id) {
        uint32_t index = 0u;
        return doc_.LayerIndexForId(id, index) ? doc_.LayerName(index) :
                                                ("missing layer " + std::to_string(id));
    };
    for (uint32_t i = 0; i < doc_.LayerCount(); ++i) {
        Vixen::App::EditorLayerData row;
        row.id = doc_.LayerId(i);
        row.name = doc_.LayerName(i);
        row.opTitle = Vixen::Editor::EditorDocumentModel::OpName(doc_.View().layers[i].header->op);
        row.op = Vixen::RenderGraph::UiKit::LayerOpShortLabel(row.opTitle);
        row.enabled = ((doc_.EnabledMask() >> i) & 1u) != 0u;
        row.blendRadius = doc_.View().layers[i].header->blendRadius;
        row.provides = doc_.View().layers[i].header->op == 4u;
        row.solo = doc_.SoloLayerId().has_value() && *doc_.SoloLayerId() == doc_.LayerId(i);
        std::vector<std::string> reads;
        std::vector<std::string> readBy;
        for (const auto& wire : doc_.Wires()) {
            if (wire.readerLayerId == doc_.LayerId(i))
                reads.push_back(layerNameForId(wire.sourceLayerId) + "." + wire.output);
            if (wire.sourceLayerId == doc_.LayerId(i))
                readBy.push_back(layerNameForId(wire.readerLayerId) + "." + wire.input);
        }
        const auto join = [](const std::vector<std::string>& names) {
            std::string text;
            for (const auto& name : names) {
                if (!text.empty()) text += ", ";
                text += name;
            }
            return text;
        };
        row.readsMark = reads.empty() ? "" : "reads " + join(reads);
        row.readByMark = readBy.empty() ? "" : "read by " + join(readBy);
        row.dependencyTitle = "reads: " + (reads.empty() ? std::string("none") : join(reads)) +
                              "; read by: " + (readBy.empty() ? std::string("none") : join(readBy));
        const auto warnings = doc_.LayerWarnings(row.id);
        row.warningMark = warnings.empty() ? "" : "!";
        row.warningTitle = join(warnings);
        const auto setState = doc_.GetLayerSetState(i);
        row.setStatus = setState.status;
        row.setStatusStale = setState.producer && setState.stale;
        if (setState.offSpine) {
            if (!row.readByMark.empty()) row.readByMark += " · ";
            row.readByMark += "not drawn by itself";
        }
        if (setState.producer) {
            // A set producer is represented by the Points kind chip below. Its
            // graph op is not a user-facing combine/provide operation, so don't
            // render a second "Provide" chip beside that kind.
            row.op.clear();
            row.opTitle = "Points";
            std::ostringstream setTitle;
            setTitle << "Points · class " << setState.capacityClass
                     << " · eval " << setState.producerEvaluations
                     << " · recompute " << setState.recomputeMs << " ms";
            if (setState.stale) setTitle << " · current plan pending";
            if (!row.warningTitle.empty()) setTitle << " · " << row.warningTitle;
            row.warningTitle = setTitle.str();
        }
        if (!setState.diagnostic.empty()) {
            if (!row.warningTitle.empty()) row.warningTitle += "; ";
            row.warningTitle += setState.diagnostic;
            row.warningMark = "!";
        }
        if (row.id == lastLayerDiagnosticId_) row.diagnostic = lastLayerDiagnostic_;
        Vixen::Editor::DocumentDiagnostic materialDiagnostic;
        std::string material;
        if (doc_.GetLayerMaterial(row.id, material, materialDiagnostic) && !material.empty()) {
            row.materialName = material;
            row.materialPickerId = "panel-picker-open";
            row.materialClearId = "layer-" + std::to_string(row.id) + "-material-clear";
            for (const auto& materialRow : materialRows_) {
                if (materialRow.name == material) {
                    row.materialColor = MaterialColorHex(materialRow.srgbColor);
                    row.materialTextColor = Vixen::RenderGraph::UiKit::ContrastingTextHex(materialRow.srgbColor);
                    break;
                }
            }
        } else {
            // A materialless row is only allowed to show a source after the stored measurement
            // for this exact document revision is ready. Before that, retain the neutral state;
            // the coverage readiness path owns the dim/stale presentation.
            row.materialName = "none";
            if (materialCoverageReady) {
                const auto source = layerMaterialCoverage->layerSources.find(row.id);
                if (source != layerMaterialCoverage->layerSources.end() && !source->second.empty())
                    row.materialName = source->second;
            }
            row.materialClearId.clear();
            row.materialPickerId = "panel-picker-open";
        }
        layers.push_back(std::move(row));
    }
    std::vector<Vixen::App::EditorParameterData> parameters;
    parameters.reserve(doc_.ParameterCount());
    for (uint32_t i = 0; i < doc_.ParameterCount(); ++i) {
        parameters.push_back(Vixen::App::EditorParameterData{
            doc_.ParameterName(i), doc_.ParameterUnit(i), doc_.ParameterValue(i),
            doc_.ParameterMin(i), doc_.ParameterMax(i)});
    }
    Vixen::App::EditorPlacementData placement;
    if (doc_.LayerCount() != 0u) {
        selectedLayer_ = std::min(selectedLayer_, doc_.LayerCount() - 1u);
        placement.selectedLayer = static_cast<int>(selectedLayer_);
        placement.selectedName = doc_.LayerName(selectedLayer_);
        Vixen::Editor::LayerTransform transform;
        Vixen::Editor::DocumentDiagnostic placementDiagnostic;
        doc_.GetLayerTransform(selectedLayer_, transform, placementDiagnostic);
        for (size_t axis = 0; axis < 3; ++axis) {
            placement.values[axis] = transform.position[axis];
            placement.values[3 + axis] = transform.rotationDegrees[axis];
            placement.values[6 + axis] = transform.scale[axis];
        }
    }
    // R872.1: the selected layer's combine-op choices and typed primitive fields, read from the generated
    // recipe-op catalogue through the document model.
    Vixen::App::EditorShapeData shape;
    Vixen::App::EditorGraphData graphData;
    if (doc_.LayerCount() != 0u) {
        const uint8_t currentOp = doc_.View().layers[selectedLayer_].header->op;
        for (const auto& choice : Vixen::SVO::Recipe::SdfLayerOpTable) {
            shape.opChoices.push_back({choice.name, choice.layerOp == currentOp});
        }
        std::vector<Vixen::Editor::PrimitiveFieldInfo> fields;
        Vixen::Editor::DocumentDiagnostic shapeDiagnostic;
        Vixen::SVO::Recipe::SdfOpCode primitive{};
        if (doc_.GetLayerPrimitive(selectedLayer_, primitive, shapeDiagnostic) &&
            doc_.GetLayerPrimitiveFields(selectedLayer_, fields, shapeDiagnostic)) {
            shape.primitive = Vixen::SVO::Recipe::SdfOpCodeName(primitive);
            static constexpr const char* kComponents[4] = {"x", "y", "z", "w"};
            for (const auto& field : fields) {
                for (uint32_t c = 0; c < field.width && c < 4u; ++c) {
                    // The label is the catalogue's own text (+ the component for a vector); the key stays the argument name.
                    shape.fields.push_back({std::string(field.name) + "." + kComponents[c],
                                            field.width > 1u ? std::string(field.label) + " " + kComponents[c]
                                                             : std::string(field.label),
                                            field.value[c], field.hasRange, field.minimum, field.maximum,
                                            field.defaultValue[c], field.hasDefault,
                                            field.hasDefault && field.value[c] == field.defaultValue[c]});
                }
            }
        } else {
            std::string recipeId;
            Vixen::Editor::DocumentDiagnostic recipeDiagnostic;
            if (doc_.IsRecipeReferenceLayer(selectedLayer_, &recipeId, recipeDiagnostic)) {
                shape.primitive = "Recipe " + recipeId;
                shape.note.clear();
            } else {
                shape.note = shapeDiagnostic.message;
            }
        }

        Vixen::Editor::DocumentDiagnostic graphDiagnostic;
        const Vixen::Editor::LayerGraph* graph = doc_.GetLayerGraph(selectedLayer_, graphDiagnostic);
        if (graph != nullptr) {
            // ReadPort is a side-input node. The generated graph intentionally retains its
            // emitted nodes when the surrounding program has a leftover stack, so the editor can
            // still expose/remove the read node while the candidate program is being completed.
            bool hasPartialReadPortGraph = false;
            if (graph->raw) {
                for (uint32_t nodeIndex = 0u; nodeIndex < graph->view.nodeCount; ++nodeIndex) {
                    if (graph->view.nodes[nodeIndex].opcode ==
                        static_cast<uint8_t>(Vixen::SVO::Recipe::SdfOpCode::ReadPort)) {
                        hasPartialReadPortGraph = true;
                        break;
                    }
                }
            }
            graphData.rawProgram = graph->raw && !hasPartialReadPortGraph;
            if (graphData.rawProgram) {
                graphData.rawProgramDiagnostic =
                    Vixen::Editor::EditorDocumentModel::GraphDiagnosticMessage(graph->diagnostic);
            } else if (hasPartialReadPortGraph || !graph->raw) {
                const auto categoryName = [](Vixen::SVO::Recipe::SdfOpCategory category) {
                    using Category = Vixen::SVO::Recipe::SdfOpCategory;
                    switch (category) {
                        case Category::Control: return std::string("Control");
                        case Category::Domain: return std::string("Domain");
                        case Category::Vector: return std::string("Expression");
                        case Category::Primitive: return std::string("Primitive");
                        case Category::Combine: return std::string("Combine");
                        case Category::Modifier: return std::string("Modifier");
                        case Category::Input: return std::string("Input");
                        case Category::Expression: return std::string("Expression");
                    }
                    return std::string("Unknown");
                };
                const auto depths = Vixen::Editor::EditorDocumentModel::NodeDepths(*graph);
                const auto& layer = doc_.View().layers[selectedLayer_];
                const std::span<const Vixen::SVO::Recipe::SdfInstruction> program(
                    layer.instructions, layer.header->instructionCount);
                const auto wireForInput = [this, layerId = doc_.LayerId(selectedLayer_)](
                                              std::string_view input) -> const Vixen::Editor::LayerWire* {
                    const auto it = std::find_if(doc_.Wires().begin(), doc_.Wires().end(),
                        [layerId, input](const Vixen::Editor::LayerWire& wire) {
                            return wire.readerLayerId == layerId && wire.input == input;
                        });
                    return it == doc_.Wires().end() ? nullptr : &*it;
                };
                if (graph->view.nodeCount == 0u) {
                    expandedNode_ = 0u;
                } else if (expandedNode_ >= graph->view.nodeCount) {
                    expandedNode_ = graph->view.nodeCount - 1u;
                }
                std::string layerMaterial;
                Vixen::Editor::DocumentDiagnostic layerMaterialDiagnostic;
                const bool hasPlainMaterial = doc_.GetLayerMaterial(
                    doc_.LayerId(selectedLayer_), layerMaterial, layerMaterialDiagnostic) &&
                    !layerMaterial.empty() && program.size() >= 2u &&
                    program[program.size() - 2u].opCode == static_cast<uint8_t>(Vixen::SVO::Recipe::SdfOpCode::MaterialRef) &&
                    program.back().opCode == static_cast<uint8_t>(Vixen::SVO::Recipe::SdfOpCode::Attach);
                int displayIndex = 0;
                for (uint32_t nodeIndex = 0; nodeIndex < graph->view.nodeCount; ++nodeIndex) {
                    const auto& node = graph->view.nodes[nodeIndex];
                    if (hasPlainMaterial &&
                        (node.instructionIndex == program.size() - 2u || node.instructionIndex == program.size() - 1u))
                        continue;
                    std::vector<Vixen::SVO::Recipe::SdfInstruction> candidate(
                        program.size() > 0u ? program.size() - 1u : 0u);
                    uint32_t candidateCount = 0u;
                    Vixen::SVO::Recipe::SdfGraphDiagnostic removeDiagnostic{};
                    const bool canRemove = Vixen::SVO::Recipe::RemoveNode(
                        program, node.instructionIndex,
                        std::span<Vixen::SVO::Recipe::SdfInstruction>(candidate.data(), candidate.size()),
                        candidateCount, removeDiagnostic);
                    const std::string removeReason = canRemove
                        ? std::string()
                        : (removeDiagnostic.code == Vixen::SVO::Recipe::SdfGraphDiagnosticCode::DanglingSocket
                            ? "removing this would leave " + std::string(node.opcodeInfo->name) +
                              " without its input"
                            : "cannot remove this node: " +
                              Vixen::Editor::EditorDocumentModel::GraphDiagnosticMessage(removeDiagnostic));
                    const std::string removeTitle = canRemove ? "Remove node" : removeReason;
                    std::string addOp;
                    std::string addReason;
                    for (const auto& info : Vixen::SVO::Recipe::SdfOpInfoTable) {
                        if (info.opcode == static_cast<uint8_t>(Vixen::SVO::Recipe::SdfOpCode::ReadPort)) continue;
                        std::vector<Vixen::SVO::Recipe::SdfInstruction> inserted(program.size() + 1u);
                        uint32_t insertedCount = 0u;
                        Vixen::SVO::Recipe::SdfGraphDiagnostic insertDiagnostic{};
                        if (Vixen::SVO::Recipe::InsertNodeAfter(
                                program, node.instructionIndex, info.opcode,
                                std::span<Vixen::SVO::Recipe::SdfInstruction>(inserted.data(), inserted.size()),
                                insertedCount, insertDiagnostic)) {
                            addOp = info.name;
                            break;
                        }
                        addReason = Vixen::Editor::EditorDocumentModel::GraphDiagnosticMessage(insertDiagnostic);
                    }
                    const EditorNodeLabel* producerLabel = ProducerNodeLabel(node.opcodeInfo->name);
                    std::string displayName = producerLabel != nullptr
                        ? std::string(producerLabel->label)
                        : node.opcodeInfo->name;
                    const std::string nodeCategory = producerLabel != nullptr
                        ? std::string(producerLabel->category)
                        : categoryName(node.opcodeInfo->category);
                    std::string materialName;
                    std::string materialColor;
                    std::string materialTextColor;
                    std::string recipeId;
                    Vixen::Editor::DocumentDiagnostic recipeDiagnostic;
                    if (node.opcodeInfo->opcode == static_cast<uint8_t>(Vixen::SVO::Recipe::SdfOpCode::InvokeRecipe) &&
                        doc_.IsRecipeReferenceLayer(selectedLayer_, &recipeId, recipeDiagnostic)) {
                        displayName = "Recipe " + recipeId;
                    }
                    if (node.opcodeInfo->opcode == static_cast<uint8_t>(Vixen::SVO::Recipe::SdfOpCode::ReadPort)) {
                        const auto* wire = wireForInput("read");
                        displayName = wire == nullptr
                            ? "read <unwired port>"
                            : "read " + layerNameForId(wire->sourceLayerId) + "." + wire->output;
                    }
                    std::vector<std::string> summaryParts;

                    const auto* arguments = Vixen::SVO::Recipe::SdfOpArguments(*node.opcodeInfo);
                    for (uint32_t argumentIndex = 0;
                         argumentIndex < node.opcodeInfo->argumentCount; ++argumentIndex) {
                        const auto& argument = arguments[argumentIndex];
                        if (node.opcodeInfo->opcode == static_cast<uint8_t>(Vixen::SVO::Recipe::SdfOpCode::ReadPort)) {
                            continue;
                        }
                        if (IsPortArgument(argument.source)) {
                            const auto* existing = wireForInput(argument.name);
                            const char* portName = PortArgumentName(argument.source);
                            bool hasChoice = false;
                            for (uint32_t sourceIndex = 0u;
                                 sourceIndex < selectedLayer_; ++sourceIndex) {
                                const auto sourceState = doc_.GetLayerSetState(sourceIndex);
                                const bool publishesSet = sourceState.producer;
                                const bool publishesField = doc_.View().layers[sourceIndex].header->op == 4u &&
                                                            !sourceState.producer;
                                const bool wanted = argument.source == Vixen::SVO::Recipe::SdfArgumentSource::SetPort
                                    ? publishesSet : publishesField;
                                if (!wanted) continue;
                                hasChoice = true;
                                const uint32_t sourceId = doc_.LayerId(sourceIndex);
                                const std::string publishedKind = publishesSet ? "points" : "field";
                                graphData.portChoices.push_back({
                                    static_cast<int>(nodeIndex), argument.name,
                                    doc_.LayerName(sourceIndex) + " · " + publishedKind,
                                    "layer-" + std::to_string(doc_.LayerId(selectedLayer_)) + "-wire-" +
                                        argument.name + "-" + std::to_string(sourceId) + "-" + portName,
                                    "layer-" + std::to_string(doc_.LayerId(selectedLayer_)) + "-wire-" +
                                        argument.name + "-remove",
                                    existing != nullptr && existing->sourceLayerId == sourceId &&
                                        existing->output == portName});
                            }
                            if (existing != nullptr && !hasChoice) {
                                uint32_t existingSourceIndex = 0u;
                                const auto existingState = doc_.LayerIndexForId(existing->sourceLayerId, existingSourceIndex)
                                    ? doc_.GetLayerSetState(existingSourceIndex) : Vixen::Editor::LayerSetState{};
                                const std::string existingKind = existingState.producer
                                    ? "points" : (existingSourceIndex < doc_.LayerCount() &&
                                                   doc_.View().layers[existingSourceIndex].header->op == 4u
                                                       ? "field" : "unavailable");
                                graphData.portChoices.push_back({
                                    static_cast<int>(nodeIndex), argument.name,
                                    layerNameForId(existing->sourceLayerId) + " · " + existingKind,
                                    {},
                                    "layer-" + std::to_string(doc_.LayerId(selectedLayer_)) + "-wire-" +
                                        argument.name + "-remove",
                                    true});
                            }
                            const std::string emptyReason = hasChoice || existing != nullptr
                                ? std::string()
                                : std::string("needs ") +
                                    (argument.source == Vixen::SVO::Recipe::SdfArgumentSource::SetPort
                                         ? "points" : "an element");
                            graphData.arguments.push_back({static_cast<int>(nodeIndex), argument.name, "",
                                                           argument.label, 0.0f, false, 0.0f, 0.0f, 0.0f,
                                                           false, false, true, PortArgumentKind(argument.source),
                                                           emptyReason});
                            continue;
                        }
                        if (argument.source != Vixen::SVO::Recipe::SdfArgumentSource::InstructionData) continue;
                        static constexpr const char* kComponents[4] = {"x", "y", "z", "w"};
                        const bool isTransform = std::string_view(node.opcodeInfo->name) == "Transform";
                        std::string argumentLabel = argument.label;
                        uint32_t referencedMaterial = 0u;
                        const float rawMaterialIndex = layer.instructions[node.instructionIndex].data[0];
                        const bool isMaterialRef = node.opcodeInfo->opcode ==
                            static_cast<uint8_t>(Vixen::SVO::Recipe::SdfOpCode::MaterialRef) &&
                            std::isfinite(rawMaterialIndex) && rawMaterialIndex >= 0.0f &&
                            std::floor(rawMaterialIndex) == rawMaterialIndex &&
                            static_cast<uint32_t>(rawMaterialIndex) < doc_.References().size();
                        if (isMaterialRef) referencedMaterial = static_cast<uint32_t>(rawMaterialIndex);
                        if (isMaterialRef) {
                            materialName = doc_.References()[referencedMaterial];
                            for (const auto& materialRow : materialRows_) {
                                if (materialRow.name == materialName) {
                                    materialColor = MaterialColorHex(materialRow.srgbColor);
                                    materialTextColor = Vixen::RenderGraph::UiKit::ContrastingTextHex(materialRow.srgbColor);
                                    break;
                                }
                            }
                            argumentLabel = "material " + materialName;
                        } else if (std::string_view(node.opcodeInfo->name) == "ReadParam") {
                            const float rawParameter = layer.instructions[node.instructionIndex]
                                .data[argument.offset];
                            if (std::isfinite(rawParameter) && rawParameter >= 0.0f &&
                                std::floor(rawParameter) == rawParameter) {
                                // The instruction holds the slot, which is not the input's place in the document.
                                std::string parameterName;
                                for (uint32_t input = 0; input < doc_.ParameterCount(); ++input)
                                    if (doc_.ParameterSlot(input) == static_cast<uint32_t>(rawParameter))
                                        parameterName = doc_.ParameterName(input);
                                if (!parameterName.empty()) argumentLabel = "parameter " + parameterName;
                            }
                        }
                        std::string summary = argumentLabel;
                        if (argument.width > 1u) summary += " (";
                        for (uint32_t component = 0; component < argument.width && component < 4u; ++component) {
                            const std::string field = argument.name;
                            const std::string componentName = kComponents[component];
                            const float value = layer.instructions[node.instructionIndex]
                                .data[argument.offset + static_cast<int16_t>(component)];
                            if (isMaterialRef || (std::string_view(node.opcodeInfo->name) == "ReadParam" &&
                                                  argument.width == 1u && argumentLabel != argument.label)) {
                                continue;
                            }
                            if (argument.width > 1u) {
                                if (component != 0u) summary += ", ";
                                summary += FloatParamText(value);
                            } else {
                                summary += " " + FloatParamText(value);
                            }
                            if (!isTransform) {
                                graphData.arguments.push_back({static_cast<int>(nodeIndex), field, componentName,
                                                               argument.width > 1u
                                                                   ? argumentLabel + " " + kComponents[component]
                                                                   : argumentLabel,
                                                               value, argument.hasRange != 0u, argument.minValue,
                                                               argument.maxValue, argument.defaultValue[component],
                                                               argument.hasDefault != 0u,
                                                               argument.hasDefault != 0u &&
                                                                   value == argument.defaultValue[component]});
                            }
                        }
                        if (argument.width > 1u) summary += ")";
                        summaryParts.push_back(std::move(summary));
                    }
                    std::string summary;
                    if (node.opcodeInfo->opcode == static_cast<uint8_t>(Vixen::SVO::Recipe::SdfOpCode::ReadPort)) {
                        summary = displayName;
                    } else if (std::string_view(node.opcodeInfo->name) == "Transform") {
                        const auto vec = [](const std::array<float, 9>& values, size_t offset, const char* suffix) {
                            return std::string(suffix) + " (" + FloatParamText(values[offset]) + ", " +
                                   FloatParamText(values[offset + 1u]) + ", " + FloatParamText(values[offset + 2u]) + ")";
                        };
                        summary = vec(placement.values, 0u, "position") + " · " +
                                  vec(placement.values, 3u, "rotation") + "° · " +
                                  vec(placement.values, 6u, "scale");
                    } else {
                        for (const auto& part : summaryParts) {
                            if (!summary.empty()) summary += " · ";
                            summary += part;
                        }
                        if (summary.empty()) summary = nodeCategory;
                    }
                    graphData.nodes.push_back({static_cast<int>(nodeIndex), std::move(displayName),
                                               nodeCategory, std::move(addOp),
                                               std::move(summary), canRemove, nodeIndex == expandedNode_,
                                               std::move(addReason), std::move(removeReason), std::move(removeTitle),
                                               depths[nodeIndex],
                                               {}, std::move(materialName), std::move(materialColor), displayIndex++,
                                               std::move(materialTextColor)});
                }
                for (uint32_t sourceIndex = 0u; sourceIndex < selectedLayer_; ++sourceIndex) {
                    const auto sourceState = doc_.GetLayerSetState(sourceIndex);
                    if (doc_.View().layers[sourceIndex].header->op != 4u || sourceState.producer) continue;
                    graphData.readPortChoices.push_back({
                        static_cast<int>(nodePickerNode_), {}, doc_.LayerName(sourceIndex) + " · field",
                        "layer-" + std::to_string(doc_.LayerId(selectedLayer_)) + "-node-" +
                            std::to_string(nodePickerNode_) + "-read-" + doc_.LayerName(sourceIndex) + ".field",
                        {}, false});
                }
                if (graphData.readPortChoices.empty()) {
                    graphData.readPortEmptyReason = "needs an element";
                }
                for (auto& choice : doc_.WrapChoices(selectedLayer_))
                    graphData.wrapChoices.push_back({static_cast<int>(choice.firstNode), static_cast<int>(choice.lastNode),
                                                     choice.op, Vixen::Editor::EditorDocumentModel::DisplayName(choice.op)});
            }
        }
    }
    Vixen::App::RefreshEditorLayersView(*layersView_, doc_.EnabledMask(), layers, parameters, placement, shape,
                                        graphData);
    std::vector<Vixen::App::EditorMaterialData> materials;
    materials.reserve(materialRows_.size());
    const uint32_t selectedId = doc_.LayerCount() == 0u ? 0u : doc_.LayerId(selectedLayer_);
    const std::string& documentDefaultMaterial = doc_.DocumentDefaultMaterial();
    bool defaultMaterialPublished = false;
    const auto materialCoverage = std::atomic_load_explicit(&materialCoverage_, std::memory_order_acquire);
    const bool coverageStale = materialCoverage != nullptr &&
                               (materialCoverage->stale ||
                                materialCoverage->revision != doc_.Revision());
    if (materialCoverage != nullptr && materialCoverage->totalSurfaceSamples != 0u) {
        for (const auto& materialRow : materialRows_) {
            const auto count = materialCoverage->counts.find(materialRow.slot);
            if (count == materialCoverage->counts.end() || count->second == 0u) continue;
            const bool isDocumentDefault = documentDefaultMaterial == materialRow.name;
            defaultMaterialPublished = defaultMaterialPublished || isDocumentDefault;
            std::string coverage = CoveragePercent(count->second, materialCoverage->totalSurfaceSamples);
            if (coverageStale) coverage += " measuring...";
            materials.push_back({std::to_string(materialRow.slot), materialRow.name,
                                 "layer-" + std::to_string(selectedId) + "-material-" + materialRow.name,
                                 isDocumentDefault ? "document-material-default-" + materialRow.name : "",
                                 MaterialColorHex(materialRow.srgbColor),
                                 Vixen::RenderGraph::UiKit::ContrastingTextHex(materialRow.srgbColor),
                                 std::move(coverage),
                                 coverageStale});
        }
        const auto none = materialCoverage->counts.find(Vixen::SVO::kMaterialRefNone);
        if (none != materialCoverage->counts.end() && none->second != 0u) {
            std::string coverage = CoveragePercent(none->second, materialCoverage->totalSurfaceSamples);
            if (coverageStale) coverage += " measuring...";
            materials.push_back({std::to_string(Vixen::SVO::kMaterialRefNone), "none",
                                 "layer-" + std::to_string(selectedId) + "-material-none", "",
                                 MaterialColorHex(0x808080u),
                                 Vixen::RenderGraph::UiKit::ContrastingTextHex(0x808080u),
                                 std::move(coverage),
                                 coverageStale});
        }
        // Keep a measured-but-unused document default visible in the Outputs section. An
        // unmaterialed operand is transparent, so a default B is not part of the result when
        // another operand already carries material A; hiding B made the UI ambiguous about
        // whether the default was selected or simply unused.
        if (!documentDefaultMaterial.empty() && !defaultMaterialPublished) {
            const auto defaultRow = std::find_if(materialRows_.begin(), materialRows_.end(),
                [&](const MaterialRow& row) { return row.name == documentDefaultMaterial; });
            if (defaultRow != materialRows_.end()) {
                materials.push_back({std::to_string(defaultRow->slot), defaultRow->name,
                                     "layer-" + std::to_string(selectedId) + "-material-" + defaultRow->name,
                                     "document-material-default-" + defaultRow->name,
                                     MaterialColorHex(defaultRow->srgbColor),
                                     Vixen::RenderGraph::UiKit::ContrastingTextHex(defaultRow->srgbColor),
                                     "", coverageStale});
            }
        }
    }
    Vixen::App::RefreshEditorMaterialsView(*layersView_, materials);
    if (!primitivesPublished_) {
        primitivesPublished_ = true;
        PublishPickerPrimitives();
    }
}

void EditorApplication::PublishPickerPrimitives() {
    publishedPickerFilter_ = Vixen::App::EditorPickerFilter(*layersView_);
    if (nodePickerActive_) {
        Vixen::App::RefreshEditorPrimitivesView(*layersView_, {});
        Vixen::App::RefreshEditorPackRecipesView(*layersView_, {});
        Vixen::App::RefreshEditorMaterialsView(*layersView_, {});
        PublishNodePickerChoices();
        return;
    }
    Vixen::App::RefreshEditorPrimitivesView(*layersView_, PickerPrimitives(publishedPickerFilter_));
    Vixen::App::RefreshEditorPackRecipesView(
        *layersView_, PickerPackRecipes(pack_, openRecipeId_, publishedPickerFilter_));
    std::vector<Vixen::App::EditorMaterialData> materials;
    for (const auto& material : materialRows_) {
        if (Vixen::Editor::EditorDocumentModel::FilterRank(material.name, publishedPickerFilter_) < 0) continue;
        materials.push_back({std::to_string(material.slot), material.name,
                             "layer-" + std::to_string(doc_.LayerCount() == 0u ? 0u : doc_.LayerId(selectedLayer_)) +
                                 "-material-" + material.name,
                             "document-material-default-" + material.name,
                             MaterialColorHex(material.srgbColor),
                             Vixen::RenderGraph::UiKit::ContrastingTextHex(material.srgbColor)});
    }
    const uint32_t selectedLayerId = doc_.LayerCount() == 0u ? 0u : doc_.LayerId(selectedLayer_);
    if (publishedPickerFilter_.empty() ||
        Vixen::Editor::EditorDocumentModel::FilterRank("none", publishedPickerFilter_) >= 0) {
        materials.push_back({std::to_string(Vixen::SVO::kMaterialRefNone), "none",
                             "layer-" + std::to_string(selectedLayerId) + "-material-clear", {},
                             MaterialColorHex(0x808080u),
                             Vixen::RenderGraph::UiKit::ContrastingTextHex(0x808080u)});
    }
    Vixen::App::RefreshEditorMaterialsView(*layersView_, materials);
    Vixen::App::RefreshEditorNodeChoicesView(*layersView_, {}, false);
}

void EditorApplication::PublishNodePickerChoices() {
    std::vector<Vixen::App::EditorNodeChoiceData> choices;
    if (nodePickerLayer_ < doc_.LayerCount()) {
        Vixen::Editor::DocumentDiagnostic diagnostic;
        const auto* graph = doc_.GetLayerGraph(nodePickerLayer_, diagnostic);
        if (graph != nullptr && !graph->raw && nodePickerNode_ < graph->view.nodeCount) {
            const auto& layer = doc_.View().layers[nodePickerLayer_];
            const std::span<const Vixen::SVO::Recipe::SdfInstruction> program(
                layer.instructions, layer.header->instructionCount);
            struct RankedChoice {
                int rank;
                const Vixen::SVO::Recipe::SdfOpInfo* info;
            };
            std::vector<RankedChoice> ranked;
            const std::string filter = Vixen::App::EditorPickerFilter(*layersView_);
            const auto categoryName = [](Vixen::SVO::Recipe::SdfOpCategory category) {
                using Category = Vixen::SVO::Recipe::SdfOpCategory;
                switch (category) {
                    case Category::Control: return std::string("Control");
                    case Category::Domain: return std::string("Domain");
                    case Category::Vector: return std::string("Expression");
                    case Category::Primitive: return std::string("Primitive");
                    case Category::Combine: return std::string("Combine");
                    case Category::Modifier: return std::string("Modifier");
                    case Category::Input: return std::string("Input");
                    case Category::Expression: return std::string("Expression");
                }
                return std::string("Unknown");
            };
            const auto& node = graph->view.nodes[nodePickerNode_];
            for (const auto& info : Vixen::SVO::Recipe::SdfOpInfoTable) {
                if (info.opcode == static_cast<uint8_t>(Vixen::SVO::Recipe::SdfOpCode::ReadPort)) continue;
                std::vector<Vixen::SVO::Recipe::SdfInstruction> candidate(program.size() + 1u);
                uint32_t candidateCount = 0u;
                Vixen::SVO::Recipe::SdfGraphDiagnostic insertDiagnostic{};
                if (!Vixen::SVO::Recipe::InsertNodeAfter(
                        program, node.instructionIndex, info.opcode,
                        std::span<Vixen::SVO::Recipe::SdfInstruction>(candidate.data(), candidate.size()),
                        candidateCount, insertDiagnostic)) continue;
                const int rank = Vixen::Editor::EditorDocumentModel::FilterRank(info.name, filter);
                if (rank >= 0) ranked.push_back({rank, &info});
            }
            std::sort(ranked.begin(), ranked.end(), [](const RankedChoice& a, const RankedChoice& b) {
                return a.rank != b.rank ? a.rank < b.rank : std::string_view(a.info->name) < b.info->name;
            });
            for (uint32_t input = 0; input < doc_.ParameterCount(); ++input) {
                std::vector<Vixen::SVO::Recipe::SdfInstruction> grown;
                Vixen::Editor::DocumentDiagnostic refused;
                const std::string label = "Grow by input " + doc_.ParameterName(input);
                if (Vixen::Editor::EditorDocumentModel::FilterRank(label, filter) < 0 ||
                    !doc_.MakeGrownProgram(nodePickerLayer_, nodePickerNode_, input, grown, refused)) continue;
                choices.push_back({"GrowByInput", label, "Input",
                                   "layer-" + std::to_string(nodePickerLayer_) + "-node-" +
                                       std::to_string(nodePickerNode_) + "-grow-" + std::to_string(input)});
            }
            choices.reserve(choices.size() + ranked.size());
            for (const auto& choice : ranked) {
                choices.push_back({choice.info->name,
                                   Vixen::Editor::EditorDocumentModel::DisplayName(choice.info->name),
                                   categoryName(choice.info->category),
                                   "layer-" + std::to_string(nodePickerLayer_) + "-node-" +
                                       std::to_string(nodePickerNode_) + "-add-" + choice.info->name});
            }
        }
    }
    Vixen::App::RefreshEditorNodeChoicesView(*layersView_, choices, nodePickerActive_);
}

bool EditorApplication::PickerOpen() const {
    for (const auto& row : Panels().Dock().Rows().panels) {
        if (row.panel == kPickerPanelId) return row.visible;
    }
    return false;
}

void EditorApplication::ClosePicker() {
    AfterPanelVerb("close", Panels().Dock().Close(kPickerPanelId));
    nodePickerActive_ = false;
    Vixen::App::ClearEditorPickerFilter(*layersView_);
    PublishPickerPrimitives();
}

void EditorApplication::StepPicker() {
    // A closed flyout holds no filter: the next open lists everything.
    if (!PickerOpen() && !Vixen::App::EditorPickerFilter(*layersView_).empty()) {
        Vixen::App::ClearEditorPickerFilter(*layersView_);
    }
    // The picker's text field writes the filter as the user types; list what it now matches.
    if (Vixen::App::EditorPickerFilter(*layersView_) != publishedPickerFilter_) PublishPickerPrimitives();
}

void EditorApplication::StepDock() {
    using Vixen::AppFlow::Generated::FlowActionId;
    auto* graph = GetRenderGraph();
    auto* input = graph ? static_cast<Vixen::RenderGraph::InputNode*>(graph->GetInstanceByName("input_handler")) : nullptr;
    auto* ui = GetUiRenderNode();
    // Escape nothing consumed (a focused text field's own Escape cancels its edit first): close the dismissible
    // panel through the ordinary ClosePanel action.
    if (ui && ui->DrainCancelRequested()) {
        const std::string panel = Panels().Dock().TopDismissible();
        if (!panel.empty()) rt_.DispatchById(FlowActionId::ClosePanel, {{"panelId", panel}});
    }
    dockPointerCaptured_ = false;
    if (!input) return;
    const auto& state = input->GetInputState();
    const auto step = Panels().StepDrag(state.mousePosition.x, state.mousePosition.y, state.mouseButtons[0]);
    dockPointerCaptured_ = step.captured;
    using Kind = Vixen::RenderGraph::DockGesture::Kind;
    const auto whole = [](float value) { return std::to_string(static_cast<int>(std::lround(value))); };
    if (step.commit.kind == Kind::MovePanel) {
        const auto& rect = step.commit.rect;
        rt_.DispatchById(FlowActionId::FloatPanel, {{"panelId", step.commit.panel}, {"x", whole(rect.x)}, {"y", whole(rect.y)},
                                                    {"width", whole(rect.width)}, {"height", whole(rect.height)}});
    } else if (step.commit.kind == Kind::ResizeRegion) {
        rt_.DispatchById(FlowActionId::ResizeRegion, {{"region", std::string(Vixen::RenderGraph::DockRegionName(step.commit.region))},
                                                      {"size", whole(step.commit.size)}});
    }
}

void EditorApplication::SyncAfterDocumentMutation() {
    using Vixen::AppFlow::ViewNounKey;
    using Vixen::AppFlow::ViewNounId;
    const uint32_t mask = doc_.EnabledMask();
    layerProvider_.WriteU32(ViewNounKey{ViewNounId::EditorNouns_layerMask}, mask);
    rt_.Layers().SetLayerCount(doc_.LayerCount());
    rt_.Layers().SetMask(mask);
    dirty_ = true;
    lastLayerDiagnosticId_ = 0u;
    lastLayerDiagnostic_.clear();
    // A successful action supersedes the previous action's located refusal. Keep this generic at
    // the mutation seam so typed-filter adds, undo/redo, and node edits all clear stale status.
    ClearEditorError();
    RefreshLayersView();
}

void EditorApplication::ReconcileLayersView() {
    // Inc-B (design §4): the per-frame .changed<LayerMask>() reconcile. Returns nullopt on a
    // frame with no external change (the common case -- nothing to do); a value means
    // gaiaLayerEntity_'s LayerMask chunk was marked changed since the last call, and this IS the
    // current (already value-pushed) mask.
    const std::optional<uint32_t> reconciled = viewReconcile_.Reconcile(gaiaLayerEntity_);
    if (!reconciled.has_value()) return;

    // External mask writes are requests to the document model, which owns the layer state and
    // validates every accepted mutation. Restore the projection if the request contains bits
    // outside this document's admitted layer range.
    Vixen::Editor::DocumentDiagnostic diagnostic;
    const uint32_t previousMask = doc_.EnabledMask();
    if (!doc_.SetEnabledMask(*reconciled, diagnostic)) {
        VIXEN_LOG_WARNING(logger_, "[EditorApplication] ReconcileLayersView rejected external layer mask: " +
                         diagnostic.message);
        using Vixen::AppFlow::ViewNounKey;
        using Vixen::AppFlow::ViewNounId;
        layerProvider_.WriteU32(ViewNounKey{ViewNounId::EditorNouns_layerMask}, previousMask);
        rt_.Layers().SetMask(previousMask);
        RefreshLayersView();
        return;
    }

    rt_.Layers().SetMask(doc_.EnabledMask());
    if (doc_.EnabledMask() != previousMask) {
        dirty_ = true;
    }
    // VALUE-PUSH into the bound view (design §4) -- RefreshEditorLayersView's own DirtyVariable
    // call (EditorLayersView::PopulateFromDocument) is the "forward into RmlUi's own dirty tracking"
    // half of the loop. Harmless if this races the same-frame echo above (idempotent re-push,
    // DirtyVariable coalesces) -- see ViewReconcileNode.h's file header.
    RefreshLayersView();
}

void EditorApplication::ReplaceDocument(Vixen::Editor::EditorDocumentModel candidate) {
    doc_ = std::move(candidate);
    materialCoverageRevision_.fetch_add(1u, std::memory_order_acq_rel);
    std::atomic_store_explicit(&materialCoverage_,
                               std::shared_ptr<const EditorMaterialCoverageSnapshot>{},
                               std::memory_order_release);
    materialCoverageGeneration_.fetch_add(1u, std::memory_order_release);
    discardWarning_.reset();   // it named a revision of the old document
    // Every document counts its revisions from the start: the old document's picture is none of this one's.
    previewRevisionRequested_ = previewRevisionPresented_ = previewRevisionSerial_ = 0;
}

bool EditorApplication::LoadDocument(const std::string& path) {
    Vixen::Editor::EditorDocumentModel candidate;
    Vixen::Editor::DocumentDiagnostic diagnostic;
    if (!candidate.Load(path, diagnostic)) {
        ReportEditorDiagnostic(diagnostic);
        return false;
    }
    RegisterPackRecipeReferences(candidate);
    if (rt_.Load(nullptr, &layerProvider_) != Vixen::AppFlow::LoadResult::Ok) {
        ReportEditorError("AppFlowRuntime initial load failed");
        return false;
    }
    rt_.Layers().SetLayerCount(candidate.LayerCount());
    rt_.Layers().SetMask(candidate.EnabledMask());

    // Keep the Gaia view projection and AppFlow undo snapshot mask synchronized with the
    // candidate document's authored enabled state before committing that document.
    {
        using Vixen::AppFlow::ViewNounKey;
        using Vixen::AppFlow::ViewNounId;
        layerProvider_.WriteU32(ViewNounKey{ViewNounId::EditorNouns_layerMask}, candidate.EnabledMask());
    }

    ReplaceDocument(std::move(candidate));
    documentPath_ = path;
    ClearEditorError();
    if (doc_.MajorMaterialId() != 0u || doc_.MinorMaterialId() != 0u ||
        doc_.MajorMaterialPercent() != 0u) {
        ReportEditorError("located legacy VDC1 material fields (major/minor/percent) are ignored; author MaterialId on layer outputs or set a document default",
                          "LegacyDocumentMaterial");
    }
    if (!pendingReferenceDiagnostic_.empty()) {
        ReportEditorError(pendingReferenceDiagnostic_, "RecipeReference");
    }

    // Inc-A2: initial model->view population -- the editor layer view's bound "layers" array now
    // reflects the ACTUAL mask/names/ops of the freshly loaded document (was static markup with 3
    // hand-authored rows; see editor_layers.rml). A reload re-populates from scratch, same as the
    // SetLayerCount resync above.
    RefreshLayersView();

    channelGroupOpen_ = false;
    channelGroupLabel_.clear();
    RegisterAppFlowHandlers();
    std::error_code appFlowEc;
    appFlowMtime_ = std::filesystem::last_write_time(appFlowPath_, appFlowEc);
    appFlowMtimeInitialized_ = !appFlowEc;
    return true;
}

void EditorApplication::RegisterAppFlowHandlers() {
    // All editor mutations are dispatched through AppFlow, but the document model remains the
    // only authority: every forward and inverse callback calls its validated headless operation.
    using Vixen::AppFlow::Generated::FlowActionId;
    rt_.RegisterHandler(FlowActionId::ToggleLayer, [this](const Vixen::AppFlow::AppFlowRuntime::Params& p) {
        const uint32_t idx = ParseParam(p, "layerIndex");
        if (idx >= doc_.LayerCount()) {
            ReportEditorDiagnostic({Vixen::Editor::DocumentDiagnosticCode::InvalidLayerIndex,
                "ToggleLayer: layerIndex " + std::to_string(idx) + " is outside the " +
                std::to_string(doc_.LayerCount()) + " document layers"});
            return;
        }
        const bool wasEnabled = ((doc_.EnabledMask() >> idx) & 1u) != 0u;
        const bool nextEnabled = !wasEnabled;
        rt_.Stack().Dispatch(FlowActionId::ToggleLayer,
                             [this, idx, wasEnabled, nextEnabled](bool forward) {
                Vixen::Editor::DocumentDiagnostic diagnostic;
                if (!doc_.SetLayerEnabled(idx, forward ? nextEnabled : wasEnabled, diagnostic)) {
                    ReportEditorDiagnostic(diagnostic);
                    VIXEN_LOG_ERROR(logger_, "[EditorApplication] ToggleLayer operation failed: " +
                                   diagnostic.message);
                    return;
                }
                SyncAfterDocumentMutation();
            });
    });

    // CreateLayer and CreatePrimitiveLayer append one catalogue primitive at its declared defaults
    // (CreateLayer is the fixed Sphere shortcut; there is no hand-built layer body any more).
    const auto createPrimitiveLayer = [this](FlowActionId actionId, Vixen::SVO::Recipe::SdfOpCode primitive) -> bool {
        if (doc_.LayerCount() >= Vixen::Editor::EditorDocumentModel::kMaximumLayerCount) {
            ReportEditorDiagnostic({Vixen::Editor::DocumentDiagnosticCode::TooManyLayers,
                std::string(magic_enum::enum_name(actionId)) + ": the document already holds the maximum of " +
                std::to_string(Vixen::Editor::EditorDocumentModel::kMaximumLayerCount) + " layers"});
            return false;
        }
        Vixen::Editor::EditableDocumentLayer layer;
        Vixen::Editor::DocumentDiagnostic makeDiagnostic;
        // The default layer name is the presentation of the opcode name ("Capped Torus 4"); kMaximumLayerNameBytes
        // is 31, so a long display name is cut before the " <n>" suffix rather than refused.
        const std::string suffix = " " + std::to_string(doc_.LayerCount() + 1u);
        std::string baseName = Vixen::Editor::EditorDocumentModel::DisplayName(Vixen::SVO::Recipe::SdfOpCodeName(primitive));
        if (baseName.size() + suffix.size() > Vixen::Editor::EditorDocumentModel::kMaximumLayerNameBytes) {
            baseName.resize(Vixen::Editor::EditorDocumentModel::kMaximumLayerNameBytes - suffix.size());
        }
        if (!Vixen::Editor::EditorDocumentModel::MakePrimitiveLayer(primitive, baseName + suffix, layer, makeDiagnostic)) {
            ReportEditorDiagnostic(makeDiagnostic);
            return false;
        }
        // R872.9 Q1: the layer lands visible, sized from the document's bounds and placed on the selected layer's
        // surface (EditorDocumentModel::PlaceNewPrimitive). Placement and insert are one ActionStack entry.
        const uint32_t previousSelection = selectedLayer_;
        if (!doc_.PlaceNewPrimitive(layer, previousSelection, makeDiagnostic)) {
            ReportEditorDiagnostic(makeDiagnostic);
            return false;
        }
        const uint32_t index = doc_.LayerCount();
        rt_.Stack().Dispatch(actionId, [this, layer, index, previousSelection](bool forward) {
            Vixen::Editor::DocumentDiagnostic diagnostic;
            const bool ok = forward
                ? doc_.InsertLayer(index, layer, diagnostic)
                : doc_.DeleteLayer(index, nullptr, diagnostic);
            if (!ok) {
                ReportEditorDiagnostic(diagnostic);
                VIXEN_LOG_ERROR(logger_, "[EditorApplication] CreateLayer operation failed: " + diagnostic.message);
                return;
            }
            // The new layer is selected; undo gives the selection back.
            selectedLayer_ = forward ? index : previousSelection;
            SyncAfterDocumentMutation();
        });
        return true;
    };
    rt_.RegisterHandler(FlowActionId::CreateLayer, [createPrimitiveLayer](const Vixen::AppFlow::AppFlowRuntime::Params&) {
        createPrimitiveLayer(FlowActionId::CreateLayer, Vixen::SVO::Recipe::SdfOpCode::Sphere);
    });
    rt_.RegisterHandler(FlowActionId::CreatePrimitiveLayer, [this, createPrimitiveLayer](const Vixen::AppFlow::AppFlowRuntime::Params& p) {
        std::string name;
        Vixen::SVO::Recipe::SdfOpCode primitive{};
        if (!ParseTextParam(p, "primitive", name) || !Vixen::SVO::Recipe::FindSdfOpCode(name, primitive)) {
            ReportEditorDiagnostic({Vixen::Editor::DocumentDiagnosticCode::InvalidPrimitive,
                "CreatePrimitiveLayer: '" + name + "' is not an opcode name in the recipe op catalogue"});
            return;
        }
        // A layer added from the flyout (click on a row) dismisses it; the document edit is already recorded.
        if (createPrimitiveLayer(FlowActionId::CreatePrimitiveLayer, primitive) && PickerOpen()) ClosePicker();
    });
    // Enter in the flyout's filter field: add the best match and close. A view verb: the only ActionStack entry is
    // the layer it adds. No match is a refusal (status line) and the flyout stays open.
    rt_.RegisterHandler(FlowActionId::ChoosePrimitive, [this, createPrimitiveLayer](const Vixen::AppFlow::AppFlowRuntime::Params& p) {
        std::string filter;
        ParseTextParam(p, "filter", filter);
        const auto matches = PickerPrimitives(filter);
        Vixen::SVO::Recipe::SdfOpCode primitive{};
        if (matches.empty() || !Vixen::SVO::Recipe::FindSdfOpCode(matches.front().name, primitive)) {
            ReportEditorDiagnostic({Vixen::Editor::DocumentDiagnosticCode::InvalidPrimitive,
                "ChoosePrimitive: no primitive matches '" + filter + "'"});
            return;
        }
        if (createPrimitiveLayer(FlowActionId::CreatePrimitiveLayer, primitive) && PickerOpen()) ClosePicker();
    });

    // R872.6: insert one pack recipe as a reference layer. The reference row and its InvokeRecipe
    // layer are one undo entry; an absent row is removed again by undo after the layer is deleted.
    rt_.RegisterHandler(FlowActionId::InsertRecipeReference, [this](const Vixen::AppFlow::AppFlowRuntime::Params& p) {
        std::string recipeId;
        if (!ParseTextParam(p, "recipe", recipeId) || recipeId.empty()) {
            ReportEditorDiagnostic({Vixen::Editor::DocumentDiagnosticCode::InvalidReferenceId,
                                    "InsertRecipeReference: recipe id is required"});
            return;
        }
        if (!pack_.Configured()) {
            ReportEditorError("InsertRecipeReference: recipe '" + recipeId + "' needs a pack",
                              "NeedsPack");
            return;
        }
        if (pack_.Find(recipeId) == nullptr) {
            ReportEditorDiagnostic({Vixen::Editor::DocumentDiagnosticCode::ReferenceNotFound,
                                    "InsertRecipeReference: pack has no recipe '" + recipeId + "'"});
            return;
        }
        const bool existed = std::find(doc_.References().begin(), doc_.References().end(), recipeId) !=
                             doc_.References().end();
        if (!existed && doc_.References().size() >= 32u) {
            ReportEditorDiagnostic({Vixen::Editor::DocumentDiagnosticCode::TooManyReferences,
                                    "InsertRecipeReference: the document already has 32 references"});
            return;
        }
        const uint32_t previousSelection = selectedLayer_;
        const std::string layerName = "Recipe " + recipeId.substr(0, 24u);
        const uint32_t index = doc_.LayerCount();
        rt_.Stack().Dispatch(FlowActionId::InsertRecipeReference,
                             [this, recipeId, existed, previousSelection, layerName, index](bool forward) {
            Vixen::Editor::DocumentDiagnostic diagnostic;
            if (forward && !existed &&
                !doc_.AddReference(recipeId, diagnostic)) {
                ReportEditorDiagnostic(diagnostic);
                return;
            }
            if (!forward) {
                if (!doc_.DeleteLayer(index, nullptr, diagnostic)) {
                    ReportEditorDiagnostic(diagnostic);
                    return;
                }
                if (!existed && !doc_.RemoveReference(recipeId, diagnostic)) {
                    ReportEditorDiagnostic(diagnostic);
                    return;
                }
                selectedLayer_ = previousSelection;
                SyncAfterDocumentMutation();
                return;
            }
            Vixen::Editor::EditableDocumentLayer layer;
            if (!doc_.MakeRecipeReferenceLayer(recipeId, layerName, layer, diagnostic) ||
                !doc_.PlaceNewPrimitive(layer, previousSelection, diagnostic) ||
                !doc_.InsertLayer(index, layer, diagnostic)) {
                if (!existed) {
                    Vixen::Editor::DocumentDiagnostic ignored;
                    doc_.RemoveReference(recipeId, ignored);
                }
                ReportEditorDiagnostic(diagnostic);
                return;
            }
            selectedLayer_ = index;
            SyncAfterDocumentMutation();
        });
        if (PickerOpen()) ClosePicker();
    });

    rt_.RegisterHandler(FlowActionId::DeleteLayer, [this](const Vixen::AppFlow::AppFlowRuntime::Params& p) {
        const uint32_t index = ParseParam(p, "layerIndex");
        if (doc_.LayerCount() <= 1u) {
            ReportEditorDiagnostic({Vixen::Editor::DocumentDiagnosticCode::InvalidLayerIndex,
                "DeleteLayer: a document must retain one rule layer"});
            return;
        }
        Vixen::Editor::LayerSnapshot removed;
        Vixen::Editor::DocumentDiagnostic diagnostic;
        if (!doc_.GetLayerSnapshot(index, removed, diagnostic) || !doc_.CanDeleteLayer(index, diagnostic)) {
            ReportEditorDiagnostic(diagnostic);
            return;
        }
        rt_.Stack().Dispatch(FlowActionId::DeleteLayer, [this, removed](bool forward) {
            Vixen::Editor::DocumentDiagnostic opDiagnostic;
            const bool ok = forward
                ? doc_.DeleteLayer(removed.index, nullptr, opDiagnostic)
                : doc_.InsertLayer(removed, opDiagnostic);
            if (!ok) {
                ReportEditorDiagnostic(opDiagnostic);
                VIXEN_LOG_ERROR(logger_, "[EditorApplication] DeleteLayer operation failed: " + opDiagnostic.message);
                return;
            }
            SyncAfterDocumentMutation();
        });
    });

    const auto duplicateLayer = [this](FlowActionId actionId, uint32_t index) {
        Vixen::Editor::LayerSnapshot copy;
        Vixen::Editor::DocumentDiagnostic diagnostic;
        if (!doc_.MakeDuplicate(index, copy, diagnostic)) {
            ReportEditorDiagnostic(diagnostic);
            return;
        }
        rt_.Stack().Dispatch(actionId, [this, copy, previousSelection = selectedLayer_](bool forward) {
            Vixen::Editor::DocumentDiagnostic opDiagnostic;
            const bool ok = forward
                ? doc_.InsertLayer(copy, opDiagnostic)
                : doc_.DeleteLayer(copy.index, nullptr, opDiagnostic);
            if (!ok) {
                ReportEditorDiagnostic(opDiagnostic);
                VIXEN_LOG_ERROR(logger_, "[EditorApplication] DuplicateLayer operation failed: " + opDiagnostic.message);
                return;
            }
            selectedLayer_ = forward ? copy.index : previousSelection;
            SyncAfterDocumentMutation();
        });
    };
    rt_.RegisterHandler(FlowActionId::DuplicateLayer, [duplicateLayer](const Vixen::AppFlow::AppFlowRuntime::Params& p) {
        duplicateLayer(FlowActionId::DuplicateLayer, ParseParam(p, "layerIndex"));
    });
    rt_.RegisterHandler(FlowActionId::DuplicateSelectedLayer, [this, duplicateLayer](const Vixen::AppFlow::AppFlowRuntime::Params&) {
        duplicateLayer(FlowActionId::DuplicateSelectedLayer, selectedLayer_);
    });

    auto registerMove = [this](FlowActionId actionId, bool up) {
        rt_.RegisterHandler(actionId, [this, actionId, up](const Vixen::AppFlow::AppFlowRuntime::Params& p) {
            const uint32_t from = ParseParam(p, "layerIndex");
            if (from >= doc_.LayerCount() || (up && from == 0u) ||
                (!up && from + 1u >= doc_.LayerCount())) {
                ReportEditorDiagnostic({Vixen::Editor::DocumentDiagnosticCode::InvalidLayerIndex,
                    "MoveLayer: layer " + std::to_string(from) + " cannot move " + (up ? "up" : "down") +
                    " in a document of " + std::to_string(doc_.LayerCount()) + " layers"});
                return;
            }
            const uint32_t to = up ? from - 1u : from + 1u;
            rt_.Stack().Dispatch(actionId, [this, from, to](bool forward) {
                Vixen::Editor::DocumentDiagnostic diagnostic;
                if (!doc_.MoveLayer(forward ? from : to, forward ? to : from, diagnostic)) {
                    lastLayerDiagnosticId_ = doc_.LayerId(from);
                    lastLayerDiagnostic_ = diagnostic.message;
                    ReportEditorDiagnostic(diagnostic);
                    VIXEN_LOG_ERROR(logger_, "[EditorApplication] MoveLayer operation failed: " + diagnostic.message);
                    RefreshLayersView();
                    return;
                }
                SyncAfterDocumentMutation();
            });
        });
    };
    registerMove(FlowActionId::MoveLayerUp, true);
    registerMove(FlowActionId::MoveLayerDown, false);

    auto registerProgramFieldEdit = [this](FlowActionId actionId, bool increase) {
        rt_.RegisterHandler(actionId, [this, actionId, increase](const Vixen::AppFlow::AppFlowRuntime::Params& p) {
            const uint32_t layerIndex = ParseParam(p, "layerIndex");
            constexpr uint32_t kInstruction = 0u;
            constexpr uint32_t kData0 = 3u;
            float before = 0.0f;
            Vixen::Editor::DocumentDiagnostic diagnostic;
            if (!doc_.GetLayerProgramField(layerIndex, kInstruction, kData0, before, diagnostic)) {
                ReportEditorDiagnostic(diagnostic);
                return;
            }
            const float after = before + (increase ? 0.25f : -0.25f);
            if (!std::isfinite(after) || after == before) return;
            rt_.Stack().Dispatch(actionId, [this, layerIndex, before, after,
                                            kInstruction, kData0](bool forward) {
                Vixen::Editor::DocumentDiagnostic opDiagnostic;
                if (!doc_.SetLayerProgramField(layerIndex, kInstruction, kData0,
                                               forward ? after : before, opDiagnostic)) {
                    ReportEditorDiagnostic(opDiagnostic);
                    VIXEN_LOG_ERROR(logger_, "[EditorApplication] EditProgramField operation failed: " + opDiagnostic.message);
                    return;
                }
                SyncAfterDocumentMutation();
            });
        });
    };
    registerProgramFieldEdit(FlowActionId::EditProgramFieldUp, true);
    registerProgramFieldEdit(FlowActionId::EditProgramFieldDown, false);

    auto registerParameterEdit = [this](FlowActionId actionId, bool increase) {
        rt_.RegisterHandler(actionId, [this, actionId, increase](const Vixen::AppFlow::AppFlowRuntime::Params& p) {
            const uint32_t index = ParseParam(p, "parameterIndex");
            if (index >= doc_.ParameterCount()) {
                ReportEditorDiagnostic({Vixen::Editor::DocumentDiagnosticCode::InvalidParameterValue,
                    "AdjustParameter: parameterIndex " + std::to_string(index) + " is outside the " +
                    std::to_string(doc_.ParameterCount()) + " document parameters"});
                return;
            }
            const float span = doc_.ParameterMax(index) - doc_.ParameterMin(index);
            const float step = span > 0.0f ? span / 8.0f : 0.1f;
            CommitParameter(actionId, index, doc_.ParameterValue(index) + (increase ? step : -step));
        });
    };
    registerParameterEdit(FlowActionId::AdjustParameterUp, true);
    registerParameterEdit(FlowActionId::AdjustParameterDown, false);

    // Typed entry: the value lands on the same CommitParameter path the +/- buttons use (clamped to the
    // declared range, one ActionStack entry, nothing recorded when the value does not change).
    rt_.RegisterHandler(FlowActionId::SetParameter, [this](const Vixen::AppFlow::AppFlowRuntime::Params& p) {
        const uint32_t index = ParseParam(p, "parameterIndex");
        const auto value = ParseFloatParam(p, "value");
        if (index >= doc_.ParameterCount() || !value) {
            ReportEditorDiagnostic({Vixen::Editor::DocumentDiagnosticCode::InvalidParameterValue,
                "SetParameter: needs a parameterIndex inside the " + std::to_string(doc_.ParameterCount()) +
                " document parameters and a finite numeric value"});
            return;
        }
        CommitParameter(FlowActionId::SetParameter, index, *value);
    });
    rt_.RegisterHandler(FlowActionId::ResetParameter, [this](const Vixen::AppFlow::AppFlowRuntime::Params& p) {
        const uint32_t index = ParseParam(p, "parameterIndex");
        if (index >= doc_.ParameterCount()) return;
        CommitParameter(FlowActionId::ResetParameter, index, doc_.ParameterDefault(index));
    });
    // Pressing a parameter's value label starts a drag-scrub; StepParameterScrub (Update) turns the held
    // drag into SetParameter dispatches inside one undo group.
    rt_.RegisterHandler(FlowActionId::ScrubParameter, [this](const Vixen::AppFlow::AppFlowRuntime::Params& p) {
        const uint32_t index = ParseParam(p, "parameterIndex");
        if (index >= doc_.ParameterCount() || scrub_.active) return;
        scrub_ = ParameterScrub{true, index, doc_.ParameterValue(index), -1.0f, false};
    });

    // Camera actions are not document edits: no ActionStack entry, the node's live orbit state changes.
    rt_.RegisterHandler(FlowActionId::OrbitCamera, [this](const Vixen::AppFlow::AppFlowRuntime::Params& p) {
        const auto dYaw = ParseFloatParam(p, "dYaw");
        const auto dPitch = ParseFloatParam(p, "dPitch");
        if (auto* camera = EditorCamera(); camera && dYaw && dPitch) camera->OrbitBy(*dYaw, *dPitch);
    });
    rt_.RegisterHandler(FlowActionId::PanCamera, [this](const Vixen::AppFlow::AppFlowRuntime::Params& p) {
        const auto dx = ParseFloatParam(p, "dx");
        const auto dy = ParseFloatParam(p, "dy");
        if (auto* camera = EditorCamera(); camera && dx && dy) {
            camera->PanBy(*dx, *dy);
            cameraPlacedByUser_ = true;
        }
    });
    rt_.RegisterHandler(FlowActionId::ZoomCamera, [this](const Vixen::AppFlow::AppFlowRuntime::Params& p) {
        const auto delta = ParseFloatParam(p, "delta");
        if (auto* camera = EditorCamera(); camera && delta) {
            camera->ZoomBy(*delta);
            cameraPlacedByUser_ = true;
        }
    });
    rt_.RegisterHandler(FlowActionId::FrameAsset, [this](const Vixen::AppFlow::AppFlowRuntime::Params&) {
        // FrameAsset is an authoring action over the current document, not a replay of the
        // bounds captured when the file was opened.
        Vixen::SVO::RecipeRegistry::RecipeEntry entry;
        Vixen::Editor::DocumentDiagnostic diagnostic;
        const auto snapshot = doc_.CaptureBakeSnapshot();
        if (FlattenOpenDocument(entry, snapshot, diagnostic)) {
            SetCameraFrame(FrameEditorDocument(entry));
        } else {
            ReportEditorDiagnostic(diagnostic);
            ApplyCameraFrame();
        }
    });
    rt_.RegisterHandler(FlowActionId::SetViewAngle, [this](const Vixen::AppFlow::AppFlowRuntime::Params& p) {
        SetViewAngle(ParseParam(p, "index"));
    });
    rt_.RegisterHandler(FlowActionId::SelectViewAngle0, [this](const Vixen::AppFlow::AppFlowRuntime::Params&) { SetViewAngle(0); });
    rt_.RegisterHandler(FlowActionId::SelectViewAngle1, [this](const Vixen::AppFlow::AppFlowRuntime::Params&) { SetViewAngle(1); });
    rt_.RegisterHandler(FlowActionId::SelectViewAngle2, [this](const Vixen::AppFlow::AppFlowRuntime::Params&) { SetViewAngle(2); });
    rt_.RegisterHandler(FlowActionId::SelectViewAngle3, [this](const Vixen::AppFlow::AppFlowRuntime::Params&) { SetViewAngle(3); });
    rt_.RegisterHandler(FlowActionId::SelectLookdevState0, [this](const Vixen::AppFlow::AppFlowRuntime::Params&) { SetLookdevStateIndex(0); });
    rt_.RegisterHandler(FlowActionId::SelectLookdevState1, [this](const Vixen::AppFlow::AppFlowRuntime::Params&) { SetLookdevStateIndex(1); });
    rt_.RegisterHandler(FlowActionId::SelectLookdevState2, [this](const Vixen::AppFlow::AppFlowRuntime::Params&) { SetLookdevStateIndex(2); });
    rt_.RegisterHandler(FlowActionId::SelectLookdevState3, [this](const Vixen::AppFlow::AppFlowRuntime::Params&) { SetLookdevStateIndex(3); });

    // E3: typed layer edits. Each accepted edit is one ActionStack entry whose inverse restores the exact
    // prior value (the prior program for a placement, so even a hand-authored Transform comes back
    // byte-for-byte). A refused value records nothing.
    using EditFn = std::function<bool(Vixen::Editor::DocumentDiagnostic&)>;
    const auto recordEdit = [this](FlowActionId actionId, const char* label, EditFn forward, EditFn inverse) {
        rt_.Stack().Dispatch(actionId, [this, label, forward, inverse](bool isForward) {
            Vixen::Editor::DocumentDiagnostic opDiagnostic;
            if (!(isForward ? forward : inverse)(opDiagnostic)) {
                ReportEditorDiagnostic(opDiagnostic);
                VIXEN_LOG_ERROR(logger_, std::string("[EditorApplication] ") + label + " operation failed: " + opDiagnostic.message);
                return;
            }
            SyncAfterDocumentMutation();
        });
    };
    const auto refuse = [this](const char* label, const std::string& why) {
        ReportEditorError(std::string(label) + ": " + why, "RefusedEdit");
    };
    // The document's inputs as a set. Each edit is checked before it is recorded, so a refused one leaves no undo step.
    rt_.RegisterHandler(FlowActionId::CreateParameter, [this, recordEdit](const Vixen::AppFlow::AppFlowRuntime::Params& p) {
        std::string name;
        ParseTextParam(p, "name", name);
        Vixen::Editor::DocumentParameter added;
        Vixen::Editor::DocumentDiagnostic diagnostic;
        if (!doc_.MakeParameter(name, added, diagnostic)) { ReportEditorDiagnostic(diagnostic); return; }
        lastEditorError_.clear();
        recordEdit(FlowActionId::CreateParameter, "CreateParameter",
            [this, added, index = doc_.ParameterCount()](auto& d) { return doc_.InsertParameter(index, added, d); },
            [this, index = doc_.ParameterCount()](auto& d) { return doc_.DeleteParameter(index, d); });
    });
    rt_.RegisterHandler(FlowActionId::DeleteParameter, [this, recordEdit](const Vixen::AppFlow::AppFlowRuntime::Params& p) {
        const uint32_t index = ParseParam(p, "parameterIndex");
        Vixen::Editor::DocumentParameter removed;
        Vixen::Editor::DocumentDiagnostic diagnostic;
        if (!doc_.CanDeleteParameter(index, diagnostic) || !doc_.GetParameter(index, removed, diagnostic)) {
            ReportEditorDiagnostic(diagnostic);
            return;
        }
        lastEditorError_.clear();
        recordEdit(FlowActionId::DeleteParameter, "DeleteParameter",
            [this, index](auto& d) { return doc_.DeleteParameter(index, d); },
            [this, index, removed](auto& d) { return doc_.InsertParameter(index, removed, d); });
    });
    const auto changeInput = [this, recordEdit](FlowActionId actionId, const char* label, uint32_t index, const auto& change) {
        Vixen::Editor::DocumentParameter before;
        Vixen::Editor::DocumentDiagnostic diagnostic;
        if (!doc_.GetParameter(index, before, diagnostic)) { ReportEditorDiagnostic(diagnostic); return; }
        auto after = before;
        if (!change(after, diagnostic) || !doc_.CanHoldParameter(after, index, diagnostic)) {
            ReportEditorDiagnostic(diagnostic);
            return;
        }
        lastEditorError_.clear();
        recordEdit(actionId, label,
            [this, index, after](auto& d) { return doc_.SetParameter(index, after, d); },
            [this, index, before](auto& d) { return doc_.SetParameter(index, before, d); });
    };
    rt_.RegisterHandler(FlowActionId::RenameParameter, [changeInput](const Vixen::AppFlow::AppFlowRuntime::Params& p) {
        std::string name;
        ParseTextParam(p, "name", name);
        changeInput(FlowActionId::RenameParameter, "RenameParameter", ParseParam(p, "parameterIndex"),
                    [&](Vixen::Editor::DocumentParameter& input, auto& d) {
                        return Vixen::Editor::EditorDocumentModel::SetParameterName(input, name, d);
                    });
    });
    rt_.RegisterHandler(FlowActionId::SetParameterRange, [changeInput](const Vixen::AppFlow::AppFlowRuntime::Params& p) {
        changeInput(FlowActionId::SetParameterRange, "SetParameterRange", ParseParam(p, "parameterIndex"),
                    [&](Vixen::Editor::DocumentParameter& input, auto& d) {
                        const auto minimum = ParseFloatParam(p, "minimum");
                        const auto maximum = ParseFloatParam(p, "maximum");
                        if (!minimum || !maximum) {
                            d = {Vixen::Editor::DocumentDiagnosticCode::InvalidParameterValue,
                                 "SetParameterRange: needs a numeric minimum and maximum"};
                            return false;
                        }
                        input.header.minValue = *minimum;
                        input.header.maxValue = *maximum;
                        return true;
                    });
    });
    rt_.RegisterHandler(FlowActionId::GrowNodeByInput, [this, recordEdit](const Vixen::AppFlow::AppFlowRuntime::Params& p) {
        const uint32_t layerIndex = ParseParam(p, "layerIndex");
        Vixen::Editor::DocumentDiagnostic diagnostic;
        Vixen::Editor::EditableDocumentLayer before;
        std::vector<Vixen::SVO::Recipe::SdfInstruction> grown;
        if (!doc_.GetLayer(layerIndex, before, diagnostic) ||
            !doc_.MakeGrownProgram(layerIndex, ParseParam(p, "afterNode"), ParseParam(p, "parameterIndex"), grown, diagnostic)) {
            ReportEditorDiagnostic(diagnostic);
            return;
        }
        lastEditorError_.clear();
        recordEdit(FlowActionId::GrowNodeByInput, "GrowNodeByInput",
            [this, layerIndex, grown](auto& d) { return doc_.SetLayerProgram(layerIndex, grown, d); },
            [this, layerIndex, before](auto& d) { return doc_.RestoreLayerProgram(layerIndex, before, d); });
        if (PickerOpen()) ClosePicker();
    });
    // R874.3: id 47 remains reserved for the retired VDC1 document-material edit.
    // It is intentionally not registered; the generated runtime reports an
    // unimplemented action instead of mutating the legacy header fields.
    rt_.RegisterHandler(FlowActionId::SetLayerProvide,
        [this, recordEdit, refuse](const Vixen::AppFlow::AppFlowRuntime::Params& p) {
        uint32_t layerId = 0u;
        uint32_t provide = 0u;
        if (!ParseIndexParam(p, "layer", layerId) || !ParseIndexParam(p, "provide", provide) || provide > 1u) {
            refuse("SetLayerProvide", "needs a layer id and provide value 0 or 1");
            return;
        }
        uint32_t index = 0u;
        if (!doc_.LayerIndexForId(layerId, index)) {
            refuse("SetLayerProvide", "layer id " + std::to_string(layerId) + " does not exist");
            return;
        }
        const bool before = doc_.View().layers[index].header->op == 4u;
        const bool after = provide != 0u;
        if (before == after) return;
        recordEdit(FlowActionId::SetLayerProvide, "SetLayerProvide",
                   [this, layerId, after](Vixen::Editor::DocumentDiagnostic& d) {
                       return doc_.SetLayerProvide(layerId, after, d);
                   },
                   [this, layerId, before](Vixen::Editor::DocumentDiagnostic& d) {
                       return doc_.SetLayerProvide(layerId, before, d);
                   });
    });
    rt_.RegisterHandler(FlowActionId::AddWire,
        [this, recordEdit, refuse](const Vixen::AppFlow::AppFlowRuntime::Params& p) {
        uint32_t reader = 0u;
        uint32_t source = 0u;
        std::string input;
        std::string port;
        if (!ParseIndexParam(p, "readerLayer", reader) || !ParseTextParam(p, "input", input) ||
            !ParseIndexParam(p, "sourceLayer", source) || !ParseTextParam(p, "port", port)) {
            refuse("AddWire", "needs readerLayer, input, sourceLayer, and port");
            return;
        }
        const auto wiresBefore = doc_.Wires();
        recordEdit(FlowActionId::AddWire, "AddWire",
                   [this, reader, input, source, port, wiresBefore](Vixen::Editor::DocumentDiagnostic& d) {
                       const auto found = std::find_if(doc_.Wires().begin(), doc_.Wires().end(),
                                                       [reader, &input](const Vixen::Editor::LayerWire& wire) {
                                                           return wire.readerLayerId == reader && wire.input == input;
                                                       });
                       const bool hadExisting = found != doc_.Wires().end();
                       if (hadExisting && !doc_.RemoveWire(reader, input, d)) return false;
                       if (doc_.AddWire(reader, input, source, port, d)) return true;
                       if (hadExisting) {
                           Vixen::Editor::DocumentDiagnostic restoreDiagnostic;
                           doc_.RestoreWires(wiresBefore, restoreDiagnostic);
                       }
                       return false;
                   },
                   [this, wiresBefore](Vixen::Editor::DocumentDiagnostic& d) {
                       return doc_.RestoreWires(wiresBefore, d);
                   });
    });
    rt_.RegisterHandler(FlowActionId::RemoveWire,
        [this, recordEdit, refuse](const Vixen::AppFlow::AppFlowRuntime::Params& p) {
        uint32_t reader = 0u;
        std::string input;
        if (!ParseIndexParam(p, "readerLayer", reader) || !ParseTextParam(p, "input", input)) {
            refuse("RemoveWire", "needs readerLayer and input");
            return;
        }
        const auto found = std::find_if(doc_.Wires().begin(), doc_.Wires().end(),
                                        [reader, &input](const Vixen::Editor::LayerWire& wire) {
                                            return wire.readerLayerId == reader && wire.input == input;
                                        });
        if (found == doc_.Wires().end()) {
            refuse("RemoveWire", "no matching wire exists");
            return;
        }
        const uint32_t source = found->sourceLayerId;
        const std::string port = found->output;
        recordEdit(FlowActionId::RemoveWire, "RemoveWire",
                   [this, reader, input](Vixen::Editor::DocumentDiagnostic& d) {
                       return doc_.RemoveWire(reader, input, d);
                   },
                   [this, reader, input, source, port](Vixen::Editor::DocumentDiagnostic& d) {
                       return doc_.AddWire(reader, input, source, port, d);
                   });
    });
    rt_.RegisterHandler(FlowActionId::InsertPortRead,
        [this, recordEdit, refuse](const Vixen::AppFlow::AppFlowRuntime::Params& p) {
        uint32_t layerId = 0u;
        uint32_t afterNode = 0u;
        std::string source;
        if (!ParseIndexParam(p, "layer", layerId) || !ParseIndexParam(p, "afterNode", afterNode) ||
            !ParseTextParam(p, "source", source)) {
            refuse("InsertPortRead", "needs layer, afterNode, and source");
            return;
        }
        uint32_t index = 0u;
        Vixen::Editor::DocumentDiagnostic diagnostic;
        if (!doc_.LayerIndexForId(layerId, index)) {
            refuse("InsertPortRead", "layer id does not exist");
            return;
        }
        Vixen::Editor::EditableDocumentLayer before;
        if (!doc_.GetLayer(index, before, diagnostic)) { refuse("InsertPortRead", diagnostic.message); return; }
        recordEdit(FlowActionId::InsertPortRead, "InsertPortRead",
                   [this, layerId, afterNode, source](Vixen::Editor::DocumentDiagnostic& d) {
                       return doc_.InsertPortRead(layerId, afterNode, source, d);
                   },
                   [this, layerId, index, before = std::move(before)](Vixen::Editor::DocumentDiagnostic& d) {
                       if (!doc_.RestoreLayerProgram(index, before, d)) return false;
                       return doc_.RemoveWire(layerId, "read", d);
                   });
    });
    rt_.RegisterHandler(FlowActionId::SoloLayer,
        [this, refuse](const Vixen::AppFlow::AppFlowRuntime::Params& p) {
        uint32_t layerId = 0u;
        if (!ParseIndexParam(p, "layer", layerId)) {
            refuse("SoloLayer", "needs a layer id");
            return;
        }
        Vixen::Editor::DocumentDiagnostic diagnostic;
        const bool clear = doc_.SoloLayerId().has_value() && *doc_.SoloLayerId() == layerId;
        const bool accepted = clear ? (doc_.ClearSoloLayer(), true)
                                    : doc_.SetSoloLayer(layerId, diagnostic);
        if (!accepted) {
            ReportEditorDiagnostic(diagnostic);
            return;
        }
        ClearEditorError();
        RefreshLayersView();
    });

    // R872.11/R872.12: material edits use the same document reference table as recipe content,
    // but the pack table is the authority for whether a string is selectable. Each accepted
    // dispatch enters the ordinary ActionStack exactly once; the model supplies the byte-stable
    // inverse by adding/removing the typed MaterialRef/Attach suffix.
    const auto materialSlot = [this](const std::string& id, uint32_t& slot) {
        for (const auto& row : materialRows_) {
            if (row.name == id) {
                slot = row.slot;
                return true;
            }
        }
        return false;
    };
    rt_.RegisterHandler(FlowActionId::SetLayerMaterial,
        [this, recordEdit, refuse, materialSlot](const Vixen::AppFlow::AppFlowRuntime::Params& p) {
        uint32_t layerId = 0u;
        std::string material;
        if (!ParseIndexParam(p, "layer", layerId) || !ParseTextParam(p, "material", material) || material.empty()) {
            refuse("SetLayerMaterial", "needs a layer id and material content id");
            return;
        }
        uint32_t slot = 0u;
        if (!materialSlot(material, slot)) {
            refuse("SetLayerMaterial", "unknown material '" + material + "' at the material control");
            return;
        }
        Vixen::Editor::DocumentDiagnostic diagnostic;
        std::string before;
        if (!doc_.GetLayerMaterial(layerId, before, diagnostic)) {
            refuse("SetLayerMaterial", diagnostic.message);
            return;
        }
        if (before == material) return;
        recordEdit(FlowActionId::SetLayerMaterial, "SetLayerMaterial",
                   [this, layerId, material](Vixen::Editor::DocumentDiagnostic& d) {
                       return doc_.SetLayerMaterial(layerId, material, d);
                   },
                   [this, layerId, before](Vixen::Editor::DocumentDiagnostic& d) {
                       return before.empty() ? doc_.ClearLayerMaterial(layerId, d)
                                             : doc_.SetLayerMaterial(layerId, before, d);
                   });
    });
    rt_.RegisterHandler(FlowActionId::ClearLayerMaterial,
        [this, recordEdit, refuse](const Vixen::AppFlow::AppFlowRuntime::Params& p) {
        uint32_t layerId = 0u;
        if (!ParseIndexParam(p, "layer", layerId)) {
            refuse("ClearLayerMaterial", "needs a layer id");
            return;
        }
        Vixen::Editor::DocumentDiagnostic diagnostic;
        std::string before;
        if (!doc_.GetLayerMaterial(layerId, before, diagnostic)) {
            refuse("ClearLayerMaterial", diagnostic.message);
            return;
        }
        if (before.empty()) return;
        recordEdit(FlowActionId::ClearLayerMaterial, "ClearLayerMaterial",
                   [this, layerId](Vixen::Editor::DocumentDiagnostic& d) {
                       return doc_.ClearLayerMaterial(layerId, d);
                   },
                   [this, layerId, before](Vixen::Editor::DocumentDiagnostic& d) {
                       return doc_.SetLayerMaterial(layerId, before, d);
                   });
    });
    rt_.RegisterHandler(FlowActionId::SetLayerMaterialFromInput,
        [this, refuse](const Vixen::AppFlow::AppFlowRuntime::Params& p) {
        uint32_t layerId = 0u;
        std::string parameter;
        if (!ParseIndexParam(p, "layer", layerId) || !ParseTextParam(p, "parameter", parameter) || parameter.empty()) {
            refuse("SetLayerMaterialFromInput", "needs a layer id and parameter name");
            return;
        }
        // VDC1 currently admits only scalar float parameters. Keep the action live and located
        // until the typed parameter reader/writer grows the material type; it must never guess a
        // numeric material id from an unrelated float.
        refuse("SetLayerMaterialFromInput",
               "parameter '" + parameter + "' is not a material-typed input");
    });
    rt_.RegisterHandler(FlowActionId::SetDocumentDefaultMaterial,
        [this, recordEdit, refuse, materialSlot](const Vixen::AppFlow::AppFlowRuntime::Params& p) {
        std::string material;
        if (!ParseTextParam(p, "material", material)) {
            refuse("SetDocumentDefaultMaterial", "needs a material content id or an empty value to clear");
            return;
        }
        uint32_t slot = 0u;
        if (!material.empty() && !materialSlot(material, slot)) {
            refuse("SetDocumentDefaultMaterial", "unknown material '" + material + "' at the default control");
            return;
        }
        const std::string before = doc_.DocumentDefaultMaterial();
        if (before == material) return;
        recordEdit(FlowActionId::SetDocumentDefaultMaterial, "SetDocumentDefaultMaterial",
                   [this, material](Vixen::Editor::DocumentDiagnostic& d) {
                       return doc_.SetDocumentDefaultMaterial(material, d);
                   },
                   [this, before](Vixen::Editor::DocumentDiagnostic& d) {
                       return doc_.SetDocumentDefaultMaterial(before, d);
                   });
    });
    const auto setBlend = [this, recordEdit, refuse](FlowActionId actionId, uint32_t index, float radius) {
        Vixen::Editor::DocumentDiagnostic diagnostic;
        if (index >= doc_.LayerCount()) { refuse("SetLayerBlend", "layer index " + std::to_string(index) + " is outside the document"); return; }
        if (!Vixen::Editor::EditorDocumentModel::ValidateBlendRadius(radius, diagnostic)) { refuse("SetLayerBlend", diagnostic.message); return; }
        const float before = doc_.View().layers[index].header->blendRadius;
        if (before == radius) return;
        recordEdit(actionId, "SetLayerBlend",
                   [this, index, radius](Vixen::Editor::DocumentDiagnostic& d) { return doc_.SetLayerBlendRadius(index, radius, d); },
                   [this, index, before](Vixen::Editor::DocumentDiagnostic& d) { return doc_.SetLayerBlendRadius(index, before, d); });
        lastEditorError_.clear();
    };
    const auto setTransform = [this, recordEdit, refuse](FlowActionId actionId, uint32_t index,
                                                         const Vixen::Editor::LayerTransform& next) {
        Vixen::Editor::DocumentDiagnostic diagnostic;
        Vixen::Editor::EditableDocumentLayer layerBefore;
        if (!doc_.GetLayer(index, layerBefore, diagnostic)) { refuse("SetLayerTransform", diagnostic.message); return; }
        if (!Vixen::Editor::EditorDocumentModel::ValidateLayerTransform(next, diagnostic)) { refuse("SetLayerTransform", diagnostic.message); return; }
        Vixen::Editor::LayerTransform current;
        doc_.GetLayerTransform(index, current, diagnostic);
        if (current.position == next.position && current.rotationDegrees == next.rotationDegrees &&
            current.scale == next.scale) return;
        recordEdit(actionId, "SetLayerTransform",
                   [this, index, next](Vixen::Editor::DocumentDiagnostic& d) { return doc_.SetLayerTransform(index, next, d); },
                   [this, index, before = std::move(layerBefore)](Vixen::Editor::DocumentDiagnostic& d) {
                       return doc_.RestoreLayerProgram(index, before, d); });
        lastEditorError_.clear();
    };

    // R872.1: one catalogue argument of the layer's primitive. The inverse is the exact program snapshot.
    const auto setPrimitiveField = [this, recordEdit, refuse](FlowActionId actionId, uint32_t index,
                                                              const std::string& field,
                                                              const std::array<float, 4>& value) {
        Vixen::Editor::DocumentDiagnostic diagnostic;
        Vixen::Editor::EditableDocumentLayer layerBefore;
        if (!doc_.GetLayer(index, layerBefore, diagnostic)) { refuse("SetLayerPrimitiveField", diagnostic.message); return; }
        std::array<float, 4> current{};
        if (!doc_.GetLayerPrimitiveField(index, field, current, diagnostic)) { refuse("SetLayerPrimitiveField", diagnostic.message); return; }
        // Apply the model's own value rules first so a refused value records nothing.
        std::vector<Vixen::Editor::PrimitiveFieldInfo> fields;
        doc_.GetLayerPrimitiveFields(index, fields, diagnostic);
        for (const auto& candidate : fields) {
            if (field == candidate.name &&
                !Vixen::Editor::EditorDocumentModel::ValidatePrimitiveField(candidate, value, diagnostic)) {
                refuse("SetLayerPrimitiveField", diagnostic.message);
                return;
            }
        }
        if (current == value) return;
        recordEdit(actionId, "SetLayerPrimitiveField",
                   [this, index, field, value](Vixen::Editor::DocumentDiagnostic& d) { return doc_.SetLayerPrimitiveField(index, field, value, d); },
                   [this, index, before = std::move(layerBefore)](Vixen::Editor::DocumentDiagnostic& d) {
                       return doc_.RestoreLayerProgram(index, before, d); });
        lastEditorError_.clear();
    };
    const auto setNodeArgument = [this, recordEdit, refuse](FlowActionId actionId, uint32_t layerIndex,
                                                            uint32_t nodeIndex, const std::string& field,
                                                            const std::array<float, 4>& value) {
        Vixen::Editor::DocumentDiagnostic diagnostic;
        Vixen::Editor::EditableDocumentLayer layerBefore;
        if (!doc_.GetLayer(layerIndex, layerBefore, diagnostic)) {
            refuse("SetNodeArgument", diagnostic.message);
            return;
        }
        recordEdit(actionId, "SetNodeArgument",
                   [this, layerIndex, nodeIndex, field, value](Vixen::Editor::DocumentDiagnostic& d) {
                       return doc_.SetNodeArgument(layerIndex, nodeIndex, field, value, d);
                   },
                   [this, layerIndex, before = std::move(layerBefore)](
                       Vixen::Editor::DocumentDiagnostic& d) {
                       return doc_.RestoreLayerProgram(layerIndex, before, d);
                   });
        lastEditorError_.clear();
    };
    rt_.RegisterHandler(FlowActionId::SetLayerBlend, [this, setBlend, refuse](const Vixen::AppFlow::AppFlowRuntime::Params& p) {
        uint32_t index = 0;
        float radius = 0.0f;
        if (!ParseIndexParam(p, "layerIndex", index) || !ParseFloatParam(p, "radius", radius)) {
            refuse("SetLayerBlend", "needs an integer layerIndex and a numeric radius");
            return;
        }
        setBlend(FlowActionId::SetLayerBlend, index, radius);
    });

    rt_.RegisterHandler(FlowActionId::SetNodeArgument,
                        [this, setNodeArgument, refuse](const Vixen::AppFlow::AppFlowRuntime::Params& p) {
        uint32_t layerIndex = 0;
        uint32_t nodeIndex = 0;
        std::string field;
        if (!ParseIndexParam(p, "layerIndex", layerIndex) || !ParseIndexParam(p, "node", nodeIndex) ||
            !ParseTextParam(p, "field", field)) {
            refuse("SetNodeArgument", "needs layerIndex, node, and field");
            return;
        }
        std::array<float, 4> value{};
        for (size_t i = 0; i < value.size(); ++i) {
            const char* names[4] = {"x", "y", "z", "w"};
            (void)ParseFloatParam(p, names[i], value[i]);
        }
        setNodeArgument(FlowActionId::SetNodeArgument, layerIndex, nodeIndex, field, value);
    });

    const auto registerNodeStructuralEdit = [this, recordEdit, refuse](
        FlowActionId actionId, const char* label, uint32_t layerIndex,
        uint32_t first, uint32_t last, std::string op) {
        Vixen::Editor::DocumentDiagnostic diagnostic;
        Vixen::Editor::EditableDocumentLayer layerBefore;
        if (!doc_.GetLayer(layerIndex, layerBefore, diagnostic)) {
            refuse(label, diagnostic.message);
            return;
        }
        const auto wiresBefore = doc_.Wires();
        recordEdit(actionId, label,
                   [this, actionId, layerIndex, first, last, op](Vixen::Editor::DocumentDiagnostic& d) {
                       if (actionId == FlowActionId::InsertNodeAfter)
                           return doc_.InsertNodeAfter(layerIndex, first, op, d);
                       if (actionId == FlowActionId::RemoveNode)
                           return doc_.RemoveNode(layerIndex, first, d);
                       return doc_.WrapNodes(layerIndex, first, last, op, d);
                   },
                   [this, layerIndex, before = std::move(layerBefore), wiresBefore](
                       Vixen::Editor::DocumentDiagnostic& d) {
                       if (!doc_.RestoreLayerProgram(layerIndex, before, d)) return false;
                       if (doc_.Wires().size() == wiresBefore.size() &&
                           std::equal(doc_.Wires().begin(), doc_.Wires().end(), wiresBefore.begin(),
                                      [](const auto& a, const auto& b) {
                                          return a.readerLayerId == b.readerLayerId &&
                                                 a.sourceLayerId == b.sourceLayerId &&
                                                 a.type == b.type && a.input == b.input && a.output == b.output;
                                      })) return true;
                       return doc_.RestoreWires(wiresBefore, d);
                   });
        if (actionId == FlowActionId::InsertNodeAfter && PickerOpen()) ClosePicker();
    };

    rt_.RegisterHandler(FlowActionId::InsertNodeAfter,
                        [this, registerNodeStructuralEdit, refuse](const Vixen::AppFlow::AppFlowRuntime::Params& p) {
        uint32_t layerIndex = 0;
        uint32_t node = 0;
        std::string op;
        if (!ParseIndexParam(p, "layerIndex", layerIndex) || !ParseIndexParam(p, "afterNode", node) ||
            !ParseTextParam(p, "op", op)) {
            refuse("InsertNodeAfter", "needs layerIndex, afterNode, and op");
            return;
        }
        registerNodeStructuralEdit(FlowActionId::InsertNodeAfter, "InsertNodeAfter", layerIndex,
                                   node, node, std::move(op));
    });
    rt_.RegisterHandler(FlowActionId::RemoveNode,
                        [this, registerNodeStructuralEdit, refuse](const Vixen::AppFlow::AppFlowRuntime::Params& p) {
        uint32_t layerIndex = 0;
        uint32_t node = 0;
        if (!ParseIndexParam(p, "layerIndex", layerIndex) || !ParseIndexParam(p, "node", node)) {
            refuse("RemoveNode", "needs layerIndex and node");
            return;
        }
        registerNodeStructuralEdit(FlowActionId::RemoveNode, "RemoveNode", layerIndex, node, node, {});
    });
    rt_.RegisterHandler(FlowActionId::WrapNodes,
                        [this, registerNodeStructuralEdit, refuse](const Vixen::AppFlow::AppFlowRuntime::Params& p) {
        uint32_t layerIndex = 0;
        uint32_t first = 0;
        uint32_t last = 0;
        std::string op;
        if (!ParseIndexParam(p, "layerIndex", layerIndex) || !ParseIndexParam(p, "first", first) ||
            !ParseIndexParam(p, "last", last) || !ParseTextParam(p, "op", op)) {
            refuse("WrapNodes", "needs layerIndex, first, last, and op");
            return;
        }
        registerNodeStructuralEdit(FlowActionId::WrapNodes, "WrapNodes", layerIndex, first, last, std::move(op));
    });
    rt_.RegisterHandler(FlowActionId::ExpandNode,
                        [this, refuse](const Vixen::AppFlow::AppFlowRuntime::Params& p) {
        uint32_t layerIndex = 0;
        uint32_t nodeIndex = 0;
        if (!ParseIndexParam(p, "layerIndex", layerIndex) || !ParseIndexParam(p, "node", nodeIndex)) {
            refuse("ExpandNode", "needs layerIndex and node");
            return;
        }
        if (layerIndex >= doc_.LayerCount()) {
            refuse("ExpandNode", "layer index " + std::to_string(layerIndex) + " is outside the document");
            return;
        }
        Vixen::Editor::DocumentDiagnostic diagnostic;
        const auto* graph = doc_.GetLayerGraph(layerIndex, diagnostic);
        if (!graph || graph->raw || nodeIndex >= graph->view.nodeCount) {
            refuse("ExpandNode", graph && graph->raw
                                      ? Vixen::Editor::EditorDocumentModel::GraphDiagnosticMessage(graph->diagnostic)
                                      : diagnostic.message);
            return;
        }
        selectedLayer_ = layerIndex;
        expandedNode_ = nodeIndex;
        lastEditorError_.clear();
        RefreshLayersView();
    });

    rt_.RegisterHandler(FlowActionId::RenameLayer, [this, recordEdit, refuse](const Vixen::AppFlow::AppFlowRuntime::Params& p) {
        uint32_t index = 0;
        std::string name;
        if (!ParseIndexParam(p, "layerIndex", index) || !ParseTextParam(p, "name", name)) {
            refuse("RenameLayer", "needs an integer layerIndex and a name");
            return;
        }
        Vixen::Editor::DocumentDiagnostic diagnostic;
        if (index >= doc_.LayerCount()) { refuse("RenameLayer", "layer index " + std::to_string(index) + " is outside the document"); return; }
        if (!Vixen::Editor::EditorDocumentModel::ValidateLayerName(name, diagnostic)) { refuse("RenameLayer", diagnostic.message); return; }
        const std::string before = doc_.LayerName(index);
        if (before == name) return;
        recordEdit(FlowActionId::RenameLayer, "RenameLayer",
                   [this, index, name](Vixen::Editor::DocumentDiagnostic& d) { return doc_.SetLayerName(index, name, d); },
                   [this, index, before](Vixen::Editor::DocumentDiagnostic& d) { return doc_.SetLayerName(index, before, d); });
        lastEditorError_.clear();
    });

    rt_.RegisterHandler(FlowActionId::SetLayerTransform, [this, setTransform, refuse](const Vixen::AppFlow::AppFlowRuntime::Params& p) {
        static constexpr const char* kFields[9] = {"px", "py", "pz", "rx", "ry", "rz", "sx", "sy", "sz"};
        uint32_t index = 0;
        if (!ParseIndexParam(p, "layerIndex", index)) {
            refuse("SetLayerTransform", "needs an integer layerIndex");
            return;
        }
        // A component the call does not name keeps the layer's current value, so one typed field can set one
        // component; a named component must be a number.
        Vixen::Editor::DocumentDiagnostic diagnostic;
        Vixen::Editor::LayerTransform next;
        if (!doc_.GetLayerTransform(index, next, diagnostic)) { refuse("SetLayerTransform", diagnostic.message); return; }
        std::array<float, 9> values{next.position[0], next.position[1], next.position[2],
                                    next.rotationDegrees[0], next.rotationDegrees[1], next.rotationDegrees[2],
                                    next.scale[0], next.scale[1], next.scale[2]};
        for (size_t f = 0; f < values.size(); ++f) {
            bool named = false;
            for (const auto& [n, v] : p) if (n == kFields[f]) named = true;
            if (named && !ParseFloatParam(p, kFields[f], values[f])) {
                refuse("SetLayerTransform", std::string(kFields[f]) + " is not a finite number");
                return;
            }
        }
        next.position = {values[0], values[1], values[2]};
        next.rotationDegrees = {values[3], values[4], values[5]};
        next.scale = {values[6], values[7], values[8]};
        setTransform(FlowActionId::SetLayerTransform, index, next);
    });

    rt_.RegisterHandler(FlowActionId::NudgeLayerField, [this, setBlend, setTransform, setPrimitiveField, refuse](const Vixen::AppFlow::AppFlowRuntime::Params& p) {
        uint32_t index = 0;
        std::string field;
        if (!ParseIndexParam(p, "layerIndex", index) || !ParseTextParam(p, "field", field)) {
            refuse("NudgeLayerField", "needs an integer layerIndex and a field");
            return;
        }
        const size_t dash = field.rfind('-');
        const std::string key = dash == std::string::npos ? field : field.substr(0, dash);
        const std::string direction = dash == std::string::npos ? std::string{} : field.substr(dash + 1);
        if (direction != "up" && direction != "down") {
            refuse("NudgeLayerField", "field '" + field + "' must end in -up or -down");
            return;
        }
        const float sign = direction == "up" ? 1.0f : -1.0f;
        if (key == "blend") {
            if (index >= doc_.LayerCount()) { refuse("NudgeLayerField", "layer index " + std::to_string(index) + " is outside the document"); return; }
            const float before = doc_.View().layers[index].header->blendRadius;
            setBlend(FlowActionId::NudgeLayerField, index, std::max(0.0f, before + sign * kBlendStep));
            return;
        }
        // "<argument>.<component>": one component of the layer's catalogue primitive argument.
        if (const size_t dot = key.find('.'); dot != std::string::npos) {
            const std::string argument = key.substr(0, dot);
            const std::string component = key.substr(dot + 1);
            static constexpr const char* kComponentKeys[4] = {"x", "y", "z", "w"};
            size_t slotComponent = 4;
            for (size_t c = 0; c < 4; ++c) if (component == kComponentKeys[c]) slotComponent = c;
            Vixen::Editor::DocumentDiagnostic diagnostic;
            std::vector<Vixen::Editor::PrimitiveFieldInfo> fields;
            if (!doc_.GetLayerPrimitiveFields(index, fields, diagnostic)) { refuse("NudgeLayerField", diagnostic.message); return; }
            for (const auto& candidate : fields) {
                if (argument != candidate.name) continue;
                if (slotComponent >= candidate.width) { refuse("NudgeLayerField", "field '" + key + "' has no such component"); return; }
                std::array<float, 4> next = candidate.value;
                float stepped = next[slotComponent] + sign * kPrimitiveStep;
                if (candidate.hasRange) stepped = std::clamp(stepped, candidate.minimum, candidate.maximum);
                if (stepped == next[slotComponent]) return;
                next[slotComponent] = stepped;
                setPrimitiveField(FlowActionId::NudgeLayerField, index, argument, next);
                return;
            }
            refuse("NudgeLayerField", "the layer's primitive has no field '" + argument + "'");
            return;
        }
        static constexpr const char* kKeys[9] = {"px", "py", "pz", "rx", "ry", "rz", "sx", "sy", "sz"};
        size_t slot = 9;
        for (size_t f = 0; f < 9; ++f) if (key == kKeys[f]) slot = f;
        if (slot == 9) { refuse("NudgeLayerField", "unknown field '" + key + "'"); return; }
        Vixen::Editor::DocumentDiagnostic diagnostic;
        Vixen::Editor::LayerTransform next;
        if (!doc_.GetLayerTransform(index, next, diagnostic)) { refuse("NudgeLayerField", diagnostic.message); return; }
        const size_t axis = slot % 3u;
        if (slot < 3u) next.position[axis] += sign * kPositionStep;
        else if (slot < 6u) next.rotationDegrees[axis] += sign * kRotationStepDegrees;
        else next.scale[axis] = std::max(kMinimumScale, next.scale[axis] + sign * kScaleStep);
        setTransform(FlowActionId::NudgeLayerField, index, next);
    });

    // R872.1: the layer's combine op by its generated layer-op table name. The inverse restores the whole
    // program and op through the exact snapshot of the layer.
    rt_.RegisterHandler(FlowActionId::SetLayerOp, [this, recordEdit, refuse](const Vixen::AppFlow::AppFlowRuntime::Params& p) {
        uint32_t index = 0;
        std::string name;
        if (!ParseIndexParam(p, "layerIndex", index) || !ParseTextParam(p, "op", name)) {
            refuse("SetLayerOp", "needs an integer layerIndex and an op name");
            return;
        }
        if (index >= doc_.LayerCount()) { refuse("SetLayerOp", "layer index " + std::to_string(index) + " is outside the document"); return; }
        const Vixen::SVO::Recipe::SdfLayerOp* entry = nullptr;
        for (const auto& candidate : Vixen::SVO::Recipe::SdfLayerOpTable) {
            // The table names are canonical ("Subtract"); input is matched ignoring case.
            const std::string_view known = candidate.name;
            if (known.size() == name.size() &&
                std::equal(known.begin(), known.end(), name.begin(), [](char a, char b) {
                    return std::tolower(static_cast<unsigned char>(a)) == std::tolower(static_cast<unsigned char>(b)); })) {
                entry = &candidate;
            }
        }
        if (entry == nullptr) { refuse("SetLayerOp", "'" + name + "' is not in the layer-op table"); return; }
        const uint8_t before = doc_.View().layers[index].header->op;
        const uint8_t after = entry->layerOp;
        if (before == after) return;
        recordEdit(FlowActionId::SetLayerOp, "SetLayerOp",
                   [this, index, after](Vixen::Editor::DocumentDiagnostic& d) { return doc_.SetLayerOp(index, after, d); },
                   [this, index, before](Vixen::Editor::DocumentDiagnostic& d) { return doc_.SetLayerOp(index, before, d); });
        lastEditorError_.clear();
    });

    rt_.RegisterHandler(FlowActionId::SetLayerPrimitiveField, [this, setPrimitiveField, refuse](const Vixen::AppFlow::AppFlowRuntime::Params& p) {
        uint32_t index = 0;
        std::string field;
        if (!ParseIndexParam(p, "layerIndex", index) || !ParseTextParam(p, "field", field)) {
            refuse("SetLayerPrimitiveField", "needs an integer layerIndex and a field");
            return;
        }
        std::array<float, 4> value{};
        std::array<bool, 4> present{};
        static constexpr const char* kComponents[4] = {"x", "y", "z", "w"};
        for (size_t c = 0; c < 4; ++c) {
            bool hasParam = false;
            for (const auto& [n, v] : p) if (n == kComponents[c]) hasParam = true;
            if (!hasParam) continue;
            if (!ParseFloatParam(p, kComponents[c], value[c])) {
                refuse("SetLayerPrimitiveField", std::string("component ") + kComponents[c] + " is not a number");
                return;
            }
            present[c] = true;
        }
        std::vector<Vixen::Editor::PrimitiveFieldInfo> fields;
        Vixen::Editor::DocumentDiagnostic diagnostic;
        if (!doc_.GetLayerPrimitiveFields(index, fields, diagnostic)) { refuse("SetLayerPrimitiveField", diagnostic.message); return; }
        for (const auto& candidate : fields) {
            if (field != candidate.name) continue;
            // A component the call does not name keeps the field's current value, so one typed field can set
            // one component of a vector argument.
            for (uint32_t c = 0; c < candidate.width && c < 4u; ++c) {
                if (!present[c]) value[c] = candidate.value[c];
            }
        }
        setPrimitiveField(FlowActionId::SetLayerPrimitiveField, index, field, value);
    });

    rt_.RegisterHandler(FlowActionId::SelectLayer, [this, refuse](const Vixen::AppFlow::AppFlowRuntime::Params& p) {
        uint32_t index = 0;
        if (!ParseIndexParam(p, "layerIndex", index) || index >= doc_.LayerCount()) {
            refuse("SelectLayer", "needs a layerIndex inside the document");
            return;
        }
        selectedLayer_ = index;
        RefreshLayersView();
    });

    // The runtime reload (fresh undo history) must not happen inside the runtime's own dispatch, so the
    // request is applied by Update(), as OpenRecipe's is.
    rt_.RegisterHandler(FlowActionId::ReopenSaved, [this, refuse](const Vixen::AppFlow::AppFlowRuntime::Params&) {
        if (lastSavedPath_.empty()) { refuse("ReopenSaved", "requires a successful save first"); return; }
        pendingReopenSaved_ = true;
    });

    // R765: open a pack recipe by content id. Opening replaces the document and reloads the AppFlow
    // runtime (fresh undo history), which must not happen inside the runtime's own dispatch, so the
    // request is validated here and applied by Update().
    rt_.RegisterHandler(FlowActionId::OpenRecipe, [this](const Vixen::AppFlow::AppFlowRuntime::Params& p) {
        std::string recipeId;
        for (const auto& [name, value] : p) if (name == "recipeId") recipeId = value;
        FinishTextCompile(/*wait=*/true);
        pack_.Refresh();
        if (pack_.Find(recipeId) == nullptr) {
            ReportEditorError("OpenRecipe: the open pack has no recipe '" + recipeId + "'");
            VIXEN_LOG_WARNING(logger_, "[EditorApplication] " + lastEditorError_);
            return;
        }
        if (MayDiscardChanges("open the recipe '" + recipeId + "'")) pendingOpenRecipe_ = recipeId;
    });

    rt_.RegisterHandler(FlowActionId::SaveRecipeAs, [this, refuse](const Vixen::AppFlow::AppFlowRuntime::Params& p) {
        std::string name;
        if (!ParseTextParam(p, "name", name)) { refuse("SaveRecipeAs", "needs a name"); return; }
        pendingSaveRecipeAs_ = name;
    });

    rt_.RegisterHandler(FlowActionId::Undo, [this](const Vixen::AppFlow::AppFlowRuntime::Params&) {
        if (channelGroupOpen_) {
            ReportEditorError("Undo: refused while the undo group '" + channelGroupLabel_ + "' is open", "GroupOpen");
            return;
        }
        rt_.Stack().Undo();
    });
    rt_.RegisterHandler(FlowActionId::Redo, [this](const Vixen::AppFlow::AppFlowRuntime::Params&) {
        if (channelGroupOpen_) {
            ReportEditorError("Redo: refused while the undo group '" + channelGroupLabel_ + "' is open", "GroupOpen");
            return;
        }
        rt_.Stack().Redo();
    });
    rt_.RegisterHandler(FlowActionId::Save, [this](const Vixen::AppFlow::AppFlowRuntime::Params&) {
        if (!SaveDocument()) {
            VIXEN_LOG_ERROR(logger_, "[EditorApplication] SaveDocument failed: " + lastEditorError_);
        }
    });
    rt_.RegisterHandler(FlowActionId::Return, [this](const Vixen::AppFlow::AppFlowRuntime::Params&) {
        rt_.NavPop();
    });

    // R766: panel layout verbs. They change the dock, not the document: no ActionStack entry.
    using Params = Vixen::AppFlow::AppFlowRuntime::Params;
    using Vixen::RenderGraph::DockResult;
    const auto param = [](const Params& p, std::string_view name) {
        for (const auto& [key, value] : p) if (key == name) return value;
        return std::string{};
    };
    const auto intParam = [param](const Params& p, std::string_view name, int& out) {
        const std::string text = param(p, name);
        const auto parsed = std::from_chars(text.data(), text.data() + text.size(), out);
        return !text.empty() && parsed.ec == std::errc{} && parsed.ptr == text.data() + text.size();
    };
    rt_.RegisterHandler(FlowActionId::OpenPanel, [this, param](const Params& p) {
        // A flyout opened by a click lands beside the control that was clicked; a scripted dispatch has no such
        // control and opens at the panel's own rect.
        std::string panelId = param(p, "panelId");
        bool openedNodePicker = false;
        if (panelId.rfind("node-picker-", 0) == 0) {
            const std::string_view suffix(panelId.data() + 12, panelId.size() - 12);
            const size_t dash = suffix.find('-');
            uint32_t layer = 0;
            uint32_t node = 0;
            const auto layerEnd = suffix.data() + (dash == std::string_view::npos ? 0 : dash);
            const auto layerParse = std::from_chars(suffix.data(), layerEnd, layer);
            const auto nodeBegin = dash == std::string_view::npos ? suffix.data() : suffix.data() + dash + 1;
            const auto nodeParse = std::from_chars(nodeBegin, suffix.data() + suffix.size(), node);
            if (dash != std::string_view::npos && layerParse.ec == std::errc{} && layerParse.ptr == layerEnd &&
                nodeParse.ec == std::errc{} && nodeParse.ptr == suffix.data() + suffix.size()) {
                Vixen::Editor::DocumentDiagnostic diagnostic;
                const auto* graph = doc_.GetLayerGraph(layer, diagnostic);
                if (graph != nullptr && !graph->raw && node < graph->view.nodeCount) {
                    nodePickerLayer_ = layer;
                    nodePickerNode_ = node;
                    nodePickerActive_ = true;
                    openedNodePicker = true;
                    PublishPickerPrimitives();
                    panelId = kPickerPanelId;
                }
            }
        }
        // A normal Layers Add click starts a fresh layer/pack picker.  The node picker is a
        // mode of the same panel, so clear that mode even when the preceding node-row click
        // dismissed the panel before its structural handler observed PickerOpen().
        if (panelId == kPickerPanelId && !openedNodePicker) {
            nodePickerActive_ = false;
            Vixen::App::ClearEditorPickerFilter(*layersView_);
            PublishPickerPrimitives();
        }
        AfterPanelVerb("open", Panels().OpenAnchored(panelId, clickAnchorElementId_));
    });
    rt_.RegisterHandler(FlowActionId::ClosePanel, [this, param](const Params& p) {
        const std::string panelId = param(p, "panelId");
        AfterPanelVerb("close", Panels().Dock().Close(panelId));
        if (panelId == kPickerPanelId) {
            nodePickerActive_ = false;
            Vixen::App::ClearEditorPickerFilter(*layersView_);
            PublishPickerPrimitives();
        }
    });
    rt_.RegisterHandler(FlowActionId::FocusPanel, [this, param](const Params& p) {
        AfterPanelVerb("focus", Panels().Dock().Focus(param(p, "panelId")));
    });
    rt_.RegisterHandler(FlowActionId::MovePanel, [this, param](const Params& p) {
        const auto region = Vixen::RenderGraph::ParseDockRegion(param(p, "region"));
        AfterPanelVerb("move", region ? Panels().Dock().Move(param(p, "panelId"), *region) : DockResult::UnknownRegion);
    });
    rt_.RegisterHandler(FlowActionId::SplitPanel, [this, param](const Params& p) {
        const auto region = Vixen::RenderGraph::ParseDockRegion(param(p, "region"));
        AfterPanelVerb("split", region ? Panels().Dock().Split(param(p, "panelId"), *region) : DockResult::UnknownRegion);
    });
    rt_.RegisterHandler(FlowActionId::FloatPanel, [this, param, intParam](const Params& p) {
        int x = 0, y = 0, w = 0, h = 0;
        if (!intParam(p, "x", x) || !intParam(p, "y", y) || !intParam(p, "width", w) || !intParam(p, "height", h)) {
            AfterPanelVerb("float", DockResult::InvalidSize);
            return;
        }
        AfterPanelVerb("float", Panels().Dock().Float(param(p, "panelId"),
            {static_cast<float>(x), static_cast<float>(y), static_cast<float>(w), static_cast<float>(h)}));
    });
    rt_.RegisterHandler(FlowActionId::ResizeRegion, [this, param, intParam](const Params& p) {
        const auto region = Vixen::RenderGraph::ParseDockRegion(param(p, "region"));
        int size = 0;
        if (!region || !intParam(p, "size", size)) {
            AfterPanelVerb("resize", region ? DockResult::InvalidSize : DockResult::UnknownRegion);
            return;
        }
        AfterPanelVerb("resize", Panels().Dock().Resize(*region, static_cast<float>(size)));
    });
    rt_.RegisterHandler(FlowActionId::ResetLayout, [this](const Params&) {
        Panels().Dock().ResetToDefaults();
        AfterPanelVerb("reset", DockResult::Ok);
    });
}

namespace {
nlohmann::json UiReloadFileJson(const Vixen::RenderGraph::UiReloadFileResult& file) {
    nlohmann::json json{{"file", file.file}, {"ok", file.ok}};
    if (!file.ok) json["error"] = {{"line", file.line}, {"column", file.column}, {"message", file.message}};
    return json;
}
}  // namespace

void EditorApplication::PollAppFlowFile() {
    constexpr long kPollIntervalTicks = 15;
    if ((updateTick_ % kPollIntervalTicks) != 0) return;

    std::error_code ec;
    const auto mtime = std::filesystem::last_write_time(appFlowPath_, ec);
    if (ec) {
        if (appFlowMtimeInitialized_) {
            VIXEN_LOG_WARNING(logger_, "[EditorApplication] AppFlow watch: cannot stat '" + appFlowPath_ + "'");
        }
        return;
    }
    if (!appFlowMtimeInitialized_) {
        appFlowMtime_ = mtime;
        appFlowMtimeInitialized_ = true;
        return;
    }
    if (mtime == appFlowMtime_) return;

    // Consume this mtime once even when the candidate is rejected. This preserves the running
    // state on parse failure and prevents a broken save from retry-spamming every poll; the next
    // editor save produces a new mtime and a fresh candidate.
    appFlowMtime_ = mtime;

    std::string error;
    if (!ReloadAppFlowData(error)) {
        VIXEN_LOG_ERROR(logger_, "[EditorApplication] " + error);
        RecordAppFlowEvent("appflow.reloaded", {{"ok", false}, {"forced", false}, {"file", appFlowPath_}, {"message", error}});
        return;
    }
    VIXEN_LOG_INFO(logger_, "[EditorApplication] AppFlow reloaded from '" + appFlowPath_ + "'");
    RecordAppFlowEvent("appflow.reloaded", {{"ok", true}, {"forced", false}, {"file", appFlowPath_}});
}

bool EditorApplication::ReloadAppFlowData(std::string& error) {
    const auto declaredShape = Vixen::AppFlow::AppFlowBlobFile::ReadDeclaredShapeHash(appFlowPath_);
    if (declaredShape.has_value() && *declaredShape != Vixen::AppFlow::Generated::kAppFlowShapeHash) {
        error = "facade change alters the interface/graph → rebuild required; keeping the running compiled-in state";
        return false;
    }

    auto blob = Vixen::AppFlow::AppFlowBlobFile::Load(appFlowPath_);
    if (!blob.has_value()) {
        error = "AppFlow reload rejected: parse failure of '" + appFlowPath_ + "'; keeping the running state";
        return false;
    }
    if (blob->ShapeHash() != Vixen::AppFlow::Generated::kAppFlowShapeHash) {
        // Defensive gate in addition to AppFlowBlobFile::Parse()'s fail-closed validation.
        error = "facade change alters the interface/graph → rebuild required; keeping the running compiled-in state";
        return false;
    }

    // AppFlowRuntime::Load() validates and builds fresh primitives before committing them. The
    // parsed blob is a local candidate and may be destroyed immediately after this call: runtime
    // primitives deep-own the pointer-bearing generated fields they retain.
    // Reload, not Load: the running flow state, the undo history and the handlers stay (an agent editing a key
    // default must not lose the document's undo stack); only triggers, key defaults and data targets are replaced.
    if (rt_.Reload(&blob->View(), &layerProvider_) != Vixen::AppFlow::LoadResult::Ok) {
        error = "AppFlow reload rejected: validation failure; keeping the running state";
        return false;
    }
    RegisterAppFlowHandlers();
    appFlowBlob_ = std::move(*blob);
    // Consume this file's mtime: a forced reload must not be followed by a redundant watched one.
    std::error_code ec;
    if (const auto mtime = std::filesystem::last_write_time(appFlowPath_, ec); !ec) {
        appFlowMtime_ = mtime;
        appFlowMtimeInitialized_ = true;
    }
    return true;
}

void EditorApplication::BuildRenderGraph() {
    // Capture runs can use the production graph without creating a window or swapchain. This is
    // deliberately opt-in so interactive editor sessions retain their normal presentation path.
    if (const char* offscreenCapture = std::getenv("VIXEN_EDITOR_OFFSCREEN_CAPTURE");
        offscreenCapture && std::string(offscreenCapture) == "1") {
        SetPresentationTarget(PresentationTarget::Offscreen);
    }

    // Every recipe that the open document calls must be ready before the document is flattened below.
    if (!RegisterPackRecipeReferences(doc_) && !pendingReferenceDiagnostic_.empty()) {
        ReportEditorError(pendingReferenceDiagnostic_, "RecipeReference");
    }

    // The base graph's shader builder reads the procedural registry at first Compile(). Register
    // the document's field before building it so the editor uses the same shared virtual-recipe
    // path as other VIXEN consumers.
    {
        const auto snapshot = doc_.CaptureBakeSnapshot();
        Vixen::SVO::RecipeRegistry::RecipeEntry entry;
        Vixen::Editor::DocumentDiagnostic diagnostic;
        if (FlattenOpenDocument(entry, snapshot, diagnostic)) {
            const auto result = RegisterProceduralRecipe(kEditorProceduralRecipeId, entry);
            if (result == Vixen::SVO::RecipeRegistry::RegisterResult::Ok) {
                proceduralPreviewRegistered_ = true;
                lastProceduralProgram_ = entry.bytecode;
                lastProceduralPlanProgram_ = entry.planProgram;
                lastProceduralMaterialDefault_ = entry.defaultMaterialId;
            } else {
                ReportEditorError("RegisterProceduralRecipe failed (code " +
                    std::to_string(static_cast<int>(result)) + ")");
                VIXEN_LOG_ERROR(logger_, "[EditorApplication] " + lastEditorError_);
            }
        } else {
            ReportEditorDiagnostic(diagnostic);
            VIXEN_LOG_ERROR(logger_, "[EditorApplication] BuildRenderGraph could not flatten the preview: " + lastEditorError_);
        }
    }

    // Build the full standard graph (window, body-octree scene, UI composite node with this app's
    // declared panels), then replace the 3 default demo bodies with the loaded VoxelDocument's single
    // flattened recipe.
    //
    // No capture-specific node is needed. The script harness reads the existing compute target
    // after Render(), before the HUD composite overlays the viewport. The readback only runs on
    // requested capture ticks.
    VulkanGraphApplication::BuildRenderGraph();

    // R766: the editor's panels (DeclarePanels) were mounted on the UI node by the base graph build's
    // panel dock; there is no hard-wired editor document to re-point any more.

    // R872.4.1: the look-dev lighting state is a live resolver contribution. It is intentionally
    // applied after the production graph exists and before the document preview is rendered; no
    // document mutation, undo entry, or shader graph rebuild is involved.
    SetLookdevStateIndex(lookdevState_);

    if (!materialTable_.Loaded() && pack_.PackRoot().empty()) {
        materialTable_ = Vixen::SVO::RuntimeMaterialTable::Neutral(
            "material table unavailable: the editor is rendering a loose document");
    }
    SetMaterialTable(materialTable_.BuildGpuBuffer());
    if (!materialTable_.Loaded()) {
        ReportEditorError(materialTable_.Diagnostic(), "MaterialTable");
    }

    // Apply the selected editor look to the live lighting resolver without rebuilding shaders.
    SetLookdevStateIndex(lookdevState_);

    // The channel's readback ring holds buffers and command pools of the graph's device. A window close runs the
    // graph cleanup, which destroys that device, before DeInitialize: the graph has to order this release.
    if (auto* graph = GetRenderGraph()) {
        graph->RegisterExternalCleanup("main_device", [this] { appFlowReadback_.reset(); }, "AppFlowReadback");
    }

    if (auto* cameraInst = GetRenderGraph() ? GetRenderGraph()->GetInstanceByName("raymarch_camera") : nullptr) {
        using CC = Vixen::RenderGraph::CameraNodeConfig;
        // Camera control goes through the AppFlow camera actions (TranslateCameraInput), not InputState.
        cameraInst->SetParameter(CC::PARAM_INPUT_DRIVEN, false);
        cameraInst->SetParameter(CC::PARAM_FOV, Vixen::App::Lookdev::kReviewVerticalFovDegrees);
        // The capture test asks for a top-down view so the layer toggle changes visible pixels.
        // Interactive sessions use a stable three-quarter angle so depth and transforms read clearly.
        if (const char* captureCamera = std::getenv("VIXEN_EDITOR_TEST_CAMERA");
            captureCamera && std::string(captureCamera) == "top-down") {
            EditorCamera()->SetOrbitAngles(0.0f, 1.45f);
        } else {
            EditorCamera()->SetOrbitAngles(0.65f, Vixen::App::Lookdev::kReviewPitchRadians);
        }
    }

    if (!ApplyDocumentToScene(/*reframeCamera=*/true)) {
        VIXEN_LOG_ERROR(logger_, "[EditorApplication] BuildRenderGraph: ApplyDocumentToScene failed: " +
                       lastEditorError_);
    }
}

Vixen::RenderGraph::CameraNode* EditorApplication::EditorCamera() {
    auto* graph = GetRenderGraph();
    return graph ? static_cast<Vixen::RenderGraph::CameraNode*>(graph->GetInstanceByName("raymarch_camera"))
                 : nullptr;
}

void EditorApplication::CommitParameter(Vixen::AppFlow::Generated::FlowActionId actionId, uint32_t index,
                                        float requested) {
    if (index >= doc_.ParameterCount() || !std::isfinite(requested)) return;
    const float before = doc_.ParameterValue(index);
    const float after = std::clamp(requested, doc_.ParameterMin(index), doc_.ParameterMax(index));
    if (after == before) return;
    rt_.Stack().Dispatch(actionId, [this, index, before, after](bool forward) {
        Vixen::Editor::DocumentDiagnostic diagnostic;
        if (!doc_.SetParameterValue(index, forward ? after : before, diagnostic)) {
            ReportEditorDiagnostic(diagnostic);
            VIXEN_LOG_ERROR(logger_, "[EditorApplication] SetParameter operation failed: " + diagnostic.message);
            return;
        }
        SyncAfterDocumentMutation();
    });
}

void EditorApplication::SetCameraFrame(const Vixen::Editor::EditorCameraFrame& frame) {
    if (heldView_) {
        heldView_->camera = frame;
        return;
    }
    frame_ = frame;
    framedCenter_ = frame.center;
    framedDistance_ = frame.distance;
    hasFrame_ = true;
    VIXEN_LOG_INFO(logger_, "[EDITOR/state] frame center=" + std::to_string(frame.center.x) + "," +
                  std::to_string(frame.center.y) + "," + std::to_string(frame.center.z) +
                  " radius=" + std::to_string(frame.worldRadius));
    ApplyCameraFrame();
}

void EditorApplication::ShowBody(BodyView body) {
    if (heldView_) {
        heldView_->body = std::move(body);
        previewRevisionSerial_ = 0;   // no frame shows this revision before its bounds are live
        return;
    }
    shownBody_ = std::move(body);
    SetBodyInstances(shownBody_.instances);
    previewRevisionSerial_ = RecipeEditSerial();
}

void EditorApplication::ShowHeldView() {
    if (!heldView_ || IsRecipePicturePending()) return;
    HeldView view = std::move(*heldView_);
    heldView_.reset();
    ShowBody(std::move(view.body));
    if (view.camera) SetCameraFrame(*view.camera);
}

void EditorApplication::ApplyCameraFrame() {
    if (!hasFrame_) return;
    auto* camera = EditorCamera();
    if (!camera) return;

    int framebufferWidth = 0;
    int framebufferHeight = 0;
    if (GLFWwindow* window = GetWindowHandle()) glfwGetFramebufferSize(window, &framebufferWidth, &framebufferHeight);
    float windowWidth = std::max(1.0f, static_cast<float>(framebufferWidth));
    float windowHeight = std::max(1.0f, static_cast<float>(framebufferHeight));
    // Hidden/offscreen capture windows are 1x1 while the editor's compute target and panel
    // layout keep their requested extent. Camera framing must use the same extent that renders
    // the viewport; mixing a 1x1 GLFW surface with panel pixels moves the orbit center out of
    // view and clamps the camera to its minimum distance.
    if (auto* graph = GetRenderGraph()) {
        if (auto* renderTarget = graph->GetInstanceByName("compute_render_target")) {
            try {
                auto* widthResource = renderTarget->GetOutput(3, 0);
                auto* heightResource = renderTarget->GetOutput(4, 0);
                const float renderWidth = widthResource ? static_cast<float>(widthResource->GetHandle<uint32_t>()) : 0.0f;
                const float renderHeight = heightResource ? static_cast<float>(heightResource->GetHandle<uint32_t>()) : 0.0f;
                if (renderWidth > 1.0f && renderHeight > 1.0f) {
                    windowWidth = renderWidth;
                    windowHeight = renderHeight;
                }
            } catch (const std::bad_any_cast&) {
                // Before the first graph compile these outputs do not hold their declared
                // values yet; the following update retries after the target publishes them.
            }
        }
    }
    const auto viewport = Panels().Frame().viewport;
    const bool hasViewport = viewport.width > 1.0f && viewport.height > 1.0f;
    const float viewportX = hasViewport ? viewport.x : 0.0f;
    const float viewportY = hasViewport ? viewport.y : 0.0f;
    const float viewportWidth = hasViewport ? viewport.width : windowWidth;
    const float viewportHeight = hasViewport ? viewport.height : windowHeight;

    // Keeping the target offset in the camera's own basis moves the document into the viewport without moving its body.
    constexpr float kViewportMargin = 24.0f;
    const auto window = Vixen::Editor::ViewWindow(camera->GetOrbitYaw(), camera->GetOrbitPitch(), {windowWidth, windowHeight},
                                                  {viewportX, viewportY}, {viewportWidth, viewportHeight},
                                                  Vixen::App::Lookdev::kReviewVerticalFovDegrees, kViewportMargin);
    const auto fit = Vixen::Editor::FitEditorView(frame_, window);
    framedDistance_ = fit.distance;
    framedCenter_ = fit.center - (window.right * window.centre.x + window.up * window.centre.y) * fit.distance;
    if (std::getenv("VIXEN_EDITOR_MARCH_DIAGNOSTICS")) {
        std::fprintf(stderr,
            "[MarchDiag] frameInput window=%.6gx%.6g viewport=(%.6g,%.6g,%.6g,%.6g) hasViewport=%d boundsCenter=(%.6g,%.6g,%.6g) boundsRadius=%.6g center=(%.6g,%.6g,%.6g) distance=%.6g\n",
            windowWidth, windowHeight, viewport.x, viewport.y, viewport.width, viewport.height, hasViewport,
            frame_.center.x, frame_.center.y, frame_.center.z, frame_.worldRadius,
            framedCenter_.x, framedCenter_.y, framedCenter_.z, framedDistance_);
    }
    // Keep the declarative pose request in sync with the live orbit. CameraNode reapplies present
    // pose parameters during a graph recompile; without these writes a shader splice could restore
    // the old origin-centered request after the viewport-aware frame had already been applied.
    using CC = Vixen::RenderGraph::CameraNodeConfig;
    camera->SetParameter(CC::PARAM_ORBIT_CENTER_X, framedCenter_.x);
    camera->SetParameter(CC::PARAM_ORBIT_CENTER_Y, framedCenter_.y);
    camera->SetParameter(CC::PARAM_ORBIT_CENTER_Z, framedCenter_.z);
    camera->SetParameter(CC::PARAM_ORBIT_DISTANCE, framedDistance_);
    camera->SetOrbitDistanceMax(Vixen::Editor::kEditorOrbitDistanceMax);
    camera->SetOrbit(framedCenter_, framedDistance_);
    lastFramedViewport_ = viewport;
    cameraPlacedByUser_ = false;
}

void EditorApplication::SetViewAngle(uint32_t index) {
    const auto& angles = Vixen::App::Lookdev::ReviewAngles();
    if (index >= angles.size()) {
        VIXEN_LOG_WARNING(logger_, "[EditorApplication] SetViewAngle ignored: index " + std::to_string(index) +
                         " is outside the " + std::to_string(angles.size()) +
                         " look-dev angles");
        return;
    }
    if (auto* camera = EditorCamera()) camera->SetOrbitAngles(angles[index].yawRadians, camera->GetOrbitPitch());
    viewAngle_ = index;
    if (!cameraPlacedByUser_) ApplyCameraFrame();  // the document has another outline from here
}

void EditorApplication::SetLookdevStateIndex(uint32_t index) {
    const auto& presets = Vixen::App::Lookdev::LightingPresets();
    if (index >= presets.size()) {
        logger_->Warning("[EditorApplication] look-dev state index " + std::to_string(index) +
                         " is outside the declared state list");
        return;
    }
    auto* graph = GetRenderGraph();
    auto* lighting = graph
        ? dynamic_cast<Vixen::RenderGraph::LightingConfigNode*>(graph->GetInstanceByName("lighting_config"))
        : nullptr;
    if (!lighting) {
        logger_->Warning("[EditorApplication] look-dev state ignored: lighting_config is not live yet");
        return;
    }
    auto sceneLook = Vixen::App::Lookdev::SceneLookFor(presets[index]);
    // Capture-only determinism seam: presentation dithering is intentionally frame-seeded in
    // the interactive viewport, but a byte-identity witness needs an unchanged cell to remain
    // unchanged across readbacks.  The look values and lighting rows are otherwise identical.
    if (const char* deterministic = std::getenv("VIXEN_EDITOR_DETERMINISTIC_LOOKDEV");
        deterministic && std::string_view(deterministic) == "1") {
        sceneLook.presentationMode = Vixen::App::PresentationMode::Canonical;
    }
    Vixen::App::SetSceneLookLayer(*lighting, sceneLook);
    Vixen::App::SetSceneLightsLayer(*lighting, Vixen::App::Lookdev::LookLightSetFor(presets[index]));
    lookdevState_ = index;
    logger_->Info(std::string("[EDITOR/lookdev] state=") + presets[index].name);
}

void EditorApplication::TranslateCameraInput() {
    auto* graph = GetRenderGraph();
    auto* input = graph ? static_cast<Vixen::RenderGraph::InputNode*>(graph->GetInstanceByName("input_handler"))
                        : nullptr;
    auto* camera = EditorCamera();
    if (!input || !camera) return;
    using Vixen::AppFlow::Generated::FlowActionId;
    const bool ctrl = input->IsRawKeyHeld(GLFW_KEY_LEFT_CONTROL) || input->IsRawKeyHeld(GLFW_KEY_RIGHT_CONTROL);
    const auto* ui = GetUiRenderNode();
    const Vixen::Editor::UiInputCapture capture{ui && ui->WantsKeyboard(), (ui && ui->WantsPointer()) || dockPointerCaptured_};
    for (const auto& dispatch : Vixen::Editor::CameraDispatchesFromInput(
             input->GetInputState(), ctrl, camera->GetMouseSensitivity(), camera->GetMoveSpeed(), capture)) {
        switch (dispatch.action) {
            case FlowActionId::OrbitCamera:
                rt_.DispatchById(dispatch.action, {{"dYaw", FloatParamText(dispatch.a)}, {"dPitch", FloatParamText(dispatch.b)}});
                break;
            case FlowActionId::PanCamera:
                rt_.DispatchById(dispatch.action, {{"dx", FloatParamText(dispatch.a)}, {"dy", FloatParamText(dispatch.b)}});
                break;
            default:
                rt_.DispatchById(dispatch.action, {{"delta", FloatParamText(dispatch.a)}});
                break;
        }
    }
}

void EditorApplication::StepParameterScrub() {
    if (!scrub_.active) return;
    auto* graph = GetRenderGraph();
    auto* input = graph ? static_cast<Vixen::RenderGraph::InputNode*>(graph->GetInstanceByName("input_handler"))
                        : nullptr;
    const Vixen::RenderGraph::InputState* state = input ? &input->GetInputState() : nullptr;
    const bool held = state && state->mouseButtons[0];
    if (held && scrub_.index < doc_.ParameterCount()) {
        if (scrub_.startCursorX < 0.0f) scrub_.startCursorX = state->mousePosition.x;
        // One full declared range per kScrubPixelsPerRange pixels of horizontal drag.
        constexpr float kScrubPixelsPerRange = 200.0f;
        const float span = doc_.ParameterMax(scrub_.index) - doc_.ParameterMin(scrub_.index);
        const float target = scrub_.startValue +
                             (state->mousePosition.x - scrub_.startCursorX) * (span / kScrubPixelsPerRange);
        const float clamped = std::clamp(target, doc_.ParameterMin(scrub_.index), doc_.ParameterMax(scrub_.index));
        if (clamped != doc_.ParameterValue(scrub_.index)) {
            if (!scrub_.grouped) {  // the group opens on the first real change so a plain click leaves no empty undo step
                rt_.Stack().BeginGroup(nextUndoGroup_++);
                scrub_.grouped = true;
            }
            rt_.DispatchById(Vixen::AppFlow::Generated::FlowActionId::SetParameter,
                             {{"parameterIndex", std::to_string(scrub_.index)}, {"value", FloatParamText(clamped)}});
        }
        return;
    }
    if (scrub_.grouped) rt_.Stack().EndGroup();
    scrub_ = ParameterScrub{};
}

bool EditorApplication::FlattenOpenDocument(Vixen::SVO::RecipeRegistry::RecipeEntry& entry,
                                            const Vixen::Editor::DocumentBakeSnapshot& snapshot,
                                            Vixen::Editor::DocumentDiagnostic& diagnostic) {
    if (!doc_.FlattenToRecipeEntry(entry, snapshot, RecipeResolver(), MaterialResolver(), true, diagnostic)) return false;
    // Before the calls are written out: a called recipe already names runtime rows.
    std::string materialError;
    if (!ConvertMaterialHandlesToRuntimeRows(entry, entry.defaultMaterialId, materialError)) {
        diagnostic = {Vixen::Editor::DocumentDiagnosticCode::FlattenError, std::move(materialError)};
        return false;
    }
    if (!Vixen::Editor::WriteOutRecipeCalls(entry, packRecipes_, diagnostic)) return false;
    ApplyEditorPreviewBounds(entry, doc_);
    return true;
}

bool EditorApplication::ApplyDocumentToScene(bool reframeCamera) {
    TraceEditorLatency("flatten", "begin", updateTick_);
    Vixen::SVO::RecipeRegistry::RecipeEntry entry;
    Vixen::Editor::DocumentDiagnostic diagnostic;
    const Vixen::Editor::DocumentBakeSnapshot snapshot = doc_.CaptureBakeSnapshot();
    if (!FlattenOpenDocument(entry, snapshot, diagnostic)) {
        ReportEditorDiagnostic(diagnostic);
        return false;
    }
    const uint32_t documentDefaultMaterial = entry.defaultMaterialId;
    for (uint32_t layerIndex = 0u; layerIndex < doc_.LayerCount(); ++layerIndex) {
        const auto state = doc_.GetLayerSetState(layerIndex);
        if (!state.producer) continue;
        logger_->Info("[EditorApplication] set-plan layer=" + doc_.LayerName(layerIndex) +
                      " status=" + state.status +
                      " eval=" + std::to_string(state.producerEvaluations) +
                      " recomputeMs=" + std::to_string(state.recomputeMs));
    }
    const bool hasDrawableProgram = HasDrawableEditorProgram(entry);
    TraceEditorLatency("flatten", "end", updateTick_);
    TraceEditorLatency("registry", "begin", updateTick_);

    bool pictureChanges = false;
    // Runtime parameter values remain per-instance data. An unchanged instruction shape can
    // update the material operands in place; adding or removing a MaterialRef/Attach suffix is
    // structural and takes the shader/tape rebuild path below.
    if (!proceduralPreviewRegistered_) {
        const auto result = RegisterProceduralRecipe(kEditorProceduralRecipeId, entry);
        if (result != Vixen::SVO::RecipeRegistry::RegisterResult::Ok) {
            ReportEditorError("RegisterProceduralRecipe failed (code " +
                std::to_string(static_cast<int>(result)) + ")");
            return false;
        }
        proceduralPreviewRegistered_ = true;
        pictureChanges = true;
        lastProceduralProgram_ = entry.bytecode;
        lastProceduralPlanProgram_ = entry.planProgram;
        lastProceduralMaterialDefault_ = entry.defaultMaterialId;
        TraceEditorLatency("shader_request", "begin", updateTick_);
        RecompileProceduralShader();
        TraceEditorLatency("shader_request", "end", updateTick_);
    } else if (!SameProgram(entry.bytecode, lastProceduralProgram_) ||
               !SameProgram(entry.planProgram, lastProceduralPlanProgram_) ||
               entry.defaultMaterialId != lastProceduralMaterialDefault_) {
        const bool defaultMaterialChanged = entry.defaultMaterialId != lastProceduralMaterialDefault_;
        const bool tapeOnlyMaterialEdit = !defaultMaterialChanged &&
            SameProgram(entry.planProgram, lastProceduralPlanProgram_) &&
            SameProceduralShaderProgram(entry.bytecode, lastProceduralProgram_);
        const auto result = ReplaceProceduralRecipe(kEditorProceduralRecipeId, entry);
        if (result != Vixen::SVO::RecipeRegistry::RegisterResult::Ok) {
            ReportEditorError("ReplaceProceduralRecipe failed (code " +
                std::to_string(static_cast<int>(result)) + ")");
            return false;
        }
        lastProceduralProgram_ = entry.bytecode;
        lastProceduralPlanProgram_ = entry.planProgram;
        lastProceduralMaterialDefault_ = entry.defaultMaterialId;
        pictureChanges = !tapeOnlyMaterialEdit;
        if (tapeOnlyMaterialEdit) {
            RefreshProceduralRecipeOperands();
            logger_->Info("[EditorApplication] material edit refreshed procedural tape without shader compile");
        } else {
            // A first material (or clearing the last one) changes the instruction shape. Keep
            // the old tape live until the replacement shader is installed; publishing the new
            // tape while the old source is still bound can make the viewport read mismatched
            // instruction/register layout and expose the cleared grey target.
            StageProceduralRecipeOperands();
            logger_->Info("[EditorApplication] structural recipe edit staged procedural tape for shader swap");
            TraceEditorLatency("shader_request", "begin", updateTick_);
            RecompileProceduralShader();
            TraceEditorLatency("shader_request", "end", updateTick_);
        }
    }

    TraceEditorLatency("registry", "end", updateTick_);
    TraceEditorLatency("bake", "begin", updateTick_);
    Vixen::SVO::RecipeRegistry reg;
    static constexpr uint32_t kRecipeId = 1u;
    const auto result = reg.Register(kRecipeId, entry);
    if (result != Vixen::SVO::RecipeRegistry::RegisterResult::Ok) {
        ReportEditorError("RecipeRegistry::Register failed (code " +
                          std::to_string(static_cast<int>(result)) + ")");
        return false;
    }

    Vixen::SVO::RecipeBakeConfig bakeCfg{};  // defaults: n=64, band=2.5, depth=3
    // Editor documents are authored in compact recipe units. Keep the bake generic, but use
    // the quarter-unit grid contract so the 64^3 stored field resolves sub-voxel hull details.
    constexpr uint32_t kEditorBakeResolution = 64u;
    constexpr float kEditorRecipeUnitsPerVoxel = 0.25f;
    constexpr float kEditorStoredRenderScale = 6.4f;
    bakeCfg.center = glm::vec3(static_cast<float>(kEditorBakeResolution) * 0.5f);
    bakeCfg.defaultResolution = kEditorBakeResolution;
    bakeCfg.recipeUnitsPerVoxel = kEditorRecipeUnitsPerVoxel;
    bakeCfg.defaultMaterialId = documentDefaultMaterial;
    auto bakeRegistry = std::make_shared<Vixen::SVO::RecipeRegistry>(std::move(reg));
    TraceEditorLatency("publish", "begin", updateTick_);
    lastBakeSnapshot_ = snapshot;
    for (size_t i = 0; i < lastPreviewParameterValues_.size(); ++i) {
        lastPreviewParameterValues_[i] = snapshot.parameterValues[i];
    }

    // The request token only discards older worker results; the published snapshot's revision is
    // the document revision captured by the bake, which is what the panel and AppFlow read expose.
    const uint64_t coverageRequest =
        materialCoverageRevision_.fetch_add(1u, std::memory_order_acq_rel) + 1u;
    if (const auto previous = std::atomic_load_explicit(&materialCoverage_, std::memory_order_acquire)) {
        auto stale = std::make_shared<EditorMaterialCoverageSnapshot>(*previous);
        stale->stale = true;
        std::atomic_store_explicit(&materialCoverage_,
                                   std::shared_ptr<const EditorMaterialCoverageSnapshot>(std::move(stale)),
                                   std::memory_order_release);
    }
    materialCoverageGeneration_.fetch_add(1u, std::memory_order_release);
    const uint64_t documentRevision = snapshot.revision;
    std::vector<MateriallessLayerCoverageInput> materiallessLayers;
    std::unordered_map<uint32_t, std::string> authoredMaterialLayers;
    for (uint32_t layerIndex = 0u; layerIndex < doc_.LayerCount(); ++layerIndex) {
        Vixen::Editor::EditableDocumentLayer layer;
        Vixen::Editor::DocumentDiagnostic layerDiagnostic;
        if (!doc_.GetLayer(layerIndex, layer, layerDiagnostic) || !layer.enabled) continue;
        std::string material;
        if (doc_.GetLayerMaterial(layer.id, material, layerDiagnostic) && !material.empty()) {
            const uint32_t global = materialTable_.GlobalRefFor(material);
            const uint32_t runtime = materialTable_.RuntimeRefForGlobal(global);
            if (runtime != Vixen::SVO::kMaterialRefNone)
                authoredMaterialLayers.emplace(runtime, doc_.LayerName(layerIndex));
        } else {
            materiallessLayers.push_back({layer.id, doc_.LayerName(layerIndex), std::move(layer.program)});
        }
    }
    std::string defaultMaterialName = doc_.DocumentDefaultMaterial();
    for (const auto& row : materialRows_) {
        if (row.name == defaultMaterialName) {
            defaultMaterialName = row.name;
            break;
        }
    }
    SetRecipePoolProducer([bakeRegistry, bakeCfg, coverageRequest, documentRevision,
                           parameters = snapshot.parameterValues,
                           materiallessLayers = std::move(materiallessLayers),
                           authoredMaterialLayers = std::move(authoredMaterialLayers),
                           defaultMaterialName = std::move(defaultMaterialName),
                           documentDefaultMaterial, this]() mutable {
        auto bakeResult = Vixen::SVO::BakeRegistryToPool(*bakeRegistry, bakeCfg);
        if (!bakeResult.ok) {
            throw std::runtime_error("BakeRegistryToPool failed: " + bakeResult.err);
        }
        const auto* previewEntry = bakeRegistry->Get(kRecipeId);
        if (previewEntry != nullptr && previewEntry->octreeSlot < bakeResult.owned.size()) {
            std::ostringstream slotLine;
            slotLine << "[EDITOR/material-bake] pool=" << bakeResult.owned.size()
                     << " previewRecipe=" << kRecipeId
                     << " previewSlot=" << previewEntry->octreeSlot;
            if (!bakeResult.owned.empty()) {
                uint32_t slotZeroRecipe = 0u;
                for (const uint32_t id : bakeRegistry->Ids()) {
                    const auto* candidate = bakeRegistry->Get(id);
                    if (candidate != nullptr && candidate->octreeSlot == 0u) {
                        slotZeroRecipe = id;
                        break;
                    }
                }
                slotLine << " slot0Recipe=" << slotZeroRecipe;
            }
            VIXEN_LOG_INFO(logger_, slotLine.str());
            const auto coverage = MeasureMaterialCoverage(
                bakeResult.owned[previewEntry->octreeSlot].recipeOutputSet,
                parameters, materiallessLayers, authoredMaterialLayers,
                documentDefaultMaterial, defaultMaterialName);
            std::ostringstream coverageLine;
            coverageLine << "[EDITOR/material-coverage] documentRevision=" << documentRevision
                         << " request=" << coverageRequest
                         << " total=" << coverage->totalSurfaceSamples;
            for (const auto& [slot, count] : coverage->counts)
                coverageLine << " slot" << slot << "=" << count;
            for (const auto& [layerId, source] : coverage->layerSources)
                coverageLine << " layer" << layerId << "=" << source;
            VIXEN_LOG_INFO(logger_, coverageLine.str());
            if (materialCoverageRevision_.load(std::memory_order_acquire) == coverageRequest) {
                auto published = std::make_shared<EditorMaterialCoverageSnapshot>(*coverage);
                published->revision = documentRevision;
                published->stale = false;
                std::atomic_store_explicit(
                    &materialCoverage_,
                    std::shared_ptr<const EditorMaterialCoverageSnapshot>(std::move(published)),
                    std::memory_order_release);
                materialCoverageGeneration_.fetch_add(1u, std::memory_order_release);
            }
        }
        return std::move(bakeResult.pool);
    });
    TraceEditorLatency("bake", "end", updateTick_);

    // The viewport is always the crisp procedural field. The stored bake above is an off-screen
    // coverage producer only; it never becomes the editor instance's geometry provider.
    Vixen::SVO::BodyInstanceGpu inst{};
    // RecipeBakeConfig stores an object-centered document at grid center (32,32,32). Use the
    // normalized document scale (10/64 * 6.4 = 1), then move both the body and its camera bounds
    // to the runtime recipe-preview stage anchor so authored service lights reach the preview.
    auto bodyPlacement = Vixen::Editor::PlaceEditorBody(
        entry.boundCenter, entry.boundRadius, /*storedProvider=*/false,
        10.0f, static_cast<int>(kEditorBakeResolution), kEditorStoredRenderScale,
        kEditorRecipeUnitsPerVoxel);
    bodyPlacement.origin += Vixen::App::Lookdev::kStageAnchor;
    Vixen::SVO::SetInstanceTranslationScale(inst, bodyPlacement.origin, bodyPlacement.renderScale);
    inst.material.color[0] = 1.0f; inst.material.color[1] = 1.0f; inst.material.color[2] = 1.0f;
    inst.material.octreeIndex = 0u;
    inst.material.providerKind = Vixen::SVO::PROVIDER_PROCEDURAL;
    inst.material.recipeId = kEditorProceduralRecipeId;
    for (size_t i = 0; i < snapshot.parameterValues.size(); ++i)
        inst.material.recipeParams[i] = snapshot.parameterValues[i];
    // An unresolved/disabled set consumer expands to the neutral PushParam program. Do not
    // submit that neutral field as a body: the body bounds would then fill the whole viewport
    // with a flat grey rectangle. An empty instance list lets the normal editor background show
    // while the layer rows retain their located "no surface" state.
    if (pictureChanges && IsRecipePicturePending() && !heldView_) heldView_.emplace();
    if (hasDrawableProgram) {
        ShowBody({{inst}, entry.boundCenter, entry.boundRadius});
    } else {
        ShowBody({});
        logger_->Info("[EditorApplication] preview has no drawable surface; showing empty scene");
    }
    previewRevisionRequested_ = snapshot.revision;
    TraceEditorLatency("publish", "end", updateTick_);

    if (entry.parameterValues.size() != snapshot.parameterValues.size() ||
         !std::equal(snapshot.parameterValues.begin(), snapshot.parameterValues.end(),
                     entry.parameterValues.begin())) {
        ReportEditorError("CPU bake and virtual preview parameter snapshots diverged");
        return false;
    }

    std::ostringstream values;
    values << "[EDITOR/snapshot] revision=" << snapshot.revision << " cpu=[";
    for (size_t i = 0; i < snapshot.parameterValues.size(); ++i) {
        if (i) values << ',';
        values << snapshot.parameterValues[i];
    }
    values << "] preview=[";
    for (size_t i = 0; i < lastPreviewParameterValues_.size(); ++i) {
        if (i) values << ',';
        values << lastPreviewParameterValues_[i];
    }
    values << "] programInstructions=" << entry.bytecode.size()
           << " materialProvider=procedural coverageProvider=stored-offscreen";
    VIXEN_LOG_INFO(logger_, values.str());

    if (reframeCamera) {
        if (EditorCamera() != nullptr) SetCameraFrame(FrameEditorDocument(entry));
    }

    // Editor Brick-Residency Fix: the document body is the ONE object being directly edited and
    // is always in view — grant brick residency unconditionally rather than relying on the main
    // app's camera-motion/frustum heuristic (SkipResidencyHeuristic() above opts this body out of
    // that heuristic entirely, so this is the sole residency driver). RequestBrickResidency only
    // stashes a dirty-flag (BodyOctreeSceneNode::RequestBrickResidency) — safe to call here even
    // though SetRecipePool just above already marked the node's recipe dirty for re-materialize;
    // ExecuteImpl re-lands both on the next Execute. Called every ApplyDocumentToScene, i.e. after
    // every edit (see Update()'s dirty_ tail), so residency re-lands after each Rematerialize too.
    if (hasDrawableProgram) RequestBodyBrickResidency(true);

    return true;
}

bool EditorApplication::CaptureFrameToPng(const std::string& path, std::string& err) {
    if (pendingCapture_) {
        if (pendingCapturePath_ != path) {
            err = "CaptureFrameToPng: another capture is pending";
            return false;
        }
        if (!pendingCapture_->Poll(err)) return false;
        pendingCapture_.reset();
        pendingCapturePath_.clear();
        return err.empty();
    }
    // Live lookups every call -- never cache a node pointer across graph recompiles.
    auto* graph = GetRenderGraph();
    if (!graph) {
        err = "CaptureFrameToPng: no render graph";
        return false;
    }

    // Read the pre-composite scene image; the main_swapchain capture includes editor panels that
    // can cover the document body and create a UI-only pixel delta.
    static constexpr const char* kCaptureTargetName = "compute_render_target";
    auto* targetInst = graph->GetInstanceByName(kCaptureTargetName);
    if (!targetInst) {
        err = std::string("CaptureFrameToPng: instance '") + kCaptureTargetName + "' not found";
        return false;
    }
    Resource* targetOutput = targetInst->GetOutput(0, 0);
    if (!targetOutput) {
        err = "CaptureFrameToPng: RENDER_TARGET output is unavailable (graph not compiled?)";
        return false;
    }
    auto* renderTarget = targetOutput->GetHandle<Vixen::Vulkan::Resources::IRenderTarget*>();
    if (!renderTarget) {
        err = "CaptureFrameToPng: RENDER_TARGET output handle is null";
        return false;
    }

    auto* deviceInst = static_cast<DeviceNode*>(graph->GetInstanceByName("main_device"));
    if (!deviceInst || !deviceInst->GetVulkanDevice()) {
        err = "CaptureFrameToPng: 'main_device' not found or has no VulkanDevice";
        return false;
    }
    auto* device = deviceInst->GetVulkanDevice();
    pendingCapture_ = Vixen::RenderGraph::Debug::BeginCaptureRenderTargetToPng(
        device, renderTarget, device->queue, device->graphicsQueueIndex, path, err);
    if (!pendingCapture_) return false;
    pendingCapturePath_ = path;
    err.clear();
    return true;
}

bool EditorApplication::SaveDocument() {
    // A newly inserted recipe-reference layer changes the document's reference table after the
    // previous registration pass. Refresh the pack registry before taking the canonical snapshot;
    // otherwise the authored VXD saves the reference while the saved canonical program silently
    // skips it as unresolved, making the immediate reopen proof compare different programs.
    RegisterPackRecipeReferences(doc_);
    const auto snapshot = doc_.CaptureBakeSnapshot();
    Vixen::SVO::RecipeRegistry::RecipeEntry canonical;
    Vixen::Editor::DocumentDiagnostic diagnostic;
    // Solo is a viewport-only projection and is not authored in VDC1.  Save the complete enabled
    // document so a later reopen compares against the same canonical program, while restoring the
    // user's solo selection for the live editor immediately after the snapshot.
    const auto savedSoloLayer = doc_.SoloLayerId();
    if (savedSoloLayer.has_value()) doc_.ClearSoloLayer();
    const bool flattened = doc_.FlattenToRecipeEntry(canonical, snapshot, RecipeResolver(), MaterialResolver(), true, diagnostic);
    if (savedSoloLayer.has_value()) {
        Vixen::Editor::DocumentDiagnostic restoreDiagnostic;
        doc_.SetSoloLayer(*savedSoloLayer, restoreDiagnostic);
    }
    if (!flattened) {
        ReportEditorDiagnostic(diagnostic);
        return false;
    }

    // The product saves the authored VXD; the author CLI is the normal VRC1 producer.  Keep an
    // opt-in parity witness for the editor's own canonical, resolver-backed entry so the saved
    // document can be compared byte-for-byte without introducing a second flatten implementation.
    if (const char* dumpPath = std::getenv("VIXEN_EDITOR_PRODUCT_VRC1_DUMP");
        dumpPath != nullptr && *dumpPath != '\0') {
        std::vector<uint8_t> productVrc1;
        if (!doc_.Flatten(productVrc1, MaterialResolver(), diagnostic)) {
            ReportEditorDiagnostic(diagnostic);
            return false;
        }
        std::ofstream dump(dumpPath, std::ios::binary | std::ios::trunc);
        if (!dump) {
            ReportEditorError("cannot open product VRC1 parity dump: " + std::string(dumpPath));
            return false;
        }
        dump.write(reinterpret_cast<const char*>(productVrc1.data()),
                   static_cast<std::streamsize>(productVrc1.size()));
        if (!dump) {
            ReportEditorError("cannot write product VRC1 parity dump: " + std::string(dumpPath));
            return false;
        }
    }

    std::string outPath;
    if (!openRecipeId_.empty()) {
        // R765: a pack recipe is saved as the pack's text; the pack build flattens it. No side file and no
        // flattened .vrc is written.
        const auto* recipe = pack_.Find(openRecipeId_);
        if (recipe == nullptr) {
            ReportEditorError("the open pack no longer lists recipe '" + openRecipeId_ + "'");
            return false;
        }
        // An earlier save first: this one is checked against the text that it wrote. A compile writes the same files.
        FinishTextSave(/*wait=*/true);
        FinishTextCompile(/*wait=*/true);
        outPath = recipe->document;
        std::vector<uint8_t> bytes;
        if (!doc_.Serialize(bytes, diagnostic)) {
            ReportEditorDiagnostic(diagnostic);
            return false;
        }
        textSave_ = std::async(std::launch::async, [tool = pack_.Tool(), recipe = *recipe, bytes = std::move(bytes)] {
            TextSave save{recipe.id, {}};
            Vixen::Editor::PackRecipeSource::SaveText(tool, recipe, bytes, save.error);
            return save;
        });
    } else {
        const size_t dot = documentPath_.find_last_of('.');
        const std::string base = (dot == std::string::npos) ? documentPath_ : documentPath_.substr(0, dot);
        outPath = base + ".edited.vxd";
        if (!doc_.Save(outPath, diagnostic)) {
            ReportEditorDiagnostic(diagnostic);
            return false;
        }
    }
    lastSavedPath_ = outPath;
    doc_.MarkSaved();
    // R864.1 fallback: saving ends the edit session; the active recipe re-bakes in the background.
    EndProceduralRecipeEdits();
    lastSavedProgram_ = std::move(canonical.bytecode);
    lastSavedParameters_ = snapshot.parameterValues;
    lastSavedMask_ = doc_.EnabledMask();
    lastSavedDefaultMaterial_ = doc_.DocumentDefaultMaterial();
    ClearEditorError();
    VIXEN_LOG_INFO(logger_, "[EditorApplication] Saved document to " + outPath);
    std::ostringstream state;
    state << "[EDITOR/state] save revision=" << snapshot.revision << " mask=" << lastSavedMask_
          << " parameterCount=" << doc_.ParameterCount();
    if (!openRecipeId_.empty()) state << " recipe=" << openRecipeId_ << " path=" << pack_.Find(openRecipeId_)->path;
    VIXEN_LOG_INFO(logger_, state.str());
    return true;
}

bool EditorApplication::MayDiscardChanges(const std::string& action) {
    FinishTextSave(/*wait=*/true);
    const std::pair request{action, doc_.Revision()};
    if (!doc_.HasUnsavedChanges() || discardWarning_ == request) return true;
    discardWarning_ = request;
    ReportEditorError("Unsaved changes. Save them, or " + action + " again to discard them.", "UnsavedChanges");
    return false;
}

bool EditorApplication::FinishTextSave(bool wait) {
    if (!textSave_.valid() ||
        (!wait && textSave_.wait_for(std::chrono::seconds(0)) != std::future_status::ready)) return true;
    const TextSave save = textSave_.get();
    if (!save.error.empty()) {
        if (save.recipeId == openRecipeId_) doc_.MarkUnsaved();
        ReportEditorError(save.error, "SaveText");
        return false;
    }
    if (const auto* recipe = pack_.Find(save.recipeId)) {
        Vixen::Editor::EditorDocumentModel saved;
        Vixen::Editor::DocumentDiagnostic diagnostic;
        if (save.recipeId == openRecipeId_ && saved.Load(recipe->document, diagnostic)) doc_.AdoptSourceHash(saved);
        VIXEN_LOG_INFO(logger_, "[EDITOR/state] text saved recipe=" + save.recipeId + " path=" + recipe->path);
    }
    return true;
}

void EditorApplication::PollRecipeTexts() {
    FinishTextCompile(/*wait=*/false);
    ShowChangedRecipes();
    constexpr long kPollIntervalTicks = 15;
    if ((updateTick_ % kPollIntervalTicks) != 0 || textSave_.valid() || textCompile_.valid()) return;
    auto compile = pack_.Changed();
    if (compile.texts.empty()) return;
    TraceEditorLatency("recipe_text", "begin", updateTick_);
    textCompile_ = std::async(std::launch::async, [compile = std::move(compile)]() mutable {
        Vixen::Editor::PackRecipeSource::Run(compile);
        return std::move(compile);
    });
}

void EditorApplication::FinishTextCompile(bool wait) {
    if (!textCompile_.valid() ||
        (!wait && textCompile_.wait_for(std::chrono::seconds(0)) != std::future_status::ready)) return;
    const auto compile = textCompile_.get();
    pack_.Finish(compile);
    for (const auto& text : compile.texts) changedRecipes_.insert(text.recipe.id);
    showChangedRecipes_ = true;
    TraceEditorLatency("recipe_text", "end", updateTick_);
}

void EditorApplication::ShowChangedRecipes() {
    // While a save runs the document counts as saved, and the save can still be refused.
    if (!showChangedRecipes_ || textSave_.valid()) return;
    showChangedRecipes_ = false;
    RefreshRecipesView();
    // The shown document is the last one that compiled; a text that does not compile is only reported.
    const auto ready = [this](const std::string& id) {
        const auto* recipe = pack_.Find(id);
        std::string problem = "the open pack no longer lists recipe '" + id + "'";
        if (recipe != nullptr && pack_.Ready(*recipe, problem)) return recipe;
        ReportEditorError(problem, "RecipeText");
        RecordAppFlowEvent("recipe.reloaded", {{"ok", false}, {"recipe", id}, {"message", problem}});
        return static_cast<const Vixen::Editor::PackRecipe*>(nullptr);
    };
    // What cannot be shown now is tried again after the next compile.
    const auto showOpenRecipe = [&] {
        const auto* recipe = ready(openRecipeId_);
        if (recipe == nullptr) return false;
        Vixen::Editor::EditorDocumentModel compiled;
        Vixen::Editor::DocumentDiagnostic diagnostic;
        if (!compiled.Load(recipe->document, diagnostic)) {
            ReportEditorDiagnostic(diagnostic);
            return false;
        }
        if (compiled.HasSameSource(doc_)) return true;
        if (doc_.HasUnsavedChanges()) {
            ReportEditorError(recipe->path + " changed outside the editor. Your unsaved changes are kept; open the "
                              "recipe again to load the text.", "RecipeText");
            RecordAppFlowEvent("recipe.reloaded", {{"ok", false}, {"recipe", openRecipeId_}, {"message", lastEditorError_}});
            return false;
        }
        if (!AdoptPackRecipe(*recipe)) return false;
        RecordAppFlowEvent("recipe.reloaded", {{"ok", true}, {"recipe", openRecipeId_}});
        return true;
    };
    if (changedRecipes_.contains(openRecipeId_) && showOpenRecipe()) changedRecipes_.erase(openRecipeId_);

    // After the open recipe, because its new text decides what it refers to.
    std::erase_if(changedRecipes_, [this](const std::string& id) {
        return id != openRecipeId_ && !openReferences_.contains(id);
    });
    bool referenceChanged = false;
    bool referencesReady = true;
    for (const auto& id : changedRecipes_) {
        if (id == openRecipeId_) continue;
        referenceChanged = true;
        if (ready(id) == nullptr) referencesReady = false;
    }
    if (!referenceChanged || !referencesReady) return;
    std::erase_if(changedRecipes_, [this](const std::string& id) { return id != openRecipeId_; });
    RegisterPackRecipeReferences(doc_);
    SyncAfterDocumentMutation();
    if (!pendingReferenceDiagnostic_.empty()) ReportEditorError(pendingReferenceDiagnostic_, "RecipeReference");
}

bool EditorApplication::AdoptPackRecipe(const Vixen::Editor::PackRecipe& recipe) {
    Vixen::Editor::EditorDocumentModel candidate;
    Vixen::Editor::DocumentDiagnostic diagnostic;
    if (!candidate.Load(recipe.document, diagnostic)) {
        ReportEditorDiagnostic(diagnostic);
        return false;
    }
    RegisterPackRecipeReferences(candidate);
    if (!AdoptDocument(std::move(candidate))) return false;
    documentPath_ = recipe.document;
    if (!pendingReferenceDiagnostic_.empty()) {
        ReportEditorError(pendingReferenceDiagnostic_, "RecipeReference");
    }
    return true;
}

bool EditorApplication::SaveRecipeAs(const std::string& name) {
    if (!FinishTextSave(/*wait=*/true)) return false;
    FinishTextCompile(/*wait=*/true);
    Vixen::Editor::PackRecipe recipe;
    std::string error;
    if (!pack_.NewRecipe(name, recipe, error)) {
        ReportEditorError("SaveRecipeAs: " + error);
        return false;
    }
    std::vector<uint8_t> bytes;
    Vixen::Editor::DocumentDiagnostic diagnostic;
    if (!doc_.Serialize(bytes, diagnostic)) {
        ReportEditorDiagnostic(diagnostic);
        return false;
    }
    if (!Vixen::Editor::PackRecipeSource::SaveText(pack_.Tool(), recipe, bytes, error)) {
        ReportEditorError("SaveRecipeAs: " + error);
        return false;
    }
    pack_.Refresh();
    return OpenPackRecipe(recipe.id);
}

bool EditorApplication::ReopenSavedDocument() {
    if (lastSavedPath_.empty()) {
        ReportEditorError("ReopenSavedDocument requires a successful save first");
        return false;
    }
    if (!FinishTextSave(/*wait=*/true)) return false;
    Vixen::Editor::EditorDocumentModel candidate;
    Vixen::Editor::DocumentDiagnostic diagnostic;
    if (!candidate.Load(lastSavedPath_, diagnostic)) {
        ReportEditorDiagnostic(diagnostic);
        return false;
    }
    RegisterPackRecipeReferences(candidate);

    const auto snapshot = candidate.CaptureBakeSnapshot();
    Vixen::SVO::RecipeRegistry::RecipeEntry canonical;
    if (!candidate.FlattenToRecipeEntry(canonical, snapshot, RecipeResolver(), MaterialResolver(), true, diagnostic)) {
        ReportEditorDiagnostic(diagnostic);
        return false;
    }
    const bool programMatch = SameProgram(canonical.bytecode, lastSavedProgram_);
    const bool parametersMatch = std::equal(snapshot.parameterValues.begin(), snapshot.parameterValues.end(),
                                            lastSavedParameters_.begin());
    const bool maskMatch = candidate.EnabledMask() == lastSavedMask_;
    const bool defaultMaterialMatch = candidate.DocumentDefaultMaterial() == lastSavedDefaultMaterial_;
    if (!programMatch || !parametersMatch || !maskMatch || !defaultMaterialMatch) {
        ReportEditorError("reopened document differs from the saved canonical program, parameters, layer mask, or document default material");
        std::ostringstream mismatch;
        mismatch << "[EditorApplication] " << lastEditorError_
                 << " program=" << (programMatch ? "match" : "mismatch")
                 << "(" << canonical.bytecode.size() << "/" << lastSavedProgram_.size() << ")"
                 << " parameters=" << (parametersMatch ? "match" : "mismatch")
                 << "(" << snapshot.parameterValues.size() << "/" << lastSavedParameters_.size() << ")"
                 << " mask=" << (maskMatch ? "match" : "mismatch")
                 << "(" << candidate.EnabledMask() << "/" << lastSavedMask_ << ")"
                 << " defaultMaterial=" << (defaultMaterialMatch ? "match" : "mismatch")
                 << "(" << candidate.DocumentDefaultMaterial() << "/" << lastSavedDefaultMaterial_ << ")";
        if (!programMatch && canonical.bytecode.size() == lastSavedProgram_.size()) {
            for (size_t i = 0; i < canonical.bytecode.size(); ++i) {
                if (std::memcmp(&canonical.bytecode[i], &lastSavedProgram_[i],
                                sizeof(canonical.bytecode[i])) != 0) {
                    mismatch << " firstInstruction=" << i
                             << " op=" << static_cast<unsigned>(canonical.bytecode[i].opCode)
                             << "/" << static_cast<unsigned>(lastSavedProgram_[i].opCode)
                             << " data0=" << canonical.bytecode[i].data[0]
                             << "/" << lastSavedProgram_[i].data[0];
                    break;
                }
            }
        }
        VIXEN_LOG_ERROR(logger_, mismatch.str());
        return false;
    }

    if (!AdoptDocument(std::move(candidate))) return false;
    if (!pendingReferenceDiagnostic_.empty()) {
        ReportEditorError(pendingReferenceDiagnostic_, "RecipeReference");
    }
    VIXEN_LOG_INFO(logger_, "[EDITOR/state] reopen revision=" + std::to_string(doc_.Revision()) +
                  " programMatch=1 parametersMatch=1 maskMatch=1 defaultMaterialMatch=1");
    return true;
}

bool EditorApplication::AdoptDocument(Vixen::Editor::EditorDocumentModel candidate) {
    auto blob = Vixen::AppFlow::AppFlowBlobFile::Load(appFlowPath_);
    const Vixen::AppFlow::Generated::AppFlowContainerView* view = blob ? &blob->View() : nullptr;
    if (rt_.Load(view, &layerProvider_) != Vixen::AppFlow::LoadResult::Ok) {
        ReportEditorError("AppFlowRuntime reload failed while adopting a document");
        return false;
    }
    channelGroupOpen_ = false;  // the reloaded runtime starts with an empty undo history
    channelGroupLabel_.clear();
    ReplaceDocument(std::move(candidate));
    // Re-establish the pack callees after the candidate becomes the live document. Reopen's
    // comparison registers its temporary candidate, but the dirty re-apply below consumes the
    // adopted document and must see the same reference table in the live recipe registry.
    RegisterPackRecipeReferences(doc_);
    rt_.Layers().SetLayerCount(doc_.LayerCount());
    rt_.Layers().SetMask(doc_.EnabledMask());
    RegisterAppFlowHandlers();
    SyncAfterDocumentMutation();
    ClearEditorError();
    return true;
}

void EditorApplication::RefreshRecipesView() {
    std::vector<Vixen::App::EditorRecipeData> recipes;
    recipes.reserve(pack_.Recipes().size());
    for (const auto& recipe : pack_.Recipes()) recipes.push_back({recipe.id, recipe.id == openRecipeId_});
    Vixen::App::RefreshEditorRecipesView(*layersView_, recipes);
}

namespace {
// The same limit as in the pack build, so that every recipe that opens can also be packed.
bool CallsTooDeep(const std::string& recipe, uint32_t callDepth, std::string& diagnostic) {
    constexpr uint32_t kMaximum = Vixen::SVO::RecipeRegistry::kMaxRecipeNestingDepth;
    if (callDepth <= kMaximum) return false;
    diagnostic = recipe + " has " + std::to_string(callDepth) + " calls, one inside another; at most " +
                 std::to_string(kMaximum) + " are possible";
    return true;
}
}  // namespace

bool EditorApplication::RegisterPackRecipeRecursive(
    const std::string& id, std::unordered_map<std::string, PackReferenceState>& state,
    std::string& diagnostic) {
    const auto stateIt = state.find(id);
    if (stateIt != state.end()) {
        if (stateIt->second.status == 2u) return true;
        if (stateIt->second.status == 1u) {
            diagnostic = "recipe reference cycle at '" + id + "'";
            return false;
        }
        diagnostic = "recipe reference is unavailable: '" + id + "'";
        return false;
    }
    state[id].status = 1u;
    uint32_t registryId = Vixen::Editor::kFirstPackRecipeNumber + static_cast<uint32_t>(packRecipeRegistryIds_.size());
    const auto idIt = packRecipeRegistryIds_.emplace(id, registryId).first;
    registryId = idIt->second;

    if (!pack_.Configured()) {
        diagnostic = "recipe '" + id + "' needs a pack";
        state[id].status = 3u;
        unavailablePackReferences_.insert(id);
        return false;
    }
    const auto* recipe = pack_.Find(id);
    if (recipe == nullptr) diagnostic = "pack has no recipe '" + id + "'";
    if (recipe == nullptr || !pack_.Ready(*recipe, diagnostic)) {
        state[id].status = 3u;
        unavailablePackReferences_.insert(id);
        return false;
    }
    Vixen::Editor::EditorDocumentModel child;
    Vixen::Editor::DocumentDiagnostic childDiagnostic;
    if (!child.Load(recipe->document, childDiagnostic)) {
        diagnostic = childDiagnostic.message;
        state[id].status = 3u;
        unavailablePackReferences_.insert(id);
        return false;
    }
    bool dependenciesReady = true;
    uint32_t callDepth = 0u;
    for (const auto& dependency : child.References()) {
        if (child.IsMaterialReference(dependency)) continue;
        std::string dependencyDiagnostic;
        if (!RegisterPackRecipeRecursive(dependency, state, dependencyDiagnostic)) {
            dependenciesReady = false;
            if (diagnostic.empty()) diagnostic = dependencyDiagnostic;
        }
        callDepth = std::max(callDepth, state[dependency].callDepth + 1u);
    }
    state[id].callDepth = callDepth;
    if (dependenciesReady && CallsTooDeep("recipe '" + id + "'", callDepth, diagnostic)) dependenciesReady = false;
    if (!dependenciesReady) {
        state[id].status = 3u;
        unavailablePackReferences_.insert(id);
        return false;
    }

    Vixen::SVO::RecipeRegistry::RecipeEntry entry;
    const auto resolver = [this, &state](const std::string& reference, uint32_t& resolved) {
        const auto found = packRecipeRegistryIds_.find(reference);
        if (found == packRecipeRegistryIds_.end()) return false;
        const auto status = state.find(reference);
        if (status == state.end() || status->second.status != 2u) return false;
        resolved = found->second;
        return true;
    };
    if (!child.FlattenToRecipeEntry(entry, child.CaptureBakeSnapshot(), resolver, MaterialResolver(), false, childDiagnostic)) {
        diagnostic = childDiagnostic.message;
        state[id].status = 3u;
        unavailablePackReferences_.insert(id);
        return false;
    }
    uint32_t childDefaultMaterial = entry.defaultMaterialId;
    if (!ConvertMaterialHandlesToRuntimeRows(entry, childDefaultMaterial, diagnostic)) {
        state[id].status = 3u;
        unavailablePackReferences_.insert(id);
        return false;
    }
    entry.defaultMaterialId = childDefaultMaterial;
    if (!Vixen::Editor::WriteOutRecipeCalls(entry, packRecipes_, childDiagnostic) ||
        !Vixen::Editor::WriteOutParameterReads(entry, childDiagnostic)) {
        diagnostic = "recipe '" + id + "': " + childDiagnostic.message;
        state[id].status = 3u;
        unavailablePackReferences_.insert(id);
        return false;
    }
    Vixen::Editor::WriteDefaultMaterial(entry);
    const auto result = packRecipes_.Get(registryId) == nullptr ? packRecipes_.Register(registryId, entry)
                                                                : packRecipes_.Replace(registryId, entry);
    if (result != Vixen::SVO::RecipeRegistry::RegisterResult::Ok) {
        diagnostic = "could not register pack recipe '" + id + "' (code " +
                     std::to_string(static_cast<int>(result)) + ")";
        state[id].status = 3u;
        unavailablePackReferences_.insert(id);
        return false;
    }
    state[id].status = 2u;
    unavailablePackReferences_.erase(id);
    return true;
}

bool EditorApplication::RegisterPackRecipeReferences(Vixen::Editor::EditorDocumentModel& document) {
    pendingReferenceDiagnostic_.clear();
    unavailablePackReferences_.clear();
    std::unordered_map<std::string, PackReferenceState> state;
    bool allReady = true;
    for (const auto& reference : document.References()) {
        if (document.IsMaterialReference(reference)) continue;
        std::string diagnostic;
        bool ready = RegisterPackRecipeRecursive(reference, state, diagnostic);
        if (ready && CallsTooDeep("the open recipe", state[reference].callDepth + 1u, diagnostic)) {
            unavailablePackReferences_.insert(reference);
            ready = false;
        }
        if (!ready) {
            allReady = false;
            for (uint32_t layerIndex = 0; layerIndex < document.LayerCount(); ++layerIndex) {
                std::string layerReference;
                Vixen::Editor::DocumentDiagnostic layerDiagnostic;
                if (document.IsRecipeReferenceLayer(layerIndex, &layerReference, layerDiagnostic) &&
                    layerReference == reference) {
                    diagnostic = "layer " + std::to_string(layerIndex) + ": " + diagnostic;
                    break;
                }
            }
            if (pendingReferenceDiagnostic_.empty()) pendingReferenceDiagnostic_ = diagnostic;
        }
    }
    openReferences_.clear();
    for (const auto& [id, registered] : state) openReferences_.insert(id);
    return allReady;
}

Vixen::Editor::EditorDocumentModel::RecipeReferenceResolver EditorApplication::RecipeResolver() const {
    return [this](const std::string& reference, uint32_t& resolved) {
        if (unavailablePackReferences_.count(reference) != 0u) return false;
        const auto found = packRecipeRegistryIds_.find(reference);
        if (found == packRecipeRegistryIds_.end()) return false;
        resolved = found->second;
        return true;
    };
}

Vixen::Editor::EditorDocumentModel::MaterialReferenceResolver EditorApplication::MaterialResolver() const {
    return [this](const std::string& reference, uint32_t& resolved) {
        resolved = materialTable_.GlobalRefFor(reference);
        return resolved != Vixen::SVO::kMaterialRefNone;
    };
}

bool EditorApplication::ConvertMaterialHandlesToRuntimeRows(
    Vixen::SVO::RecipeRegistry::RecipeEntry& entry, uint32_t& defaultMaterial,
    std::string& error) const {
    uint32_t copiesHaveNoDefault = Vixen::SVO::kMaterialRefNone;
    return materialTable_.ConvertMaterialHandlesToRuntimeRows(entry.bytecode, defaultMaterial, error) &&
           materialTable_.ConvertMaterialHandlesToRuntimeRows(entry.planProgram, copiesHaveNoDefault, error);
}

std::string EditorApplication::StatusMessage() const {
    std::string message = heldView_ ? "The view shows the previous picture; the new one is not ready." : "";
    const std::string rest = !lastEditorError_.empty()
        ? "[" + lastEditorDiagnosticCode_ + "] " + lastEditorError_ : statusMessage_;
    if (!message.empty() && !rest.empty()) message += " · ";
    return message + rest;
}

void EditorApplication::RefreshStatusView() {
    Vixen::App::EditorStatusData status;
    status.document = !openRecipeId_.empty() ? openRecipeId_
        : std::filesystem::path(documentPath_).filename().string();
    if (doc_.HasUnsavedChanges()) status.document += " (unsaved)";
    const auto& presets = Vixen::App::Lookdev::LightingPresets();
    const auto& angles = Vixen::App::Lookdev::ReviewAngles();
    const std::string lookdevLabel = std::string(presets[std::min<std::size_t>(lookdevState_, presets.size() - 1)].name) +
        " · " + angles[std::min<std::size_t>(viewAngle_, angles.size() - 1)].name;
    const std::string baseMessage = StatusMessage();
    status.message = lookdevLabel + (baseMessage.empty() ? std::string{} : " · " + baseMessage);
    status.flowState = std::string(magic_enum::enum_name(rt_.Current()));
    status.undoDepth = static_cast<uint32_t>(rt_.Stack().UndoDepth());
    status.redoDepth = static_cast<uint32_t>(rt_.Stack().RedoDepth());
    Vixen::App::RefreshEditorStatusView(*layersView_, status);
}

void EditorApplication::DeclarePanels(Vixen::RenderGraph::PanelDock& dock) {
    using Vixen::RenderGraph::DockRegion;
    using Vixen::RenderGraph::PanelDecl;
    Vixen::RenderGraph::IView& view = Vixen::App::EditorLayersAsView(*layersView_);
    const auto declare = [&](std::string id, std::string title, std::string document, DockRegion region,
                             uint32_t stack, float size, float minSize, bool closable, bool header,
                             Vixen::RenderGraph::PanelRect floatRect = {80.0f, 80.0f, 360.0f, 420.0f},
                             bool flyout = false) {
        PanelDecl decl;
        decl.id = std::move(id);
        decl.title = std::move(title);
        decl.view = &view;
        decl.document = std::move(document);
        decl.region = region;
        decl.stack = stack;
        decl.size = size;
        decl.minSize = minSize;
        decl.closable = closable;
        decl.header = header;
        decl.floatRect = floatRect;
        decl.transient = flyout;     // starts closed, never persisted
        decl.dismissible = flyout;   // Escape closes it
        dock.Declare(std::move(decl));
    };
    // R765 three regions: layers | viewport | inspector, plus the status line. The viewport is what
    // the dock leaves uncovered.
    declare("outliner", "Recipes", "assets/ui/editor_outliner.rml", DockRegion::Left, 0, 340.0f, 220.0f, true, true);
    declare("layers", "Layers", "assets/ui/editor_layers.rml", DockRegion::Left, 1, 340.0f, 220.0f, true, true);
    declare("inspector", "Inspector", "assets/ui/editor_inspector.rml", DockRegion::Right, 0, 320.0f, 220.0f, true, true);
    declare("status", "Status", "assets/ui/editor_status.rml", DockRegion::Bottom, 0, 28.0f, 24.0f, false, false);
    // sn-editorpicker1: the Add flyout, a Floating panel opened by the Layers toolbar's Add button (OpenPanel).
    // Transient (starts closed, never saved) and dismissible (Escape); the rect below is only the fallback size and
    // place, an Add click anchors it beside the button.
    declare(kPickerPanelId, "Add primitive", "assets/ui/editor_picker.rml", DockRegion::Floating, 0, 300.0f, 220.0f,
            true, true, {348.0f, 56.0f, 300.0f, 360.0f}, /*flyout=*/true);
}

void EditorApplication::AfterPanelVerb(const char* verb, Vixen::RenderGraph::DockResult result) {
    const std::string resultName(Vixen::RenderGraph::DockResultName(result));
    if (result == Vixen::RenderGraph::DockResult::Ok) {
        // Only a change the persisted layout contains is written (a flyout opening, moving or closing is not one).
        std::string error;
        if (!Panels().SaveLayoutIfChanged(error)) {
            VIXEN_LOG_WARNING(logger_, "[EDITOR/panels] layout save failed: " + error);
        }
    } else {
        // A refusal is the user's explicit layout action failing: it reaches the status line. A success does not
        // (it used to overwrite the message of the edit that closed the flyout: "layout: close").
        statusMessage_ = std::string("layout ") + verb + " refused: " + resultName;
    }
    VIXEN_LOG_INFO(logger_, std::string("[EDITOR/panels] verb=") + verb + " result=" + resultName +
                  " revision=" + std::to_string(Panels().Dock().Revision()));
    // A refused verb still dispatches Ok (the handler ran); the event names the refusal for agents.
    RecordAppFlowEvent(std::string("panel.") + verb +
                       (result == Vixen::RenderGraph::DockResult::Ok ? "" : "." + resultName));
}

bool EditorApplication::ConfigurePack(const std::string& packRoot, const std::string& schemaPath) {
    std::string error;
    if (!pack_.Configure(packRoot, schemaPath, Vixen::Editor::PackRecipeSource::InstalledTool(), error)) {
        ReportEditorError(error);
        return false;
    }
    VIXEN_LOG_INFO(logger_, "[EDITOR/state] pack root=" + pack_.PackRoot() + " id=" + pack_.PackId() +
                  " assets=" + pack_.AssetDirectory() +
                  " recipes=" + std::to_string(pack_.Recipes().size()));
    if (const auto ignored = pack_.IgnoredDocuments(); !ignored.empty()) {
        std::string names;
        for (const auto& name : ignored) names += (names.empty() ? "" : ", ") + name;
        ReportEditorError("The pack's " + pack_.AssetDirectory() + " folder has compiled recipes that the editor does "
                          "not open: " + names + ". Export them to .vxdt with yeroket-recipe.");
    }
    materialTable_ = Vixen::SVO::RuntimeMaterialTable::LoadFromPackRoot(packRoot);
    if (!materialTable_.Loaded()) {
        VIXEN_LOG_WARNING(logger_, "[EDITOR/materials] " + materialTable_.Diagnostic());
    }
    materialRows_.clear();
    materialRows_.reserve(materialTable_.Rows().size());
    if (layersView_ != nullptr) {
        std::vector<Vixen::App::EditorMaterialData> materials;
        materials.reserve(materialTable_.Rows().size());
        for (const auto& row : materialTable_.Rows()) {
            const std::string name = row.name != nullptr ? row.name : "";
            materialRows_.push_back({row.id, name, row.srgbColor});
            materials.push_back({std::to_string(row.id), name, {},
                                 "document-material-default-" + name,
                                 MaterialColorHex(row.srgbColor),
                                 Vixen::RenderGraph::UiKit::ContrastingTextHex(row.srgbColor)});
        }
        Vixen::App::RefreshEditorMaterialsView(*layersView_, materials);
    } else {
        for (const auto& row : materialTable_.Rows()) {
            materialRows_.push_back({row.id, row.name != nullptr ? row.name : "", row.srgbColor});
        }
    }
    RefreshRecipesView();
    if (layersView_ != nullptr) PublishPickerPrimitives();
    return true;
}

bool EditorApplication::OpenPackRecipe(const std::string& recipeId) {
    if (!FinishTextSave(/*wait=*/true)) return false;
    FinishTextCompile(/*wait=*/true);
    const auto* recipe = pack_.Find(recipeId);
    if (recipe == nullptr) {
        ReportEditorError("the open pack has no recipe '" + recipeId + "'");
        return false;
    }
    std::string problem;
    if (!pack_.Ready(*recipe, problem)) {
        ReportEditorError(problem);
        return false;
    }
    const std::string path = recipe->document;
    if (GetRenderGraph() == nullptr) {
        // First document, before Prepare(): the ordinary initial load.
        if (!LoadDocument(path)) return false;
    } else {
        if (!AdoptPackRecipe(*recipe)) return false;
        reframePending_ = true;
    }
    openRecipeId_ = recipeId;
    RefreshRecipesView();
    if (layersView_ != nullptr) PublishPickerPrimitives();
    std::ostringstream state;
    state << "[EDITOR/state] open recipe=" << recipeId << " path=" << recipe->path
          << " layers=" << doc_.LayerCount() << " mask=" << doc_.EnabledMask() << " parameters=[";
    for (uint32_t i = 0; i < doc_.ParameterCount(); ++i) {
        if (i) state << ',';
        state << doc_.ParameterName(i) << '=' << doc_.ParameterValue(i);
    }
    state << "] names=[";
    for (uint32_t i = 0; i < doc_.LayerCount(); ++i) {
        if (i) state << ',';
        state << doc_.LayerName(i);
    }
    state << ']';
    VIXEN_LOG_INFO(logger_, state.str());
    return true;
}

void EditorApplication::PreTick() {
    TraceEditorLatency("frame", "begin", updateTick_);
    AttachAppFlowEventBus();
    if (channelPaused_ && channelStepBudget_ == 0) return;
    // Capture-fixture controls (VIXEN_EDITOR_CAPTURE_FRAMES / VIXEN_EDITOR_CAPTURE_DIR), parsed once.
    // Unset envs leave them empty, so the interactive editor is unchanged. Edits are never injected
    // here: an agent or test drives them through the AppFlow channel (R468.4).
    if (!captureEnvParsed_) {
        captureEnvParsed_ = true;
        if (const char* captureEnv = std::getenv("VIXEN_EDITOR_CAPTURE_FRAMES")) {
            captureFrames_ = ParseCaptureFrames(captureEnv, logger_.get());
        }
        if (const char* dirEnv = std::getenv("VIXEN_EDITOR_CAPTURE_DIR")) {
            captureDir_ = dirEnv;
        }
    }
}

void EditorApplication::Update() {
    PumpAppFlowChannel();
    StartPendingReadbacks();
    if (channelPaused_ && channelStepBudget_ == 0) return;
    VulkanGraphApplication::Update();
    if (IsShutdownRequested()) return;

    // The base update swaps a finished shader in; the frame that shows it needs its bounds and camera.
    ShowHeldView();

    // PanelDockHost has already placed the current layout in the base update. Reframe once when the free viewport
    // changes (ResizeRegion, window resize), and only while the camera still shows the automatic frame: a zoom or pan
    // is the user's own until the next FrameAsset or open.
    if (hasFrame_ && !cameraPlacedByUser_ && Panels().Frame().viewport != lastFramedViewport_) ApplyCameraFrame();

    // Inc-2b M3 (carried over from the M2 validator): the base VulkanGraphApplication::Update's
    // try/catch (VulkanGraphApplication.cpp) is scoped to that method's OWN body -- it returns
    // before control reaches here, so nothing below is actually covered by it. A prior version of
    // this comment claimed otherwise; wrap this override's own body in its own guard (mirroring
    // the base method's catch shape) so the no-throw-across-the-tick contract (design §5) really
    // holds for the toggle/undo/capture/script code added in Inc-2b, not just by assertion.
    try {
    // T1.2: check the external facade before this tick's input dispatch. A successful compatible
    // reload therefore supplies the new trigger/key tables to the running editor immediately;
    // a rejected candidate leaves the already-loaded runtime untouched.
    PollAppFlowFile();
    FinishTextSave(/*wait=*/false);
    PollRecipeTexts();
    // Drain UI clicks (S4 pattern) and dispatch by selector -- carries no behavior itself; the
    // registered ToggleLayer/Return handlers decide what the click means (design §4.3). A
    // selector with no binding (a non-editor UI hit) resolves to RejectedByState and is ignored.
    // Clicking a picker row is already the commit action for the focused filter. RmlUi also
    // reports the filter's blur as a typed commit in the same frame; dispatching that second
    // selector would run ChoosePrimitive as well (for a node or recipe row this can create an
    // unrelated layer, or publish a false InvalidPrimitive status). Suppress only that paired
    // picker-filter commit; ordinary text-field commits retain their existing path.
    bool pickerRowClicked = false;
    if (auto* selection = GetUiSelectionProviderNode()) {
        const std::string clickedId = selection->DrainClickedElementId();
        // A text control's id is a selector pattern with a value slot, not a selector: clicking it focuses it
        // (the Rml context took the press); nothing dispatches until a value is committed.
        if (!clickedId.empty() && !Vixen::RenderGraph::HasValueSlot(clickedId)) {
            pickerRowClicked = clickedId.rfind("primitive-", 0) == 0 ||
                               clickedId.rfind("recipe-ref-", 0) == 0 ||
                               (clickedId.rfind("layer-", 0) == 0 && clickedId.find("-node-") != std::string::npos);
            TraceEditorLatency("dispatch", "begin", updateTick_);
            clickAnchorElementId_ = clickedId;
            rt_.DispatchBySelector(clickedId);
            clickAnchorElementId_.clear();
            TraceEditorLatency("dispatch", "end", updateTick_);
        }
    }
    // Typed values committed by text controls (Enter / blur after an edit): the control's id is the selector
    // with its value slot filled, so a commit is one DispatchBySelector like a click. The runtime refuses a
    // bad value through the handler's normal diagnostic path; UIRenderNode re-reads the model afterwards so
    // the field shows the accepted (or unchanged) value.
    if (auto* ui = GetUiRenderNode()) {
        for (const auto& commit : ui->DrainCommittedInputs()) {
            // A picker row closes the floating panel before RmlUi delivers the filter blur
            // commit. Treat that queued selector as stale even if it arrives on the next
            // update, not as a second ChoosePrimitive action.
            if (commit.selector.rfind("picker-filter-", 0) == 0 &&
                (pickerRowClicked || !PickerOpen())) continue;
            TraceEditorLatency("dispatch", "begin", updateTick_);
            const auto result = rt_.DispatchBySelector(commit.selector);
            if (result == Vixen::AppFlow::DispatchResult::RejectedByState) {
                ReportEditorError(commit.text.empty()
                                      ? "the field '" + commit.elementId + "' needs a value"
                                      : "no action is bound to the typed field '" + commit.elementId + "' (value '" + commit.text + "')",
                                  "RefusedEdit");
            }
            TraceEditorLatency("dispatch", "end", updateTick_);
        }
    }

    // Keybindings: dispatch by chord, edge-detected (press-only, not held-repeat) via KeyMap.h's
    // GLFW-keycode -> KeyId map. Carries no behavior itself -- DispatchByKey resolves the chord
    // through the InputProfile to whichever action is bound (Save/Undo/Redo/Return), then routes
    // it through the same registered-handler path a UI click uses. An unbound chord (or Esc
    // outside Settings) resolves to RejectedByState and is ignored, never a crash.
    auto* keyboard = [&]() -> Vixen::RenderGraph::InputNode* {
        auto* graph = GetRenderGraph();
        return graph ? static_cast<Vixen::RenderGraph::InputNode*>(graph->GetInstanceByName("input_handler")) : nullptr;
    }();
    if (keyboard) {
        // Key state comes from InputNode's event-derived held set (the callback queue every input takes,
        // ProcessPendingInput having already folded this frame's events), not from polling the window: a
        // scripted appflow.input key and a person's key are the same thing here.
        // Every mapped key is edge-detected; each press resolves its chord (key + live modifiers) through
        // the runtime's InputProfile, so a [FlowKeyDefault] on any declared key binds with no change here.
        // An unbound chord (or Esc outside Settings) resolves to RejectedByState and is ignored.
        // A focused text control owns the keyboard: the edge state still advances, the chord is dropped, so typing
        // "s" into a field never saves and a key held across a blur does not fire late.
        const auto* ui = GetUiRenderNode();
        const bool typing = ui && ui->WantsKeyboard();
        keyEdges_.Poll([keyboard](int key) { return keyboard->IsRawKeyHeld(key); },
                       [this](Vixen::AppFlow::Generated::KeyChord chord) { (void)rt_.DispatchByKey(chord); },
                       typing);
    }
    StepDock();
    TranslateCameraInput();
    StepParameterScrub();

    // Inc-B (design §4a): the per-frame .changed<LayerMask>() reconcile, placed AFTER all input
    // dispatch above (UI click + keybindings) so an EXTERNAL write picked up this frame lands in
    // the same dirty_ re-flatten tail below as an input-driven toggle would. The input path's own
    // same-frame echo (inside the ToggleLayer handler) already covers the self case; this call is
    // what makes a non-input Gaia write reach the view at all.
    if (pendingReopenSaved_) {
        pendingReopenSaved_ = false;
        if (!ReopenSavedDocument()) {
            VIXEN_LOG_ERROR(logger_, "[EditorApplication] ReopenSaved failed: " + lastEditorError_);
        }
    }
    if (pendingSaveRecipeAs_.has_value()) {
        const std::string name = std::move(*pendingSaveRecipeAs_);
        pendingSaveRecipeAs_.reset();
        if (!SaveRecipeAs(name)) VIXEN_LOG_WARNING(logger_, "[EditorApplication] " + lastEditorError_);
    }
    if (pendingOpenRecipe_.has_value()) {
        const std::string recipeId = std::move(*pendingOpenRecipe_);
        pendingOpenRecipe_.reset();
        if (!OpenPackRecipe(recipeId)) {
            VIXEN_LOG_ERROR(logger_, "[EditorApplication] OpenRecipe failed: " + lastEditorError_);
        }
    }

    StepPicker();
    ReconcileLayersView();
    RefreshStatusView();
    if (doc_.EnabledMask() != channelObservedMask_) {
        channelObservedMask_ = doc_.EnabledMask();
        RecordAppFlowEvent("view.reconcile");
    }

    // Re-flatten + re-upload on the next tick after a toggle (dirty-flag pattern — no
    // MarkNeedsRecompile; SetRecipePool inside ApplyDocumentToScene already sets the
    // BodyOctreeSceneNode's own recipeDirty_ flag for the in-Execute re-materialize).
    // Inc-2: dirty_ is now owned here (the model no longer tracks edit state).
    if (dirty_) {
        dirty_ = false;
        VIXEN_LOG_DEBUG(logger_, "[EDITOR/diag] re-flatten tick=" + std::to_string(updateTick_) +
                       " mask=" + std::to_string(rt_.Layers().Mask()));
        const bool reframe = reframePending_;
        reframePending_ = false;
        if (!ApplyDocumentToScene(reframe)) {
            VIXEN_LOG_ERROR(logger_, "[EditorApplication] toggle re-apply failed: " + lastEditorError_);
        }
    }

    // Coverage is produced by the off-screen stored bake. Publish its stale/current state to the
    // bound View only on the frame thread; the producer may finish on a render worker.
    const uint64_t coverageGeneration =
        materialCoverageGeneration_.load(std::memory_order_acquire);
    if (coverageGeneration != materialCoverageUiGeneration_) {
        materialCoverageUiGeneration_ = coverageGeneration;
        RefreshLayersView();
    }

    // Inc-2b Task 4: schedule a capture after this tick's dirty_ re-flatten tail. PostTick performs
    // the readback after Render(), so the offscreen scene target contains the post-toggle image
    // and UI overlays cannot create a false-positive pixel difference.
    for (const long captureFrame : captureFrames_) {
        if (captureFrame != updateTick_) continue;
        const std::string path = captureDir_ + "/editor_capture_" + std::to_string(updateTick_) + ".png";
        // Canonical parseable line: correlates each capture PNG to the mask it was taken at, so the
        // R6 gate's residency smoke-check knows which frame is pre- vs post-first-edit.
        VIXEN_LOG_INFO(logger_, "[EDITOR/state] capture tick=" + std::to_string(updateTick_) +
                       " mask=" + std::to_string(rt_.Layers().Mask()));
        pendingCapturePath_ = path;
    }

    // Advanced AFTER this tick's script/capture checks above compare against it, so updateTick_
    // is 0 on the very first Update() call rather than 1 (the pre-existing ++ prefix here made a
    // scripted "@0"/capture-frame-0 entry permanently un-hittable -- found live via the M3
    // windowed gate: editor_capture_0.png never appeared even though captureFrames_ contained 0).
    // Note frame 0 is still not a useful CAPTURE frame regardless of this fix -- it is the first
    // Render() call and the document graph has not drawn a completed frame before it.
    // Scripted ACTIONS (toggle/undo/redo) at frame 0 are unaffected by that -- they mutate the
    // mask/ActionStack regardless of what's on screen yet.
    ++updateTick_;
    if (channelPaused_ && channelStepBudget_ > 0) --channelStepBudget_;
    } catch (const std::exception& e) {
        ReportEditorError(std::string("Update failed: ") + e.what());
        VIXEN_LOG_ERROR(logger_, "[EditorApplication] Update: " + lastEditorError_);
    } catch (...) {
        ReportEditorError("Update failed: unknown (non-std) exception");
        VIXEN_LOG_ERROR(logger_, "[EditorApplication] Update: " + lastEditorError_);
    }
    ++channelUpdateSerial_;  // E6b: this Update ran to its end; the next presented frame reflects it
}

void EditorApplication::PostTick() {
    TraceEditorLatency("frame", "end", updateTick_ - 1);
    // VulkanApplicationBase::Tick calls this only after Render(), when compute_render_target
    // contains the completed scene image for the Update tick that scheduled the capture.
    if (!pendingCapturePath_.empty()) {
        const std::string path = pendingCapturePath_;
        std::string captureErr;
        TraceEditorLatency("readback", "begin", updateTick_ - 1);
        if (!CaptureFrameToPng(path, captureErr) && pendingCapture_ == nullptr) {
            VIXEN_LOG_ERROR(logger_, "[EditorApplication] CaptureFrameToPng failed for " + path + ": " + captureErr);
        }
        TraceEditorLatency("readback", "end", updateTick_ - 1);
    }
    VulkanGraphApplication::PostTick();
    ++channelPresentedFrame_;
    ReportUiReloads();
    for (auto pending = channelActionPending_.begin(); pending != channelActionPending_.end();) {
        if (channelUpdateSerial_ >= pending->second) {
            channelActionFrames_[pending->first] = channelPresentedFrame_;
            pending = channelActionPending_.erase(pending);
        } else {
            ++pending;
        }
    }
    if (appFlowChannel_) {
        appFlowChannel_->SetPresentedFrame(channelPresentedFrame_);
        StartPendingReadbacks();
        PumpAppFlowChannel();
    }
}

void EditorApplication::PumpAppFlowChannel() {
    if (!appFlowChannel_) {
        appFlowChannel_ = std::make_unique<AppFlowChannel>();
        std::string error;
        if (!appFlowChannel_->Start(error)) {
            VIXEN_LOG_ERROR(logger_, "[AppFlow/channel] start failed: " + error);
            appFlowChannel_.reset();
            return;
        }
        channelObservedMask_ = doc_.EnabledMask();
        VIXEN_LOG_INFO(logger_, "[AppFlow/channel] descriptor=" + appFlowChannel_->DescriptorPath());
    }
    appFlowChannel_->Poll([this](const std::string& request) {
        return HandleAppFlowRequest(request);
    });
}

void EditorApplication::StartPendingReadbacks() {
    using namespace Vixen::RenderGraph;
    using Vixen::Vulkan::Resources::IRenderTarget;

    const auto now = std::chrono::steady_clock::now();
    const auto timeout = EditorReadbackTimeout();
    for (auto it = channelReadbacks_.begin(); it != channelReadbacks_.end();) {
        PendingReadback& pending = it->second;
        if (now - pending.requestedAt < timeout) {
            ++it;
            continue;
        }
        const auto elapsed = std::chrono::duration_cast<std::chrono::seconds>(now - pending.requestedAt).count();
        const std::string phase = pending.enqueued ? "readback fence" : "render target/frame";
        const std::string diagnostic =
            "R796: editor AppFlow readback timed out after " + std::to_string(elapsed) +
            "s while waiting for the " + phase + " (frame=" + std::to_string(pending.frame) +
            ", requiredUpdateSerial=" + std::to_string(pending.requiredSerial) + ")";
        VIXEN_LOG_ERROR(logger_, "[EditorApplication] " + diagnostic);
        channelReadbackResults_[it->first] = nlohmann::json{{"error", diagnostic}}.dump();
        it = channelReadbacks_.erase(it);
    }
    if (channelReadbacks_.empty()) return;

    auto* graph = GetRenderGraph();
    auto* deviceNode = graph
        ? static_cast<DeviceNode*>(graph->GetInstanceByName("main_device")) : nullptr;
    auto* device = deviceNode ? deviceNode->GetVulkanDevice() : nullptr;
    if (!graph || !device) {
        for (auto it = channelReadbacks_.begin(); it != channelReadbacks_.end();) {
            channelReadbackResults_[it->first] = nlohmann::json{{"error",
                "R796: render graph/device is unavailable for editor AppFlow readback"}}.dump();
            it = channelReadbacks_.erase(it);
        }
        return;
    }

    auto* target = static_cast<IRenderTarget*>(nullptr);
    // The swapchain's IRenderTarget::GetCurrentIndex() is never advanced after an acquire (it stays 0),
    // so the image just presented comes from the swapchain node itself (E6b).
    uint32_t imageIndex = 0;
    bool haveImageIndex = false;
    if (auto* swapInstance = graph->GetInstanceByName("main_swapchain")) {
        auto* swapNode = static_cast<SwapChainNode*>(swapInstance);
        target = swapNode->GetSwapchainPublic();
        imageIndex = swapNode->GetCurrentImageIndex();
        haveImageIndex = true;
    }
    if (!target) {
        // In the offscreen editor path, compute_render_target is the pre-blit scene image. The
        // presentation target is the image that receives the blit and UI composite, matching the
        // offscreen-before-WSI capture path used by the main application (and HUD captures).
        const char* targetName = GetPresentationTarget() == PresentationTarget::Offscreen
            ? "main_offscreen_target" : "compute_render_target";
        auto* renderTargetInstance = graph->GetInstanceByName(targetName);
        if (renderTargetInstance) {
            Resource* output = renderTargetInstance->GetOutput(0, 0);
            if (output) target = output->GetHandle<IRenderTarget*>();
        }
    }
    if (target && !haveImageIndex) imageIndex = target->GetCurrentIndex();
    if (!target) {
        for (auto it = channelReadbacks_.begin(); it != channelReadbacks_.end();) {
            channelReadbackResults_[it->first] = nlohmann::json{{"error",
                "R796: native editor presentation render target is unavailable"}}.dump();
            it = channelReadbacks_.erase(it);
        }
        return;
    }

    const VkExtent2D extent = target->GetExtent();
    const auto asU32 = [](const nlohmann::json& value, const char* name) -> uint32_t {
        if ((!value.is_number_unsigned() && !value.is_number_integer()) || value.is_boolean()) {
            throw std::runtime_error(std::string(name) + " must be an integer");
        }
        const int64_t raw = value.get<int64_t>();
        if (raw < 0 || static_cast<uint64_t>(raw) > std::numeric_limits<uint32_t>::max()) {
            throw std::runtime_error(std::string(name) + " is outside the valid pixel range");
        }
        return static_cast<uint32_t>(raw);
    };
    const auto clampRect = [&](double minX, double minY, double maxX, double maxY,
                               uint32_t& x, uint32_t& y, uint32_t& width, uint32_t& height) {
        const int64_t left = std::clamp<int64_t>(static_cast<int64_t>(std::floor(minX)), 0, extent.width);
        const int64_t top = std::clamp<int64_t>(static_cast<int64_t>(std::floor(minY)), 0, extent.height);
        const int64_t right = std::clamp<int64_t>(static_cast<int64_t>(std::ceil(maxX)), 0, extent.width);
        const int64_t bottom = std::clamp<int64_t>(static_cast<int64_t>(std::ceil(maxY)), 0, extent.height);
        if (right <= left || bottom <= top) throw std::runtime_error("selection has no visible pixels in the native frame");
        x = static_cast<uint32_t>(left); y = static_cast<uint32_t>(top);
        width = static_cast<uint32_t>(right - left); height = static_cast<uint32_t>(bottom - top);
    };

    for (auto it = channelReadbacks_.begin(); it != channelReadbacks_.end();) {
        PendingReadback& pending = it->second;
        // E6b: a dispatch-attached readback waits for the first frame presented after an Update that
        // reflected its action (View reconcile + scene re-apply), then reads that frame.
        const bool actionBound = pending.requiredSerial != 0;
        if (pending.enqueued) { ++it; continue; }
        if (actionBound) {
            if (channelUpdateSerial_ < pending.requiredSerial) { ++it; continue; }
            pending.frame = channelPresentedFrame_;
        } else if (pending.frame > channelPresentedFrame_) { ++it; continue; }
        const std::string key = it->first;
        try {
            if (ForceEditorReadbackFenceTimeout()) {
                // Diagnostic-only fixture: leave the request pending so the bounded timeout path
                // proves a missing fence cannot strand the producer.
                pending.enqueued = true;
                ++it;
                continue;
            }
            if (!actionBound && pending.frame < channelPresentedFrame_) {
                throw std::runtime_error("selected frame passed before its readback was staged");
            }
            const nlohmann::json spec = nlohmann::json::parse(pending.spec);
            const nlohmann::json selection = spec.contains("selection")
                ? spec.at("selection") : spec;
            const std::string format = spec.value("format", std::string("png"));
            if (format != "png" && format != "raw") throw std::runtime_error("format must be png or raw");
            if (!selection.is_object() || !selection.contains("type") || !selection.at("type").is_string()) {
                throw std::runtime_error("selection requires a type");
            }
            const std::string type = selection.at("type").get<std::string>();
            uint32_t x = 0, y = 0, width = extent.width, height = extent.height;
            if (type == "fullFrame") {
                // Native target extent is the full-frame contract.
            } else if (type == "screenRect") {
                x = asU32(selection.at("x"), "x");
                y = asU32(selection.at("y"), "y");
                width = asU32(selection.at("width"), "width");
                height = asU32(selection.at("height"), "height");
            } else if (type == "selector") {
                if (!selection.contains("selector") || !selection.at("selector").is_string()) {
                    throw std::runtime_error("selector selection requires a selector string");
                }
                auto* uiNode = GetUiRenderNode();
                Rml::Context* context = uiNode ? uiNode->GetUiContext() : nullptr;
                if (!context) throw std::runtime_error("UI context is unavailable in this session");
                std::string selector = selection.at("selector").get<std::string>();
                if (!selector.empty() && selector.front() == '#') selector.erase(selector.begin());
                Rml::Element* root = context->GetRootElement();
                Rml::Element* element = root ? root->GetElementById(selector) : nullptr;
                if (!element) throw std::runtime_error("UI selector did not resolve to an element id");
                const auto offset = element->GetAbsoluteOffset(Rml::BoxArea::Border);
                const auto size = element->GetBox().GetSize(Rml::BoxArea::Border);
                clampRect(offset.x, offset.y, offset.x + size.x, offset.y + size.y, x, y, width, height);
            } else if (type == "sceneInstance") {
                if (!selection.contains("reference") || !selection.at("reference").is_object()) {
                    throw std::runtime_error("sceneInstance requires a typed reference object");
                }
                const auto& reference = selection.at("reference");
                if (reference.value("type", std::string{}) != "bodyInstance" || !reference.contains("index")) {
                    throw std::runtime_error("scene instance reference must use type bodyInstance and an index");
                }
                const uint32_t index = asU32(reference.at("index"), "reference.index");
                auto* scene = static_cast<BodyOctreeSceneNode*>(graph->GetInstanceByName("body_octree_scene"));
                auto* camera = static_cast<CameraNode*>(graph->GetInstanceByName("raymarch_camera"));
                if (!scene || !camera || index >= scene->GetInstances().size()) {
                    throw std::runtime_error("scene instance or camera reference is unavailable");
                }
                const glm::mat4 localToWorld = Vixen::SVO::ToMat4(scene->GetInstances()[index].transform.localToWorld);
                const glm::mat4 viewProjection = camera->GetCurrentViewProj();
                double minX = std::numeric_limits<double>::infinity();
                double minY = std::numeric_limits<double>::infinity();
                double maxX = -std::numeric_limits<double>::infinity();
                double maxY = -std::numeric_limits<double>::infinity();
                // The body in the picture; the document may be ahead of it.
                const glm::vec3 center = shownBody_.boundCenter;
                const glm::vec3 radius(shownBody_.boundRadius);
                for (uint32_t corner = 0; corner < 8; ++corner) {
                    const glm::vec3 local = center + glm::vec3(
                        (corner & 1u) ? radius.x : -radius.x,
                        (corner & 2u) ? radius.y : -radius.y,
                        (corner & 4u) ? radius.z : -radius.z);
                    const glm::vec4 clip = viewProjection * localToWorld * glm::vec4(local, 1.0f);
                    if (clip.w <= 1e-5f) continue;
                    const double ndcX = clip.x / clip.w;
                    const double ndcY = clip.y / clip.w;
                    const double pixelX = (ndcX * 0.5 + 0.5) * extent.width;
                    const double pixelY = (0.5 - ndcY * 0.5) * extent.height;
                    minX = std::min(minX, pixelX); maxX = std::max(maxX, pixelX);
                    minY = std::min(minY, pixelY); maxY = std::max(maxY, pixelY);
                }
                if (!std::isfinite(minX) || !std::isfinite(minY)) {
                    throw std::runtime_error("scene instance bounds are behind the camera");
                }
                clampRect(minX, minY, maxX, maxY, x, y, width, height);
            } else {
                throw std::runtime_error("selection type must be fullFrame, screenRect, selector, or sceneInstance");
            }

            if (!appFlowReadback_) appFlowReadback_ = std::make_unique<AppFlowReadbackRing>();
            std::string error;
            if (!appFlowReadback_->Enqueue(key, pending.frame, device, device->queue,
                    device->graphicsQueueIndex, target, imageIndex, x, y, width, height, error)) {
                throw std::runtime_error(error);
            }
            pending.enqueued = true;
        } catch (const std::exception& exception) {
            channelReadbackResults_[key] = nlohmann::json{{"error",
                "R796: editor AppFlow readback failed: " + std::string(exception.what())}}.dump();
            it = channelReadbacks_.erase(it);
            continue;
        }
        ++it;
    }

    if (!appFlowReadback_) return;
    for (auto& completed : appFlowReadback_->Poll()) {
        auto pendingIt = channelReadbacks_.find(completed.key);
        if (pendingIt == channelReadbacks_.end()) continue;
        nlohmann::json response;
        if (!completed.error.empty()) {
            response = {{"error", "R796: editor AppFlow readback completion failed: " + completed.error}};
        } else {
            const auto responseStarted = std::chrono::steady_clock::now();
            const nlohmann::json spec = nlohmann::json::parse(pendingIt->second.spec);
            const std::string format = spec.value("format", std::string("png"));
            std::vector<uint8_t> pixels = completed.pixels;
            const bool bgra = completed.format == VK_FORMAT_B8G8R8A8_UNORM ||
                              completed.format == VK_FORMAT_B8G8R8A8_SRGB;
            std::string encodedFormat = format;
            if (format == "png") {
                if (bgra) {
                    for (size_t p = 0; p + 3 < pixels.size(); p += 4) std::swap(pixels[p], pixels[p + 2]);
                }
                std::vector<uint8_t> png;
                const int pngOk = stbi_write_png_to_func(
                    &AppendPngBytes, &png, static_cast<int>(completed.width),
                    static_cast<int>(completed.height), 4, pixels.data(),
                    static_cast<int>(completed.width * 4));
                if (!pngOk || png.empty()) {
                    response = {{"error", "PNG encoding failed"}};
                } else {
                    encodedFormat = "png";
                    response = {
                        {"format", encodedFormat}, {"mimeType", "image/png"},
                        {"pixelsBase64", Base64Encode(png.data(), png.size())},
                        {"hash", Vixen::Hash::ComputeHash64(completed.pixels)},
                        {"pixelFormat", bgra ? "BGRA8" : "RGBA8"},
                        {"frame", completed.frame}, {"x", completed.x}, {"y", completed.y},
                        {"width", completed.width}, {"height", completed.height},
                        {"nativeWidth", extent.width}, {"nativeHeight", extent.height},
                        {"transferBytes", completed.transferBytes},
                        {"fullImageTransferFallback", completed.fullImageTransferFallback},
                        {"submitCpuUs", completed.enqueueCpuUs},
                        {"readbackRoundTripUs", std::chrono::duration_cast<std::chrono::microseconds>(
                            std::chrono::steady_clock::now() - pendingIt->second.requestedAt).count()}
                    };
                }
            } else {
                response = {
                    {"format", "raw"}, {"mimeType", bgra ? "application/x-bgra8" : "application/x-rgba8"},
                    {"pixelsBase64", Base64Encode(completed.pixels.data(), completed.pixels.size())},
                    {"hash", Vixen::Hash::ComputeHash64(completed.pixels)},
                    {"pixelFormat", bgra ? "BGRA8" : "RGBA8"},
                    {"frame", completed.frame}, {"x", completed.x}, {"y", completed.y},
                    {"width", completed.width}, {"height", completed.height},
                    {"nativeWidth", extent.width}, {"nativeHeight", extent.height},
                    {"transferBytes", completed.transferBytes},
                    {"fullImageTransferFallback", completed.fullImageTransferFallback},
                    {"submitCpuUs", completed.enqueueCpuUs},
                    {"readbackRoundTripUs", std::chrono::duration_cast<std::chrono::microseconds>(
                        std::chrono::steady_clock::now() - pendingIt->second.requestedAt).count()}
                };
            }
            if (!response.contains("error")) {
                const uint64_t encodeHashCpuUs = static_cast<uint64_t>(
                    std::chrono::duration_cast<std::chrono::microseconds>(
                        std::chrono::steady_clock::now() - responseStarted).count());
                response["mapCropCpuUs"] = completed.completionCpuUs;
                response["encodeHashCpuUs"] = encodeHashCpuUs;
                response["frameTimeImpactUs"] = completed.enqueueCpuUs + completed.completionCpuUs + encodeHashCpuUs;
            }
        }
        channelReadbackResults_[completed.key] = response.dump();
        channelReadbacks_.erase(pendingIt);
    }
}

void EditorApplication::ReportUiReloads() {
    auto* ui = GetUiRenderNode();
    if (!ui) return;
    for (const auto& reload : ui->DrainDocumentReloads()) {
        nlohmann::json files = nlohmann::json::array();
        for (const auto& file : reload.files) files.push_back(UiReloadFileJson(file));
        RecordAppFlowEvent("ui.reloaded", {{"document", reload.document}, {"ok", reload.ok},
                                           {"forced", reload.forced}, {"files", std::move(files)}});
        if (!reload.ok) {
            const auto& error = reload.files.front();
            // The status line is narrow: the file's name and line, not its whole path (the channel event and the
            // ui.reload result carry the full path).
            ReportEditorError(std::filesystem::path(error.file).filename().string() + ":" + std::to_string(error.line) +
                              ": " + error.message, "UiReload");
            RefreshStatusView();
        } else if (lastEditorDiagnosticCode_ == "UiReload") {
            ClearEditorError();  // the document that failed reloaded: the located error is stale
            RefreshStatusView();
        }
    }
}

void EditorApplication::ReportEditorDiagnostic(const Vixen::Editor::DocumentDiagnostic& diagnostic) {
    ReportEditorError(diagnostic.message, std::string(magic_enum::enum_name(diagnostic.code)));
}

void EditorApplication::ReportEditorError(std::string message, std::string code) {
    lastEditorError_ = std::move(message);
    lastEditorDiagnosticCode_ = std::move(code);
    VIXEN_LOG_WARNING(logger_, "[EditorApplication] diagnostic " + lastEditorDiagnosticCode_ + ": " + lastEditorError_);
    RecordAppFlowEvent("diagnostic", {{"code", lastEditorDiagnosticCode_}, {"message", lastEditorError_}});
}

void EditorApplication::ClearEditorError() {
    lastEditorError_.clear();
    lastEditorDiagnosticCode_.clear();
}

void EditorApplication::AttachAppFlowEventBus() {
    using namespace Vixen::AppFlow;
    auto* graph = GetRenderGraph();
    auto* bus = graph ? graph->GetMessageBus() : nullptr;
    if (!bus || bus == appFlowBus_) return;
    appFlowBus_ = bus;
    rt_.SetEventBus(bus, /*sender*/ 1);
    // The runtime publishes with PublishImmediate on this thread; the channel log mirrors what it says.
    bus->Subscribe(AppFlowEdgeEvent::TYPE, [this](const Vixen::EventBus::BaseEventMessage& message) {
        const auto& edge = static_cast<const AppFlowEdgeEvent&>(message);
        RecordAppFlowEvent("flow.edge", {{"edge", edge.edgeId}, {"cause", edge.cause.identity},
                                         {"from", std::string(magic_enum::enum_name(edge.from))},
                                         {"to", std::string(magic_enum::enum_name(edge.to))}});
        return false;
    });
    bus->Subscribe(AppFlowDiagnosticEvent::TYPE, [this](const Vixen::EventBus::BaseEventMessage& message) {
        const auto& diagnostic = static_cast<const AppFlowDiagnosticEvent&>(message);
        RecordAppFlowEvent("flow.diagnostic", {{"message", diagnostic.message}});
        return false;
    });
    bus->Subscribe(AppFlowChangedEvent::TYPE, [this](const Vixen::EventBus::BaseEventMessage& message) {
        const auto& changed = static_cast<const AppFlowChangedEvent&>(message);
        static constexpr const char* kKind[] = {"flow.state", "flow.action", "flow.undone", "flow.redone"};
        RecordAppFlowEvent(kKind[static_cast<int>(changed.kind)],
                           {{"actionId", static_cast<uint16_t>(changed.action)}, {"group", changed.group}});
        return false;
    });
}

void EditorApplication::RecordAppFlowEvent(const std::string& type) {
    RecordAppFlowEvent(type, nlohmann::json::object());
}

void EditorApplication::RecordAppFlowEvent(const std::string& type, nlohmann::json detail) {
    if (!appFlowChannel_) return;
    using namespace Vixen::AppFlow;
    using namespace Vixen::AppFlow::Generated;
    nlohmann::json event{
        {"sequence", ++channelEventSequence_},
        {"type", type},
        {"frame", channelPresentedFrame_},
        {"flowState", EnumRecord(rt_.Current())},
        {"undoDepth", rt_.Stack().UndoDepth()},
        {"redoDepth", rt_.Stack().RedoDepth()},
        {"layerMask", doc_.EnabledMask()}
    };
    if (!detail.empty()) event["detail"] = std::move(detail);
    channelEvents_.push_back(event.dump());
    if (channelEvents_.size() > 256) channelEvents_.erase(channelEvents_.begin());
}

std::optional<std::string> EditorApplication::HandleAppFlowRequest(const std::string& rawRequest) {
    using namespace Vixen::AppFlow;
    using namespace Vixen::AppFlow::Generated;

    const nlohmann::json request = nlohmann::json::parse(rawRequest);
    if (!request.is_object() || !request.contains("method") || !request.at("method").is_string()) {
        throw std::runtime_error("request requires a method string");
    }
    const std::string method = request.at("method").get<std::string>();
    const nlohmann::json params = request.value("params", nlohmann::json::object());
    if (!params.is_object()) throw std::runtime_error("params must be an object");

    if (method == "appflow.list") {
        nlohmann::json actions = nlohmann::json::array();
        for (const auto& declaration : kActionDecls) {
            nlohmann::json paramList = nlohmann::json::array();
            for (uint32_t i = 0; i < declaration.paramCount; ++i) {
                paramList.push_back({{"name", declaration.params[i].name},
                                     {"type", ParamTypeName(declaration.params[i].type)}});
            }
            actions.push_back({{"id", static_cast<uint16_t>(declaration.id)},
                               {"name", std::string(magic_enum::enum_name(declaration.id))},
                               {"params", std::move(paramList)}});
        }
        nlohmann::json selectors = nlohmann::json::array();
        const std::span<const AppFlowElementTrigger> triggerTable = appFlowBlob_
            ? appFlowBlob_->View().elementTriggerTable() : std::span<const AppFlowElementTrigger>(kElementTriggers);
        const std::span<const AppFlowKeyDefault> keyTable = appFlowBlob_
            ? appFlowBlob_->View().keyDefaultTable() : std::span<const AppFlowKeyDefault>(kKeyDefaults);
        for (const auto& trigger : triggerTable) {
            selectors.push_back({{"id", trigger.id}, {"pattern", trigger.elementPattern},
                                 {"actionId", static_cast<uint16_t>(trigger.action)},
                                 {"param", trigger.paramName}, {"on", trigger.on}});
        }
        nlohmann::json keys = nlohmann::json::array();
        for (const auto& key : keyTable) {
            keys.push_back({{"id", key.id}, {"actionId", static_cast<uint16_t>(key.action)},
                            {"key", std::string(magic_enum::enum_name(key.chord.key))},
                            {"mods", Vixen::Editor::ChordModNames(key.chord.mods)},
                            {"scope", EnumRecord(key.scope)}, {"state", EnumRecord(key.state)}});
        }
        nlohmann::json transitions = nlohmann::json::array();
        for (const auto& edge : kTransitions) {
            transitions.push_back({{"id", edge.id}, {"from", EnumRecord(edge.from)},
                                   {"to", EnumRecord(edge.to)},
                                   {"guard", std::string(magic_enum::enum_name(edge.guard))}});
        }
        nlohmann::json nouns = nlohmann::json::array();
        for (const auto noun : magic_enum::enum_values<ViewNounId>()) nouns.push_back(EnumRecord(noun));
        nlohmann::json dataTargets = nlohmann::json::array();
        for (const auto& target : kDataTargets) {
            dataTargets.push_back({{"actionId", static_cast<uint16_t>(target.action)},
                                   {"viewNoun", EnumRecord(target.viewNoun)}});
        }
        nlohmann::json states = nlohmann::json::array();
        for (const auto state : kStateIds) states.push_back(EnumRecord(state));
        return nlohmann::json{
            {"schema", {"shapeHash", kAppFlowShapeHash}},
            {"actions", std::move(actions)},
            {"selectors", std::move(selectors)},
            {"chords", std::move(keys)},
            {"transitions", std::move(transitions)},
            {"viewNouns", std::move(nouns)},
            {"dataTargets", std::move(dataTargets)},
            {"flow", {{"states", std::move(states)}, {"initial", EnumRecord(kInitialState)},
                       {"current", EnumRecord(rt_.Current())}}},
            {"undo", {{"depth", rt_.Stack().UndoDepth()}, {"redoDepth", rt_.Stack().RedoDepth()}}},
            {"frame", channelPresentedFrame_}
        }.dump();
    }

    if (method == "appflow.dispatch") {
        const nlohmann::json actionRequestId = request.value("id", nlohmann::json(nullptr));
        const std::string actionKey = RequestKey(actionRequestId);
        if (const auto deferred = channelDeferredDispatchResults_.find(actionKey);
            deferred != channelDeferredDispatchResults_.end()) {
            const auto pixels = channelReadbackResults_.find(actionKey);
            if (pixels == channelReadbackResults_.end()) return std::nullopt;
            const std::string deferredJson = deferred->second;
            const nlohmann::json image = nlohmann::json::parse(pixels->second);
            channelReadbackResults_.erase(pixels);
            channelDeferredDispatchResults_.erase(deferred);
            if (image.contains("error")) throw std::runtime_error(image.at("error").get<std::string>());
            nlohmann::json response = nlohmann::json::parse(deferredJson);
            response["readback"] = image;
            return response.dump();
        }
        if (params.contains("readback")) {
            const auto& visual = params.at("readback");
            if (!visual.is_object() || !visual.contains("selection") || !visual.at("selection").is_object()) {
                throw std::runtime_error("dispatch readback requires a selection object");
            }
        }
        const bool hasId = params.contains("actionId");
        const bool hasSelector = params.contains("selector");
        const bool hasChord = params.contains("chord");
        if (static_cast<int>(hasId) + static_cast<int>(hasSelector) + static_cast<int>(hasChord) != 1) {
            throw std::runtime_error("dispatch requires exactly one of actionId, selector, or chord");
        }
        DispatchResult result = DispatchResult::RejectedByState;
        FlowActionId actionId{};
        if (hasId) {
            actionId = ParseActionId(params.at("actionId"));
            const AppFlowActionDecl* declaration = nullptr;
            for (const auto& candidate : kActionDecls) if (candidate.id == actionId) declaration = &candidate;
            if (!declaration) throw std::runtime_error("actionId is not in the generated catalog");
            const nlohmann::json supplied = params.value("params", nlohmann::json::object());
            if (!supplied.is_object()) throw std::runtime_error("action params must be an object");
            if (supplied.size() != declaration->paramCount) {
                throw std::runtime_error("action params do not match the generated schema");
            }
            AppFlowRuntime::Params typedParams;
            for (uint32_t i = 0; i < declaration->paramCount; ++i) {
                const auto& schema = declaration->params[i];
                if (!supplied.contains(schema.name)) {
                    throw std::runtime_error(std::string("missing generated parameter: ") + schema.name);
                }
                typedParams.emplace_back(schema.name, ParamValueAsString(supplied.at(schema.name), schema.type));
            }
            result = rt_.DispatchById(actionId, typedParams);
        } else if (hasSelector) {
            if (!params.at("selector").is_string()) throw std::runtime_error("selector must be a string");
            result = rt_.DispatchBySelector(params.at("selector").get<std::string>());
        } else {
            const auto& chord = params.at("chord");
            if (!chord.is_object() || !chord.contains("key") || !chord.at("key").is_string()) {
                throw std::runtime_error("chord requires a generated key name");
            }
            const auto key = magic_enum::enum_cast<KeyId>(chord.at("key").get<std::string>());
            if (!key || *key == KeyId::None) throw std::runtime_error("unknown generated chord key");
            KeyMod mods = KeyMod::None;
            if (chord.contains("mods")) {
                if (!chord.at("mods").is_array()) throw std::runtime_error("chord mods must be an array");
                std::vector<std::string> names;
                for (const auto& modValue : chord.at("mods")) {
                    if (!modValue.is_string()) throw std::runtime_error("each chord mod must be a string");
                    names.push_back(modValue.get<std::string>());
                }
                if (!Vixen::Editor::ParseChordMods(names, mods)) {
                    throw std::runtime_error("unknown generated chord modifier");
                }
            }
            result = rt_.DispatchByKey({*key, mods});
        }
        const uint64_t requiredSerial = channelUpdateSerial_ + 1;
        channelActionFrames_.erase(actionKey);
        channelActionPending_[actionKey] = requiredSerial;
        RecordAppFlowEvent("dispatch");
        const nlohmann::json response{
            {"dispatchResult", {{"code", static_cast<int>(result)},
                                 {"name", std::string(magic_enum::enum_name(result))}}},
            {"actionId", actionRequestId},
            {"frame", channelPresentedFrame_ + 1},
            {"flowState", EnumRecord(rt_.Current())},
            {"undoDepth", rt_.Stack().UndoDepth()},
            {"redoDepth", rt_.Stack().RedoDepth()}
        };
        if (params.contains("readback")) {
            const auto& visual = params.at("readback");
            channelReadbacks_[actionKey] = PendingReadback{
                visual.dump(), channelPresentedFrame_ + 1, requiredSerial,
                std::chrono::steady_clock::now(), false};
            channelDeferredDispatchResults_[actionKey] = response.dump();
            return std::nullopt;
        }
        return response.dump();
    }

    if (method == "appflow.read") {
        if (params.contains("noun")) {
            ViewNounId noun{};
            const auto& input = params.at("noun");
            if (input.is_string()) {
                const auto parsed = magic_enum::enum_cast<ViewNounId>(input.get<std::string>());
                if (!parsed) throw std::runtime_error("noun name is not generated");
                noun = *parsed;
            } else if (input.is_number_integer()) {
                const auto numeric = input.get<int64_t>();
                bool found = false;
                for (const auto candidate : magic_enum::enum_values<ViewNounId>()) {
                    if (static_cast<uint32_t>(candidate) == numeric) { noun = candidate; found = true; break; }
                }
                if (!found) throw std::runtime_error("noun id is not generated");
            } else {
                throw std::runtime_error("noun must be a generated name or integer id");
            }
            // R766: the PanelLayout View's nouns read straight from the dock's layout rows.
            if (const std::string_view nounName = magic_enum::enum_name(noun); nounName.starts_with("PanelLayout_")) {
                const nlohmann::json layout = nlohmann::json::parse(Panels().LayoutJson());
                const std::string field(nounName.substr(std::string_view("PanelLayout_").size()));
                nlohmann::json value;
                if (field == "stacks" || field == "panels") value = layout.at(field);
                else if (field == "viewportLeft") value = layout.at("viewport").at("left");
                else if (field == "viewportTop") value = layout.at("viewport").at("top");
                else if (field == "viewportWidth") value = layout.at("viewport").at("width");
                else if (field == "viewportHeight") value = layout.at("viewport").at("height");
                else throw std::runtime_error("PanelLayout noun has no layout field");
                return nlohmann::json{{"noun", EnumRecord(noun)}, {"value", std::move(value)},
                                      {"frame", channelPresentedFrame_}}.dump();
            }
            for (const auto& target : kDataTargets) {
                if (target.viewNoun != noun) continue;
                uint32_t value = 0;
                if (!rt_.ReadData(target.action, value)) throw std::runtime_error("view noun is not readable in this editor session");
                return nlohmann::json{{"noun", EnumRecord(noun)}, {"value", value}, {"frame", channelPresentedFrame_}}.dump();
            }
            throw std::runtime_error("generated view noun has no readable Data action in this session");
        }

        nlohmann::json views = nlohmann::json::array();
        for (const auto& target : kDataTargets) {
            uint32_t value = 0;
            if (rt_.ReadData(target.action, value)) {
                views.push_back({{"noun", EnumRecord(target.viewNoun)}, {"value", value}});
            }
        }
        nlohmann::json recipes = nlohmann::json::array();
        for (const auto& recipe : pack_.Recipes()) {
            recipes.push_back({{"id", recipe.id}, {"open", recipe.id == openRecipeId_}});
        }
        nlohmann::json materials = nlohmann::json::array();
        for (const auto& material : materialRows_) {
            materials.push_back({{"slot", material.slot}, {"name", material.name}});
        }
        const auto materialCoverage = std::atomic_load_explicit(&materialCoverage_, std::memory_order_acquire);
        const uint64_t documentRevision = doc_.Revision();
        const uint64_t coverageRevision = materialCoverage != nullptr ? materialCoverage->revision : 0u;
        const bool coverageReady = materialCoverage != nullptr && !materialCoverage->stale &&
                                   coverageRevision == documentRevision;
        const auto& lookdevStates = Vixen::App::Lookdev::LightingPresets();
        const auto& reviewAngles = Vixen::App::Lookdev::ReviewAngles();
        const uint64_t previewFrame = RecipePreviewFrame();
        const bool previewWasPresented = previewRevisionSerial_ != 0 &&
            RecipePreviewSerial() >= previewRevisionSerial_ &&
            RecipePreviewSucceeded(previewRevisionSerial_) &&
            previewFrame != 0 && previewFrame <= channelPresentedFrame_;
        if (previewWasPresented) {
            previewRevisionPresented_ = previewRevisionRequested_;
        }
        return nlohmann::json{
            {"flowState", EnumRecord(rt_.Current())},
            {"undoDepth", rt_.Stack().UndoDepth()},
            {"redoDepth", rt_.Stack().RedoDepth()},
            {"lookdevState", lookdevStates[std::min<std::size_t>(lookdevState_, lookdevStates.size() - 1)].name},
            {"lookdevAngle", reviewAngles[std::min<std::size_t>(viewAngle_, reviewAngles.size() - 1)].name},
            {"views", std::move(views)},
            {"materials", std::move(materials)},
            {"pack", {{"root", pack_.PackRoot()}, {"id", pack_.PackId()}, {"recipes", std::move(recipes)},
                      {"open", openRecipeId_}, {"lastSaved", lastSavedPath_},
                      {"saving", textSave_.valid()}, {"compiling", textCompile_.valid()}}},
            {"panelLayout", nlohmann::json::parse(Panels().LayoutJson())},
            {"diagnostic", {{"code", lastEditorDiagnosticCode_}, {"message", lastEditorError_}}},
            {"editor", {{"documentRevision", documentRevision},
                         {"coverageRevision", coverageRevision},
                         {"coverageReady", coverageReady},
                         {"previewRevisionRequested", previewRevisionRequested_},
                         {"previewRevisionPresented", previewRevisionPresented_},
                         {"previewRevisionFrame", RecipePreviewFrame()},
                         {"statusLine", StatusMessage()}}},
            {"group", {{"open", channelGroupOpen_}, {"label", channelGroupLabel_}}},
            {"frame", channelPresentedFrame_}
        }.dump();
    }

    if (method == "appflow.subscribe") {
        const uint64_t after = params.value("after", uint64_t{0});
        nlohmann::json events = nlohmann::json::array();
        for (const auto& encoded : channelEvents_) {
            const auto event = nlohmann::json::parse(encoded);
            if (event.at("sequence").get<uint64_t>() > after) events.push_back(event);
        }
        return nlohmann::json{{"events", std::move(events)}, {"latestSequence", channelEventSequence_}}.dump();
    }

    if (method == "appflow.await_frame") {
        uint64_t frame = 0;
        if (params.contains("actionId")) {
            const std::string actionKey = RequestKey(params.at("actionId"));
            if (channelActionPending_.contains(actionKey)) return std::nullopt;  // not reflected yet
            const auto found = channelActionFrames_.find(actionKey);
            if (found == channelActionFrames_.end()) throw std::runtime_error("unknown actionId; dispatch it first");
            frame = found->second;
        } else if (params.contains("afterFrame") && params.at("afterFrame").is_number_integer()) {
            frame = params.at("afterFrame").get<uint64_t>() + 1;
        } else {
            throw std::runtime_error("await_frame requires actionId or afterFrame");
        }
        if (channelPresentedFrame_ < frame) return std::nullopt;
        return nlohmann::json{{"presented", true}, {"frame", channelPresentedFrame_}, {"targetFrame", frame}}.dump();
    }

    if (method == "appflow.begin_group" || method == "appflow.end_group") {
        const bool begin = method == "appflow.begin_group";
        std::string outcome = "Ok";
        if (begin) {
            const std::string label = params.value("label", std::string{});
            if (label.empty()) throw std::runtime_error("begin_group requires a non-empty label");
            if (channelGroupOpen_) {
                outcome = "NestedGroupRefused";
            } else {
                channelGroupOpen_ = true;
                channelGroupLabel_ = label;
                rt_.Stack().BeginGroup(++channelGroupSerial_);
                RecordAppFlowEvent("group.begin", {{"label", label}, {"group", channelGroupSerial_}});
            }
        } else if (!channelGroupOpen_) {
            outcome = "NoOpenGroupRefused";
        } else {
            rt_.Stack().EndGroup();
            channelGroupOpen_ = false;
            RecordAppFlowEvent("group.end", {{"label", channelGroupLabel_}, {"group", channelGroupSerial_}});
        }
        return nlohmann::json{{"group", {{"result", outcome}, {"open", channelGroupOpen_},
                                          {"label", channelGroupLabel_}}},
                              {"undoDepth", rt_.Stack().UndoDepth()},
                              {"redoDepth", rt_.Stack().RedoDepth()}}.dump();
    }

    if (method == "appflow.navigate") {
        // A flow transition named by its generated edge id (the ids appflow.list reports under
        // "transitions"); the runtime applies the edge's guard and records the cause.
        if (!params.contains("edge") || !params.at("edge").is_string()) {
            throw std::runtime_error("navigate requires a generated transition edge id");
        }
        const std::string edge = params.at("edge").get<std::string>();
        bool declared = false;
        for (const auto& candidate : kTransitions) if (edge == candidate.id) declared = true;
        if (!declared) throw std::runtime_error("edge is not in the generated transition catalog");
        const DispatchResult result = rt_.NavTo(edge, {FlowTriggerKind::System, "AppFlowChannel"});
        RecordAppFlowEvent("navigate", {{"edge", edge}, {"result", std::string(magic_enum::enum_name(result))}});
        return nlohmann::json{{"dispatchResult", {{"code", static_cast<int>(result)},
                                                   {"name", std::string(magic_enum::enum_name(result))}}},
                              {"flowState", EnumRecord(rt_.Current())}}.dump();
    }

    if (method == "appflow.input") {
        // Scripted input on the app's REAL input path (R468: the same path a person's input takes). Events are
        // queued exactly where the GLFW callbacks queue theirs (InputNode's ring), so they are folded into the
        // next frame's InputState and reach every consumer (the UI's text controls, the camera translation, the
        // selection providers) the way typed or pointed input does; nothing here dispatches an action directly.
        //   {"kind":"text","text":"1.5"}
        //   {"kind":"key","key":"Enter","action":"press|release|repeat|tap","mods":["Ctrl"]}   (key = a generated KeyId name)
        //   {"kind":"pointer","x":120,"y":80,"action":"move|press|release|click","button":"left|right|middle"}
        auto* graph = GetRenderGraph();
        auto* input = graph ? static_cast<Vixen::RenderGraph::InputNode*>(graph->GetInstanceByName("input_handler"))
                            : nullptr;
        if (!input) throw std::runtime_error("the running graph has no input node");
        const std::string kind = params.value("kind", std::string{});
        uint32_t queued = 0;
        if (kind == "text") {
            if (!params.contains("text") || !params.at("text").is_string()) throw std::runtime_error("input text requires a text string");
            const std::string text = params.at("text").get<std::string>();
            for (size_t i = 0; i < text.size();) {  // UTF-8 -> code points
                const unsigned char lead = static_cast<unsigned char>(text[i]);
                const size_t length = lead < 0x80 ? 1 : (lead >> 5) == 0x6 ? 2 : (lead >> 4) == 0xE ? 3 : (lead >> 3) == 0x1E ? 4 : 0;
                if (length == 0 || i + length > text.size()) throw std::runtime_error("input text is not valid UTF-8");
                char32_t cp = length == 1 ? lead : static_cast<char32_t>(lead & (0xFF >> (length + 1)));
                for (size_t k = 1; k < length; ++k) cp = (cp << 6) | (static_cast<unsigned char>(text[i + k]) & 0x3F);
                input->InjectChar(cp);
                ++queued;
                i += length;
            }
        } else if (kind == "key") {
            const auto id = magic_enum::enum_cast<Vixen::AppFlow::Generated::KeyId>(params.value("key", std::string{}));
            const int glfwKey = id ? Vixen::Editor::KeyIdToGlfw(*id) : -1;
            if (glfwKey < 0) throw std::runtime_error("input key must be a generated KeyId name (see appflow.list chords)");
            // A chord's modifiers arrive the way a keyboard sends them: their own key events (left Shift /
            // Control / Alt / Super) around the key, plus the mods bitmask on the key's event.
            int mods = 0;
            std::vector<int> modifierKeys;
            for (const auto& name : params.value("mods", std::vector<std::string>{})) {
                if (name == "Shift") { mods |= GLFW_MOD_SHIFT; modifierKeys.push_back(GLFW_KEY_LEFT_SHIFT); }
                else if (name == "Ctrl") { mods |= GLFW_MOD_CONTROL; modifierKeys.push_back(GLFW_KEY_LEFT_CONTROL); }
                else if (name == "Alt") { mods |= GLFW_MOD_ALT; modifierKeys.push_back(GLFW_KEY_LEFT_ALT); }
                else if (name == "Super") { mods |= GLFW_MOD_SUPER; modifierKeys.push_back(GLFW_KEY_LEFT_SUPER); }
                else throw std::runtime_error("input mods are Shift, Ctrl, Alt, Super");
            }
            const std::string action = params.value("action", std::string("tap"));
            if (action != "press" && action != "release" && action != "repeat" && action != "tap") {
                throw std::runtime_error("input key action is press, release, repeat or tap");
            }
            const auto modifiers = [&](int glfwAction) {
                for (const int modifierKey : modifierKeys) { input->InjectRawKey(modifierKey, glfwAction, mods); ++queued; }
            };
            // Held-key consumers (the chord poll) sample once per frame: a tap's press and release land in one
            // frame, which they can miss. Use press, a few frames, release for a chord; text controls get every event.
            if (action == "press" || action == "tap") { modifiers(GLFW_PRESS); input->InjectRawKey(glfwKey, GLFW_PRESS, mods); ++queued; }
            if (action == "repeat") { input->InjectRawKey(glfwKey, GLFW_REPEAT, mods); ++queued; }
            if (action == "release" || action == "tap") { input->InjectRawKey(glfwKey, GLFW_RELEASE, mods); ++queued; modifiers(GLFW_RELEASE); }
        } else if (kind == "pointer") {
            if (!params.contains("x") || !params.contains("y") || !params.at("x").is_number() || !params.at("y").is_number()) {
                throw std::runtime_error("input pointer requires numeric x and y (window pixels)");
            }
            input->InjectCursorPos(params.at("x").get<double>(), params.at("y").get<double>());
            ++queued;
            const std::string action = params.value("action", std::string("move"));
            const std::string buttonName = params.value("button", std::string("left"));
            const int button = buttonName == "left" ? GLFW_MOUSE_BUTTON_LEFT
                             : buttonName == "right" ? GLFW_MOUSE_BUTTON_RIGHT
                             : buttonName == "middle" ? GLFW_MOUSE_BUTTON_MIDDLE : -1;
            if (action != "move" && button < 0) throw std::runtime_error("input pointer button is left, right or middle");
            if (action == "press" || action == "click") { input->InjectMouseButton(button, GLFW_PRESS); ++queued; }
            if (action == "release" || action == "click") { input->InjectMouseButton(button, GLFW_RELEASE); ++queued; }
            if (action != "move" && action != "press" && action != "release" && action != "click") {
                throw std::runtime_error("input pointer action is move, press, release or click");
            }
        } else {
            throw std::runtime_error("input kind is text, key or pointer");
        }
        RecordAppFlowEvent("input", {{"kind", kind}, {"queued", queued}});
        return nlohmann::json{{"queued", queued}, {"kind", kind}, {"frame", channelPresentedFrame_}}.dump();
    }

    if (method == "appflow.reload") {
        // Forces the AppFlow artifact reload the mtime poll would do, now; same gates, same last-good rule.
        std::string error;
        const bool ok = ReloadAppFlowData(error);
        std::error_code ec;
        if (const auto mtime = std::filesystem::last_write_time(appFlowPath_, ec); !ec) {
            appFlowMtime_ = mtime;  // the forced attempt consumed this file version either way
            appFlowMtimeInitialized_ = true;
        }
        RecordAppFlowEvent("appflow.reloaded", {{"ok", ok}, {"forced", true}, {"file", appFlowPath_}, {"message", error}});
        nlohmann::json file{{"file", appFlowPath_}, {"ok", ok}};
        if (!ok) file["error"] = {{"line", 0}, {"column", 0}, {"message", error}};
        return nlohmann::json{{"ok", ok}, {"files", nlohmann::json::array({file})}, {"frame", channelPresentedFrame_ + 1}}.dump();
    }

    if (method == "ui.reload") {
        // R468: force the live document reload now. {panel?} names a declared panel (the dock id); with none,
        // every document reloads. The reply lists each file; the request id then works as an actionId for
        // await_frame / readback (the first presented frame that contains the reloaded document), or a
        // `readback` selection attached here is answered with that frame, like dispatch.
        const nlohmann::json reloadRequestId = request.value("id", nlohmann::json(nullptr));
        const std::string reloadKey = RequestKey(reloadRequestId);
        if (const auto deferred = channelDeferredDispatchResults_.find(reloadKey);
            deferred != channelDeferredDispatchResults_.end()) {
            const auto pixels = channelReadbackResults_.find(reloadKey);
            if (pixels == channelReadbackResults_.end()) return std::nullopt;
            const std::string deferredJson = deferred->second;
            const nlohmann::json image = nlohmann::json::parse(pixels->second);
            channelReadbackResults_.erase(pixels);
            channelDeferredDispatchResults_.erase(deferred);
            if (image.contains("error")) throw std::runtime_error(image.at("error").get<std::string>());
            nlohmann::json response = nlohmann::json::parse(deferredJson);
            response["readback"] = image;
            return response.dump();
        }
        auto* ui = GetUiRenderNode();
        if (!ui || !ui->GetUiContext()) throw std::runtime_error("UI context is unavailable in this session");
        Vixen::RenderGraph::IUiCompositionHost::MountHandle handle = 0;
        if (params.contains("panel")) {
            if (!params.at("panel").is_string()) throw std::runtime_error("panel must be a string");
            const std::string panel = params.at("panel").get<std::string>();
            handle = Panels().HandleOf(panel);
            if (handle == 0) throw std::runtime_error("unknown or unmounted panel: " + panel);
        }
        std::vector<Vixen::RenderGraph::UiReloadFileResult> results;
        const bool ok = ui->ReloadDocuments(handle, results);
        nlohmann::json files = nlohmann::json::array();
        for (const auto& file : results) files.push_back(UiReloadFileJson(file));
        const uint64_t requiredSerial = channelUpdateSerial_ + 1;
        channelActionFrames_.erase(reloadKey);
        channelActionPending_[reloadKey] = requiredSerial;
        const nlohmann::json response{{"ok", ok}, {"files", std::move(files)}, {"frame", channelPresentedFrame_ + 1}};
        if (params.contains("readback")) {
            const auto& visual = params.at("readback");
            if (!visual.is_object() || !visual.contains("selection") || !visual.at("selection").is_object()) {
                throw std::runtime_error("reload readback requires a selection object");
            }
            channelReadbacks_[reloadKey] = PendingReadback{
                visual.dump(), channelPresentedFrame_ + 1, requiredSerial,
                std::chrono::steady_clock::now(), false};
            channelDeferredDispatchResults_[reloadKey] = response.dump();
            return std::nullopt;
        }
        return response.dump();
    }

    if (method == "appflow.quit") {
        // Orderly shutdown through the same path a closed window takes (graph cleanup, system acknowledgements,
        // log and cache extraction), so a finished agent or test session does not end as a killed process.
        RecordAppFlowEvent("quit");
        auto* graph = GetRenderGraph();
        if (auto* bus = graph ? graph->GetMessageBus() : nullptr) {
            bus->Publish(std::make_unique<Vixen::EventBus::WindowCloseEvent>(0));
        } else {
            HandleShutdownRequest();
        }
        return nlohmann::json{{"quitting", true}, {"frame", channelPresentedFrame_}}.dump();
    }

    if (method == "appflow.pause") {
        channelPaused_ = true;
        channelStepBudget_ = 0;
        return nlohmann::json{{"paused", true}, {"frame", channelPresentedFrame_}}.dump();
    }
    if (method == "appflow.run") {
        channelPaused_ = false;
        channelStepBudget_ = 0;
        return nlohmann::json{{"paused", false}, {"frame", channelPresentedFrame_}}.dump();
    }
    if (method == "appflow.step") {
        const uint32_t count = params.value("ticks", uint32_t{1});
        if (count == 0 || count > 10000) throw std::runtime_error("ticks must be between 1 and 10000");
        channelPaused_ = true;
        channelStepBudget_ = count;
        return nlohmann::json{{"paused", true}, {"ticks", count},
                              {"targetFrame", channelPresentedFrame_ + count}}.dump();
    }
    if (method == "appflow.readback") {
        const std::string requestKey = RequestKey(request.value("id", nlohmann::json(nullptr)));
        if (const auto ready = channelReadbackResults_.find(requestKey);
            ready != channelReadbackResults_.end()) {
            const std::string response = ready->second;
            channelReadbackResults_.erase(ready);
            const nlohmann::json decoded = nlohmann::json::parse(response);
            if (decoded.contains("error")) throw std::runtime_error(decoded.at("error").get<std::string>());
            return response;
        }
        if (channelReadbacks_.contains(requestKey)) return std::nullopt;
        if (!params.contains("selection") || !params.at("selection").is_object()) {
            throw std::runtime_error("readback requires a typed selection object");
        }
        uint64_t targetFrame = channelPresentedFrame_ + 1;
        if (params.contains("actionId")) {
            const std::string actionKey = RequestKey(params.at("actionId"));
            const auto actionFrame = channelActionFrames_.find(actionKey);
            if (const auto reflecting = channelActionPending_.find(actionKey);
                reflecting != channelActionPending_.end()) {
                channelReadbacks_[requestKey] = PendingReadback{
                    params.dump(), 0, reflecting->second, std::chrono::steady_clock::now(), false};
                return std::nullopt;
            }
            if (actionFrame == channelActionFrames_.end()) throw std::runtime_error("unknown actionId for readback");
            targetFrame = actionFrame->second;
        } else if (params.contains("frame")) {
            if (!params.at("frame").is_number_integer()) throw std::runtime_error("frame must be an integer");
            targetFrame = params.at("frame").get<uint64_t>();
        }
        if (targetFrame < channelPresentedFrame_) {
            throw std::runtime_error("requested frame has already passed; attach readback to dispatch or request the next frame");
        }
        channelReadbacks_[requestKey] = PendingReadback{
            params.dump(), targetFrame, 0, std::chrono::steady_clock::now(), false};
        return std::nullopt;
    }

    if (method == "appflow.material_probe") {
        throw std::runtime_error(
            "generated MaterialId hit channel is unavailable at the editor procedural frame pin; "
            "material_probe cannot read HitRecord or another hand output");
    }

    throw std::runtime_error("unknown AppFlow method: " + method);
}
