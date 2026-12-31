#include <gtest/gtest.h>
#include "Recipe/RecipeBaker.h"

#include "ActionStack.h"
#include "EditorDocumentFraming.h"
#include "EditorDocumentModel.h"
#include "VoxelChannelFormat.h"
#include "Recipe/generated/RecipeContainer.g.h"
#include "Recipe/generated/RecipeSimd.g.hpp"
#include "Recipe/RecipeBounds.h"
#include "Recipe/SdfRecipeEval.h"
#include "Recipe/RecipeServices.h"

#include <chrono>
#include <algorithm>
#include <array>
#include <cctype>
#include <cstdlib>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <initializer_list>
#include <iostream>
#include <limits>
#include <map>
#include <sstream>
#include <string>
#include <vector>

#ifndef VXD_GOLDEN_PATH
#error "VXD_GOLDEN_PATH must be defined by CMake"
#endif
#ifndef VXD_ASTEROID_PATH
#error "VXD_ASTEROID_PATH must be defined by CMake"
#endif
#ifndef VXD_BOULDER_PATH
#error "VXD_BOULDER_PATH must be defined by CMake"
#endif
#ifndef VXD_TEST_TEMP_DIR
#error "VXD_TEST_TEMP_DIR must be defined by CMake"
#endif
#ifndef UNDERTOW_CONTENT_IDS_PATH
#error "UNDERTOW_CONTENT_IDS_PATH must be defined by CMake"
#endif
#ifndef UNDERTOW_CORE_MATERIALS_PATH
#error "UNDERTOW_CORE_MATERIALS_PATH must be defined by CMake"
#endif

namespace {

using Vixen::Editor::DocumentDiagnostic;
using Vixen::Editor::DocumentDiagnosticCode;
using Vixen::Editor::EditorDocumentModel;

std::vector<std::uint8_t> ReadFile(const std::string& path) {
    std::ifstream file(path, std::ios::binary | std::ios::ate);
    if (!file) return {};
    const std::streamsize size = file.tellg();
    if (size <= 0) return {};
    std::vector<std::uint8_t> bytes(static_cast<std::size_t>(size));
    file.seekg(0);
    if (!file.read(reinterpret_cast<char*>(bytes.data()), size)) return {};
    return bytes;
}

// The authoring contract stores MaterialRef as the 1-based handle in the frozen content-id
// table. Keep this parity fixture on the real provider artifacts: the VDC1 reference table is
// only a name table, so its ordinal is deliberately not a valid VRC1 material value.
std::vector<std::string> ReadCoreContentIds() {
    std::ifstream file(UNDERTOW_CONTENT_IDS_PATH, std::ios::binary);
    if (!file) return {};
    const std::string text((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
    const std::string marker = "\"ids\"";
    const std::size_t markerAt = text.find(marker);
    if (markerAt == std::string::npos) return {};
    const std::size_t begin = text.find('[', markerAt + marker.size());
    if (begin == std::string::npos) return {};

    std::vector<std::string> ids;
    for (std::size_t at = begin + 1u; at < text.size() && text[at] != ']';) {
        if (text[at] != '"') {
            ++at;
            continue;
        }
        const std::size_t end = text.find('"', at + 1u);
        if (end == std::string::npos) return {};
        ids.emplace_back(text.substr(at + 1u, end - at - 1u));
        at = end + 1u;
    }
    return ids;
}

const std::vector<std::string>& CoreMaterialReferences() {
    static const auto references = [] {
        std::vector<std::string> result;
        std::ifstream file(UNDERTOW_CORE_MATERIALS_PATH);
        if (!file) return result;
        std::string line;
        while (std::getline(file, line)) {
            const std::size_t idAt = line.find("id:");
            if (idAt == std::string::npos) continue;
            std::size_t begin = idAt + 3u;
            while (begin < line.size() && std::isspace(static_cast<unsigned char>(line[begin]))) ++begin;
            std::size_t end = begin;
            while (end < line.size() && (std::isalnum(static_cast<unsigned char>(line[end])) || line[end] == '_' || line[end] == '-')) ++end;
            if (end > begin) result.emplace_back("core:" + line.substr(begin, end - begin));
        }
        return result;
    }();
    return references;
}

bool IsCoreMaterialRow(const std::string& reference) {
    const auto& materials = CoreMaterialReferences();
    return std::find(materials.begin(), materials.end(), reference) != materials.end();
}

bool ResolveCoreMaterial(const std::string& reference, std::uint32_t& materialId) {
    if (!IsCoreMaterialRow(reference)) return false;
    const auto ids = ReadCoreContentIds();
    const auto found = std::find(ids.begin(), ids.end(), reference);
    if (found == ids.end()) return false;
    materialId = static_cast<std::uint32_t>(found - ids.begin()) + 1u;
    return true;
}

void DumpMaterialRefs(const std::string& name, const std::vector<std::uint8_t>& blob,
                      const char* side) {
    Yeroket::Sdf::Generated::RecipeContainerView view{};
    if (!Yeroket::Sdf::Generated::ReadRecipeContainer(blob.data(), blob.size(), view)) return;
    for (std::uint32_t i = 0u; i < view.header.instructionCount; ++i) {
        const auto& instruction = view.instructions[i];
        if (instruction.opCode != 117u) continue; // MaterialRef; catalogue: InstructionData/material/0/1.
        std::uint32_t raw = 0u;
        std::memcpy(&raw, &instruction.data[0], sizeof(raw));
        std::cout << "[bake-parity] case=" << name << " side=" << side
                  << " instruction=" << i << " opcode=" << static_cast<unsigned>(instruction.opCode)
                  << " data0.u32=0x" << std::hex << raw << std::dec
                  << " data0.float=" << std::setprecision(9) << instruction.data[0]
                  << " declared-source=InstructionData declared-type=material\n";
    }
}

bool SameBytes(const std::vector<Yeroket::Sdf::Generated::SdfInstruction>& a,
               const std::vector<Yeroket::Sdf::Generated::SdfInstruction>& b) {
    return a.size() == b.size() &&
           (a.empty() || std::memcmp(a.data(), b.data(), a.size() * sizeof(a.front())) == 0);
}

struct ScopedDocumentFile {
    std::string path;
    ~ScopedDocumentFile() {
        std::error_code ignored;
        std::filesystem::remove(path, ignored);
    }
};

ScopedDocumentFile MakeTempDocumentPath(const std::string& suffix) {
    static std::uint64_t sequence = 0;
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    const std::string path = std::string(VXD_TEST_TEMP_DIR) + "/vxd-test-" +
                             std::to_string(stamp) + "-" +
                             std::to_string(sequence++) + "-" + suffix + ".vxd";
    return {path};
}

bool WriteDocument(const Yeroket::Sdf::Generated::VoxelDocumentView& source,
                   uint32_t layerCount, uint32_t enabledMask, const std::string& path) {
    using namespace Yeroket::Sdf::Generated;
    if (source.header.layerCount == 0u) return false;

    std::vector<VoxelDocLayerHeader> headers(layerCount);
    std::vector<VoxelDocLayerWrite> layers(layerCount);
    for (uint32_t i = 0; i < layerCount; ++i) {
        headers[i] = *source.layers[0].header;
        headers[i].enabled = (i < 32u && ((enabledMask >> i) & 1u) != 0u) ? 1u : 0u;
        layers[i].header = headers[i];
        layers[i].instructions = source.layers[0].instructions;
    }

    size_t required = 0;
    WriteVoxelDocument(source.channels, source.header.channelCount,
                       source.parameters, source.header.parameterCount,
                       layers.data(), layerCount, nullptr, 0, required);
    std::vector<std::uint8_t> bytes(required);
    size_t written = 0;
    if (!WriteVoxelDocument(source.channels, source.header.channelCount,
                            source.parameters, source.header.parameterCount,
                            layers.data(), layerCount,
                            bytes.data(), bytes.size(), written)) {
        return false;
    }
    bytes.resize(written);

    std::ofstream file(path, std::ios::binary | std::ios::trunc);
    if (!file) return false;
    file.write(reinterpret_cast<const char*>(bytes.data()),
               static_cast<std::streamsize>(bytes.size()));
    return file.good();
}

TEST(EditorDocumentModelPreview, DirectEntryMatchesVrc1FlattenAndExportBytes) {
    const auto golden = ReadFile(VXD_GOLDEN_PATH);
    ASSERT_FALSE(golden.empty());

    EditorDocumentModel model;
    DocumentDiagnostic diagnostic;
    ASSERT_TRUE(model.Load(VXD_GOLDEN_PATH, diagnostic)) << diagnostic.message;
    const uint32_t allLayers = (1u << model.LayerCount()) - 1u;
    ASSERT_TRUE(model.SetEnabledMask(allLayers, diagnostic)) << diagnostic.message;

    std::vector<std::uint8_t> exported;
    ASSERT_TRUE(model.Flatten(exported, diagnostic)) << diagnostic.message;

    std::vector<std::uint8_t> allEnabledOverride(model.LayerCount(), 1u);
    std::vector<std::uint8_t> canonical;
    std::string error;
    ASSERT_TRUE(Vixen::SVO::FlattenVoxelDocument(
        model.View(), &allEnabledOverride, canonical, error)) << error;
    ASSERT_EQ(exported.size(), canonical.size());
    Yeroket::Sdf::Generated::RecipeContainerView oldView{};
    ASSERT_TRUE(Yeroket::Sdf::Generated::ReadRecipeContainer(
        canonical.data(), canonical.size(), oldView));

    // The preview keeps parameter reads live; an exported recipe has no parameters, so it holds their values.
    Vixen::SVO::RecipeRegistry::RecipeEntry previewEntry;
    ASSERT_TRUE(model.FlattenToRecipeEntry(previewEntry, diagnostic)) << diagnostic.message;
    ASSERT_EQ(previewEntry.bytecode.size(), oldView.header.instructionCount);
    EXPECT_EQ(std::memcmp(previewEntry.bytecode.data(), oldView.instructions,
                          previewEntry.bytecode.size() * sizeof(previewEntry.bytecode[0])), 0);
    std::uint32_t resolvedReads = 0u;
    for (std::uint32_t i = 0u; i < oldView.header.instructionCount; ++i) {
        auto instruction = oldView.instructions[i];
        if (instruction.opCode == static_cast<std::uint8_t>(Vixen::SVO::Recipe::SdfOpCode::ReadParam)) {
            const float value = model.EffectiveParameterValues()[static_cast<std::size_t>(instruction.data[0])];
            instruction = {};
            instruction.opCode = static_cast<std::uint8_t>(Vixen::SVO::Recipe::SdfOpCode::PushParam);
            instruction.data[0] = value;
            ++resolvedReads;
        }
        std::memcpy(canonical.data() + sizeof(oldView.header) + i * sizeof(instruction), &instruction, sizeof(instruction));
    }
    EXPECT_GT(resolvedReads, 0u);
    EXPECT_EQ(exported, canonical);

    EXPECT_EQ(previewEntry.bakeResolution, oldView.header.bakeResolution);
    EXPECT_FLOAT_EQ(previewEntry.bandVoxels, oldView.header.bandVoxels);
    EXPECT_EQ(previewEntry.brickDepth, oldView.header.brickDepth);
}

TEST(EditorDocumentModelBake, ExportExternalVxdWhenRequested) {
    const char* input = std::getenv("EDMAT11_PARITY_VXD");
    const char* output = std::getenv("EDMAT11_PARITY_VRC1");
    if (input == nullptr || output == nullptr || *input == '\0' || *output == '\0') {
        GTEST_SKIP() << "set EDMAT11_PARITY_VXD and EDMAT11_PARITY_VRC1 for the external bake-parity witness";
    }

    EditorDocumentModel model;
    DocumentDiagnostic diagnostic;
    ASSERT_TRUE(model.Load(input, diagnostic)) << diagnostic.message;
    std::vector<std::uint8_t> flattened;
    ASSERT_TRUE(model.Flatten(flattened, diagnostic)) << diagnostic.message;
    std::ofstream file(output, std::ios::binary | std::ios::trunc);
    ASSERT_TRUE(file.good()) << output;
    file.write(reinterpret_cast<const char*>(flattened.data()),
               static_cast<std::streamsize>(flattened.size()));
    ASSERT_TRUE(file.good()) << output;
}

TEST(EditorDocumentModelBake, ExportParityFixtureWhenRequested) {
    const char* input = std::getenv("EDMAT12_PARITY_INPUT");
    const char* output = std::getenv("EDMAT12_PARITY_OUTPUT");
    const char* mode = std::getenv("EDMAT12_PARITY_MODE");
    if (input == nullptr || output == nullptr || mode == nullptr || *input == '\0' ||
        *output == '\0' || *mode == '\0') {
        GTEST_SKIP() << "set EDMAT12_PARITY_INPUT, EDMAT12_PARITY_OUTPUT, and "
                        "EDMAT12_PARITY_MODE for the editor-save parity fixture";
    }

    EditorDocumentModel model;
    DocumentDiagnostic diagnostic;
    ASSERT_TRUE(model.Load(input, diagnostic)) << diagnostic.message;

    for (uint32_t layer = 0u; layer < model.LayerCount(); ++layer) {
        ASSERT_TRUE(model.ClearLayerMaterial(model.LayerId(layer), diagnostic))
            << diagnostic.message;
    }
    if (std::string(mode) == "two-material") {
        ASSERT_TRUE(model.SetDocumentDefaultMaterial({}, diagnostic)) << diagnostic.message;
        ASSERT_TRUE(model.SetLayerMaterial(
            model.LayerId(0u), "core:hull_metal_major", diagnostic))
            << diagnostic.message;
        ASSERT_TRUE(model.SetLayerMaterial(
            model.LayerId(1u), "core:emissive_trim", diagnostic))
            << diagnostic.message;
    } else if (std::string(mode) == "cut-with-own-material") {
        ASSERT_GE(model.LayerCount(), 3u);
        ASSERT_TRUE(model.SetDocumentDefaultMaterial({}, diagnostic)) << diagnostic.message;
        ASSERT_TRUE(model.SetLayerMaterial(
            model.LayerId(0u), "core:hull_metal_major", diagnostic))
            << diagnostic.message;
        ASSERT_TRUE(model.SetLayerMaterial(
            model.LayerId(1u), "core:emissive_trim", diagnostic))
            << diagnostic.message;
        ASSERT_TRUE(model.SetLayerMaterial(
            model.LayerId(2u), "core:hull_metal_minor", diagnostic))
            << diagnostic.message;
        ASSERT_TRUE(model.SetLayerEnabled(2u, true, diagnostic)) << diagnostic.message;
    } else if (std::string(mode) == "bulge-input") {
        ASSERT_GE(model.ParameterCount(), 1u);
        ASSERT_TRUE(model.SetDocumentDefaultMaterial({}, diagnostic)) << diagnostic.message;
        ASSERT_TRUE(model.SetLayerMaterial(
            model.LayerId(0u), "core:hull_metal_major", diagnostic))
            << diagnostic.message;
        ASSERT_TRUE(model.SetLayerMaterial(
            model.LayerId(1u), "core:emissive_trim", diagnostic))
            << diagnostic.message;
        ASSERT_TRUE(model.SetParameterValue(0u, 0.85f, diagnostic)) << diagnostic.message;
    } else if (std::string(mode) == "default-only") {
        ASSERT_TRUE(model.SetDocumentDefaultMaterial("core:emissive_trim", diagnostic))
            << diagnostic.message;
    } else if (std::string(mode) == "neutral") {
        ASSERT_TRUE(model.SetDocumentDefaultMaterial({}, diagnostic)) << diagnostic.message;
    } else {
        FAIL() << "unknown EDMAT12_PARITY_MODE: " << mode;
    }

    ASSERT_TRUE(model.Save(output, diagnostic)) << diagnostic.message;
    std::cout << "[bake-parity] saved mode=" << mode << " path=" << output << "\n";
}

// The sample has no version 5 feature, and a layer's material does not add one.
TEST(EditorDocumentModelBake, AnOlderDocumentIsFlattenedWithItsMaterials) {
    EditorDocumentModel model;
    DocumentDiagnostic diagnostic;
    ASSERT_TRUE(model.Load(VXD_GOLDEN_PATH, diagnostic)) << diagnostic.message;
    ASSERT_TRUE(model.SetLayerMaterial(model.LayerId(0u), "core:hull_metal_major", diagnostic)) << diagnostic.message;
    ASSERT_LT(model.FormatVersion(), 5u);
    std::vector<std::uint8_t> flattened;
    ASSERT_TRUE(model.Flatten(flattened, [](const std::string&, uint32_t& id) { id = 7u; return true; }, diagnostic))
        << diagnostic.message;
    Yeroket::Sdf::Generated::RecipeContainerView view{};
    ASSERT_TRUE(Yeroket::Sdf::Generated::ReadRecipeContainer(flattened.data(), flattened.size(), view));
    std::vector<float> materials;
    for (std::uint32_t i = 0u; i < view.header.instructionCount; ++i)
        if (view.instructions[i].opCode == static_cast<std::uint8_t>(Vixen::SVO::Recipe::SdfOpCode::MaterialRef))
            materials.push_back(view.instructions[i].data[0]);
    EXPECT_EQ(materials, std::vector<float>{7.0f});
}

// The pack build refuses these reads too: an exported recipe has no parameters, and only a single value can take their place.
TEST(EditorDocumentModelBake, ATypedParameterReadIsNotExported) {
    using Vixen::SVO::Recipe::SdfOpCode;
    for (const SdfOpCode read : {SdfOpCode::ReadParamU32, SdfOpCode::ReadParamQ16}) {
        EditorDocumentModel model;
        DocumentDiagnostic diagnostic;
        ASSERT_TRUE(model.Load(VXD_GOLDEN_PATH, diagnostic)) << diagnostic.message;
        std::vector<Yeroket::Sdf::Generated::SdfInstruction> program(3u);
        program[0].opCode = static_cast<std::uint8_t>(SdfOpCode::Sphere);
        program[0].data[3] = 4.0f;
        program[1].opCode = static_cast<std::uint8_t>(read);
        program[2].opCode = static_cast<std::uint8_t>(SdfOpCode::MathSub);
        ASSERT_TRUE(model.SetLayerProgram(0u, program, diagnostic)) << diagnostic.message;
        std::vector<std::uint8_t> flattened;
        EXPECT_FALSE(model.Flatten(flattened, diagnostic));
        EXPECT_NE(diagnostic.message.find("parameter"), std::string::npos) << diagnostic.message;
    }
}

TEST(EditorDocumentModelBake, FlattenVrc1MatchesAuthorBakeOutputs) {
    const char* manifestPath = std::getenv("EDMAT12_PARITY_MANIFEST");
    if (manifestPath == nullptr || *manifestPath == '\0') {
        GTEST_SKIP() << "set EDMAT12_PARITY_MANIFEST for the three-case bake parity witness";
    }

    std::ifstream manifest(manifestPath);
    ASSERT_TRUE(manifest.good()) << manifestPath;
    std::string line;
    std::size_t caseCount = 0u;
    while (std::getline(manifest, line)) {
        if (line.empty() || line[0] == '#') continue;
        std::istringstream fields(line);
        std::string name;
        std::string vxdPath;
        std::string authorPackPath;
        ASSERT_TRUE(std::getline(fields, name, '\t')) << line;
        ASSERT_TRUE(std::getline(fields, vxdPath, '\t')) << line;
        ASSERT_TRUE(std::getline(fields, authorPackPath, '\t')) << line;
        ASSERT_FALSE(name.empty()) << line;
        ASSERT_FALSE(vxdPath.empty()) << line;
        ASSERT_FALSE(authorPackPath.empty()) << line;

        EditorDocumentModel model;
        DocumentDiagnostic diagnostic;
        ASSERT_TRUE(model.Load(vxdPath, diagnostic)) << name << ": " << diagnostic.message;
        std::vector<std::uint8_t> editorVrc1;
        const auto materialResolver = [](const std::string& id, uint32_t& materialId) {
            return ResolveCoreMaterial(id, materialId);
        };
        ASSERT_TRUE(model.Flatten(editorVrc1, materialResolver, diagnostic))
            << name << ": " << diagnostic.message;

        const auto authorPack = ReadFile(authorPackPath);
        ASSERT_FALSE(authorPack.empty()) << name << ": " << authorPackPath;
        std::vector<std::uint8_t> authorVrc1;
        std::size_t authorOffset = std::string::npos;
        for (std::size_t offset = 0u;
             offset + sizeof(Yeroket::Sdf::Generated::RecipeContainerHeader) <= authorPack.size();
             ++offset) {
            Yeroket::Sdf::Generated::RecipeContainerHeader header{};
            std::memcpy(&header, authorPack.data() + offset, sizeof(header));
            if (header.magic != Yeroket::Sdf::Generated::kRecipeContainerMagic ||
                (header.formatVersion != 1u && header.formatVersion != 2u)) {
                continue;
            }
            const std::size_t containerSize =
                sizeof(header) + static_cast<std::size_t>(header.instructionCount) *
                                     sizeof(Yeroket::Sdf::Generated::SdfInstruction);
            if (containerSize > authorPack.size() - offset) continue;
            Yeroket::Sdf::Generated::RecipeContainerView view{};
            if (!Yeroket::Sdf::Generated::ReadRecipeContainer(
                    authorPack.data() + offset, containerSize, view)) {
                continue;
            }
            if (containerSize != editorVrc1.size()) continue;
            authorVrc1.assign(authorPack.begin() + static_cast<std::ptrdiff_t>(offset),
                              authorPack.begin() + static_cast<std::ptrdiff_t>(offset + containerSize));
            authorOffset = offset;
            break;
        }
        ASSERT_NE(authorOffset, std::string::npos)
            << name << ": no VRC1 container of editor size " << editorVrc1.size()
            << " found in " << authorPackPath;

        DumpMaterialRefs(name, editorVrc1, "editor");
        DumpMaterialRefs(name, authorVrc1, "author");

        std::size_t firstDifference = 0u;
        const std::size_t commonSize = std::min(editorVrc1.size(), authorVrc1.size());
        while (firstDifference < commonSize &&
               editorVrc1[firstDifference] == authorVrc1[firstDifference]) {
            ++firstDifference;
        }
        if (firstDifference == commonSize && editorVrc1.size() == authorVrc1.size()) {
            std::cout << "[bake-parity] case=" << name << " equal bytes=" << editorVrc1.size()
                      << " author-offset=" << authorOffset << "\n";
        } else {
            const auto byteAt = [](const std::vector<std::uint8_t>& bytes, std::size_t offset) {
                return offset < bytes.size() ? static_cast<unsigned>(bytes[offset]) : 256u;
            };
            std::cout << "[bake-parity] case=" << name << " first-difference="
                      << firstDifference << " editor=" << byteAt(editorVrc1, firstDifference)
                      << " author=" << byteAt(authorVrc1, firstDifference)
                      << " editor-size=" << editorVrc1.size()
                      << " author-size=" << authorVrc1.size() << "\n";
            ADD_FAILURE() << name << ": editor Flatten VRC1 differs from author bake at offset "
                          << firstDifference;
        }
        ++caseCount;
    }
    EXPECT_EQ(caseCount, 5u);
}

TEST(EditorDocumentModelPreview, DirectEntryMatchesVrc1ForLayerOverride) {
    EditorDocumentModel model;
    DocumentDiagnostic diagnostic;
    ASSERT_TRUE(model.Load(VXD_GOLDEN_PATH, diagnostic)) << diagnostic.message;

    constexpr std::uint32_t kBaseAndCut = (1u << 0) | (1u << 2);
    ASSERT_TRUE(model.SetEnabledMask(kBaseAndCut, diagnostic)) << diagnostic.message;
    std::vector<std::uint8_t> exported;
    ASSERT_TRUE(model.Flatten(exported, diagnostic)) << diagnostic.message;
    Yeroket::Sdf::Generated::RecipeContainerView oldView{};
    ASSERT_TRUE(Yeroket::Sdf::Generated::ReadRecipeContainer(
        exported.data(), exported.size(), oldView));

    Vixen::SVO::RecipeRegistry::RecipeEntry previewEntry;
    ASSERT_TRUE(model.FlattenToRecipeEntry(previewEntry, diagnostic)) << diagnostic.message;
    ASSERT_EQ(previewEntry.bytecode.size(), oldView.header.instructionCount);
    EXPECT_EQ(std::memcmp(previewEntry.bytecode.data(), oldView.instructions,
                          previewEntry.bytecode.size() * sizeof(previewEntry.bytecode[0])), 0);
}

TEST(EditorDocumentModelAdmission, Accepts31And32LayersRejects33And256WithTypedDiagnostic) {
    EditorDocumentModel source;
    DocumentDiagnostic diagnostic;
    ASSERT_TRUE(source.Load(VXD_GOLDEN_PATH, diagnostic)) << diagnostic.message;

    for (const uint32_t layerCount : {31u, 32u}) {
        auto path = MakeTempDocumentPath("boundary-" + std::to_string(layerCount));
        ASSERT_TRUE(WriteDocument(source.View(), layerCount, 0xFFFFFFFFu, path.path));

        EditorDocumentModel model;
        ASSERT_TRUE(model.Load(path.path, diagnostic)) << diagnostic.message;
        EXPECT_EQ(model.LayerCount(), layerCount);
        EXPECT_EQ(model.EnabledMask(), 0xFFFFFFFFu >> (32u - layerCount));
        if (layerCount == 32u) {
            EXPECT_TRUE(model.SetLayerEnabled(31u, false, diagnostic)) << diagnostic.message;
            EXPECT_EQ(model.EnabledMask(), 0x7FFFFFFFu);
        }
    }

    for (const uint32_t layerCount : {33u, 256u}) {
        auto path = MakeTempDocumentPath("boundary-" + std::to_string(layerCount));
        ASSERT_TRUE(WriteDocument(source.View(), layerCount, 0xFFFFFFFFu, path.path));

        EditorDocumentModel model;
        EXPECT_FALSE(model.Load(path.path, diagnostic));
        EXPECT_EQ(diagnostic.code, DocumentDiagnosticCode::TooManyLayers);
        EXPECT_NE(diagnostic.message.find(std::to_string(layerCount)), std::string::npos);
    }
}

TEST(EditorDocumentModelReload, InvalidReloadPreservesAcceptedRevisionThenValidReloadCommits) {
    EditorDocumentModel model;
    DocumentDiagnostic diagnostic;
    ASSERT_TRUE(model.Load(VXD_GOLDEN_PATH, diagnostic)) << diagnostic.message;
    ASSERT_TRUE(model.SetLayerEnabled(2u, false, diagnostic)) << diagnostic.message;

    const std::string acceptedPath = model.SourcePath();
    const uint32_t acceptedMask = model.EnabledMask();
    std::vector<std::uint8_t> acceptedFlatten;
    ASSERT_TRUE(model.Flatten(acceptedFlatten, diagnostic)) << diagnostic.message;

    auto invalidPath = MakeTempDocumentPath("malformed");
    const auto goldenBytes = ReadFile(VXD_GOLDEN_PATH);
    ASSERT_GT(goldenBytes.size(), 8u);
    {
        std::ofstream file(invalidPath.path, std::ios::binary | std::ios::trunc);
        ASSERT_TRUE(file.good());
        file.write(reinterpret_cast<const char*>(goldenBytes.data()), 8);
        ASSERT_TRUE(file.good());
    }

    EXPECT_FALSE(model.Load(invalidPath.path, diagnostic));
    EXPECT_EQ(diagnostic.code, DocumentDiagnosticCode::MalformedDocument);
    EXPECT_EQ(model.SourcePath(), acceptedPath);
    EXPECT_EQ(model.EnabledMask(), acceptedMask);
    std::vector<std::uint8_t> afterFailedReload;
    ASSERT_TRUE(model.Flatten(afterFailedReload, diagnostic)) << diagnostic.message;
    EXPECT_EQ(afterFailedReload, acceptedFlatten);

    auto validPath = MakeTempDocumentPath("valid-reload");
    const uint32_t replacementMask = acceptedMask ^ 1u;
    ASSERT_TRUE(WriteDocument(model.View(), model.LayerCount(), replacementMask, validPath.path));
    ASSERT_TRUE(model.Load(validPath.path, diagnostic)) << diagnostic.message;
    EXPECT_EQ(model.SourcePath(), validPath.path);
    EXPECT_EQ(model.EnabledMask(), replacementMask);
}

TEST(EditorDocumentModelOperations, ToggleUndoSaveAndReopenUseTheAcceptedDocumentState) {
    EditorDocumentModel model;
    DocumentDiagnostic diagnostic;
    ASSERT_TRUE(model.Load(VXD_GOLDEN_PATH, diagnostic)) << diagnostic.message;

    const uint32_t layerIndex = 2u;
    const uint32_t originalMask = model.EnabledMask();
    const bool wasEnabled = ((originalMask >> layerIndex) & 1u) != 0u;
    Vixen::AppFlow::ActionStack stack;
    stack.LoadActions(Vixen::AppFlow::Generated::kActionDecls,
                      sizeof(Vixen::AppFlow::Generated::kActionDecls) /
                          sizeof(Vixen::AppFlow::Generated::kActionDecls[0]));

    bool operationSucceeded = true;
    std::string operationError;
    const auto dispatch = stack.Dispatch(
        Vixen::AppFlow::Generated::FlowActionId::ToggleLayer,
        [&](bool forward) {
            DocumentDiagnostic operationDiagnostic;
            operationSucceeded = model.SetLayerEnabled(
                layerIndex, forward ? !wasEnabled : wasEnabled, operationDiagnostic);
            operationError = operationDiagnostic.message;
        });
    ASSERT_EQ(dispatch, Vixen::AppFlow::DispatchResult::Ok);
    ASSERT_TRUE(operationSucceeded) << operationError;
    EXPECT_NE(model.EnabledMask(), originalMask);

    EXPECT_EQ(stack.Undo(), Vixen::AppFlow::DispatchResult::Ok);
    ASSERT_TRUE(operationSucceeded) << operationError;
    EXPECT_EQ(model.EnabledMask(), originalMask);

    auto savedPath = MakeTempDocumentPath("undo-save-reopen");
    ASSERT_TRUE(model.Save(savedPath.path, diagnostic)) << diagnostic.message;
    EditorDocumentModel reopened;
    ASSERT_TRUE(reopened.Load(savedPath.path, diagnostic)) << diagnostic.message;
    EXPECT_EQ(reopened.EnabledMask(), originalMask);

    std::vector<std::uint8_t> acceptedCanonical;
    std::vector<std::uint8_t> reopenedCanonical;
    ASSERT_TRUE(model.Flatten(acceptedCanonical, diagnostic)) << diagnostic.message;
    ASSERT_TRUE(reopened.Flatten(reopenedCanonical, diagnostic)) << diagnostic.message;
    EXPECT_EQ(reopenedCanonical, acceptedCanonical);
    EXPECT_EQ(ReadFile(savedPath.path), ReadFile(VXD_GOLDEN_PATH));
}

// Compiles the golden document "for editing": its bytes, a source hash, and one comment on the document,
// on every input, on every layer and on every instruction, each naming its element.
ScopedDocumentFile CommentedGolden() {
    using namespace Yeroket::Sdf::Generated;
    std::vector<std::uint8_t> bytes = ReadFile(VXD_GOLDEN_PATH);
    VoxelDocumentView view{};
    EXPECT_TRUE(ReadVoxelDocument(bytes.data(), bytes.size(), view));
    std::vector<std::string> texts;
    std::vector<VoxelDocComment> comments;
    const auto add = [&](VoxelDocElement element, uint32_t index, uint32_t instruction, std::string text) {
        texts.push_back(std::move(text));
        comments.push_back({element, VoxelDocCommentPlace::Above, index, instruction, nullptr, 0u, nullptr, 0u});
    };
    add(VoxelDocElement::Document, 0u, 0u, " document");
    for (uint32_t p = 0; p < view.header.parameterCount; ++p)
        add(VoxelDocElement::Parameter, p, 0u, " input " + std::to_string(p));
    for (uint32_t l = 0; l < view.header.layerCount; ++l) {
        add(VoxelDocElement::Layer, l, 0u, " layer " + std::to_string(l));
        for (uint32_t i = 0; i < view.layers[l].header->instructionCount; ++i)
            add(VoxelDocElement::Instruction, l, i, " op " + std::to_string(l) + "." + std::to_string(i));
    }
    for (size_t i = 0; i < comments.size(); ++i) {
        comments[i].text = texts[i].data();
        comments[i].textBytes = static_cast<uint32_t>(texts[i].size());
    }
    std::array<uint8_t, 32> hash{};
    hash[31] = 7u;
    size_t required = 0;
    WriteVoxelDocEditSection(view, hash.data(), comments.data(), static_cast<uint32_t>(comments.size()), nullptr, 0, required);
    const size_t document = bytes.size();
    bytes.resize(document + required);
    EXPECT_TRUE(ReadVoxelDocument(bytes.data(), document, view));   // the resize moved the bytes
    EXPECT_TRUE(WriteVoxelDocEditSection(view, hash.data(), comments.data(), static_cast<uint32_t>(comments.size()),
                                         bytes.data() + document, required, required));
    auto file = MakeTempDocumentPath("commented");
    std::ofstream(file.path, std::ios::binary)
        .write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    return file;
}

std::vector<std::string> InstructionComments(const EditorDocumentModel& model, uint32_t index) {
    Vixen::Editor::EditableDocumentLayer layer;
    DocumentDiagnostic diagnostic;
    EXPECT_TRUE(model.GetLayer(index, layer, diagnostic)) << diagnostic.message;
    std::vector<std::string> texts;
    for (size_t i = 0; i < layer.program.size(); ++i)
        texts.push_back(layer.instructionComments.empty() || layer.instructionComments[i].empty()
                            ? "" : layer.instructionComments[i].front().text);
    return texts;
}

// A soloed layer that goes takes its solo with it: its row, with the button that turns solo off, is gone as well.
TEST(EditorDocumentModelSolo, ADeletedLayerIsNotSoloedAnyMore) {
    DocumentDiagnostic diagnostic;
    for (const bool copied : {false, true}) {
        SCOPED_TRACE(copied ? "undo of a duplicate" : "delete");
        EditorDocumentModel model;
        ASSERT_TRUE(model.Load(VXD_GOLDEN_PATH, diagnostic)) << diagnostic.message;
        uint32_t gone = 0u;
        if (copied) {
            Vixen::Editor::LayerSnapshot copy;
            ASSERT_TRUE(model.MakeDuplicate(0u, copy, diagnostic)) << diagnostic.message;
            ASSERT_TRUE(model.InsertLayer(copy, diagnostic)) << diagnostic.message;
            gone = copy.index;
        }
        ASSERT_TRUE(model.SetSoloLayer(model.LayerId(gone), diagnostic)) << diagnostic.message;
        ASSERT_TRUE(model.DeleteLayer(gone, nullptr, diagnostic)) << diagnostic.message;
        std::vector<uint8_t> exported;
        EXPECT_TRUE(model.Flatten(exported, diagnostic)) << diagnostic.message;
        EXPECT_FALSE(model.SoloLayerId().has_value());
    }
}

// Deleting another layer leaves the solo alone.
TEST(EditorDocumentModelSolo, ASoloedLayerStaysSoloedWhenAnotherOneGoes) {
    EditorDocumentModel model;
    DocumentDiagnostic diagnostic;
    ASSERT_TRUE(model.Load(VXD_GOLDEN_PATH, diagnostic)) << diagnostic.message;
    const uint32_t soloed = model.LayerId(0u);
    ASSERT_TRUE(model.SetSoloLayer(soloed, diagnostic)) << diagnostic.message;
    ASSERT_TRUE(model.DeleteLayer(1u, nullptr, diagnostic)) << diagnostic.message;
    EXPECT_EQ(model.SoloLayerId(), soloed);
}

TEST(EditorDocumentModelUnsaved, OnlyAChangeThatIsStillThereCounts) {
    EditorDocumentModel model;
    DocumentDiagnostic diagnostic;
    ASSERT_TRUE(model.Load(CommentedGolden().path, diagnostic)) << diagnostic.message;
    EXPECT_FALSE(model.HasUnsavedChanges());
    const std::string name = model.LayerName(0u);
    ASSERT_TRUE(model.SetLayerName(0u, "renamed", diagnostic)) << diagnostic.message;
    EXPECT_TRUE(model.HasUnsavedChanges());
    ASSERT_TRUE(model.SetLayerName(0u, name, diagnostic)) << diagnostic.message;
    EXPECT_FALSE(model.HasUnsavedChanges());

    ASSERT_TRUE(model.SetLayerName(0u, "renamed", diagnostic)) << diagnostic.message;
    model.MarkSaved();
    EXPECT_FALSE(model.HasUnsavedChanges());
    model.MarkUnsaved();
    EXPECT_TRUE(model.HasUnsavedChanges());
}

TEST(EditorDocumentModelComments, CommentsFollowTheirElementThroughEditsUndoAndSave) {
    using Strings = std::vector<std::string>;
    const auto source = CommentedGolden();
    EditorDocumentModel model;
    DocumentDiagnostic diagnostic;
    ASSERT_TRUE(model.Load(source.path, diagnostic)) << diagnostic.message;
    auto saved = MakeTempDocumentPath("commented-saved");
    ASSERT_TRUE(model.Save(saved.path, diagnostic)) << diagnostic.message;
    EXPECT_EQ(ReadFile(saved.path), ReadFile(source.path));

    Vixen::Editor::EditableDocumentLayer before;
    ASSERT_TRUE(model.GetLayer(0u, before, diagnostic)) << diagnostic.message;
    const Strings original = InstructionComments(model, 0u);
    ASSERT_EQ(before.comments.size(), 1u);
    EXPECT_EQ(before.comments.front().text, " layer 0");
    const uint32_t count = static_cast<uint32_t>(original.size());

    // Insert: the new node has no comment, the others keep theirs.
    ASSERT_TRUE(model.InsertNodeAfter(0u, count - 1u, "Round", diagnostic)) << diagnostic.message;
    Strings inserted = original;
    inserted.push_back("");
    EXPECT_EQ(InstructionComments(model, 0u), inserted);
    ASSERT_TRUE(model.RemoveNode(0u, count, diagnostic)) << diagnostic.message;
    EXPECT_EQ(InstructionComments(model, 0u), original);

    // Wrap: comments move with the nodes between the new pair.
    ASSERT_TRUE(model.WrapNodes(0u, 0u, count - 1u, "Transform", diagnostic)) << diagnostic.message;
    Strings wrapped = original;
    wrapped.insert(wrapped.begin(), "");
    wrapped.push_back("");
    EXPECT_EQ(InstructionComments(model, 0u), wrapped);

    // Undo puts the program and its comments back, also when the edit dropped a commented node.
    ASSERT_TRUE(model.SetLayerProgram(0u, {}, diagnostic)) << diagnostic.message;
    EXPECT_TRUE(InstructionComments(model, 0u).empty());
    ASSERT_TRUE(model.RestoreLayerProgram(0u, before, diagnostic)) << diagnostic.message;
    EXPECT_EQ(InstructionComments(model, 0u), original);

    // Delete and undo, then move: a layer takes its comments along.
    Vixen::Editor::EditableDocumentLayer removed;
    ASSERT_TRUE(model.DeleteLayer(0u, &removed, diagnostic)) << diagnostic.message;
    EXPECT_EQ(InstructionComments(model, 0u).front(), " op 1.0");
    ASSERT_TRUE(model.InsertLayer(0u, removed, diagnostic)) << diagnostic.message;
    ASSERT_TRUE(model.MoveLayer(0u, 1u, diagnostic)) << diagnostic.message;
    EXPECT_EQ(InstructionComments(model, 1u), original);
    ASSERT_TRUE(model.MoveLayer(1u, 0u, diagnostic)) << diagnostic.message;

    // A layer toggle writes the document anew; the comments and the source hash stay.
    ASSERT_TRUE(model.SetLayerEnabled(0u, !before.enabled, diagnostic)) << diagnostic.message;
    ASSERT_TRUE(model.SetLayerEnabled(0u, before.enabled, diagnostic)) << diagnostic.message;
    ASSERT_TRUE(model.Save(saved.path, diagnostic)) << diagnostic.message;
    EXPECT_EQ(ReadFile(saved.path), ReadFile(source.path));
}

// A comment is one line in the recipe text, so one with a line break has no place in the document.
TEST(EditorDocumentModelComments, ACommentThatCannotBeWrittenRefusesTheEdit) {
    const auto source = CommentedGolden();
    EditorDocumentModel model;
    DocumentDiagnostic diagnostic;
    ASSERT_TRUE(model.Load(source.path, diagnostic)) << diagnostic.message;
    Vixen::Editor::EditableDocumentLayer layer;
    ASSERT_TRUE(model.DeleteLayer(0u, &layer, diagnostic)) << diagnostic.message;
    ASSERT_FALSE(layer.comments.empty());
    layer.comments.front().text = "one line\nand another";
    const uint32_t layerCount = model.LayerCount();
    const uint64_t revision = model.Revision();
    std::vector<std::uint8_t> before, after;
    ASSERT_TRUE(model.Serialize(before, diagnostic)) << diagnostic.message;

    EXPECT_FALSE(model.InsertLayer(0u, layer, diagnostic));
    EXPECT_EQ(diagnostic.code, DocumentDiagnosticCode::WriteError);
    EXPECT_EQ(diagnostic.message, "a comment does not fit the edited document");
    EXPECT_EQ(model.LayerCount(), layerCount);
    EXPECT_EQ(model.Revision(), revision);
    ASSERT_TRUE(model.Serialize(after, diagnostic)) << diagnostic.message;
    EXPECT_EQ(after, before);

    layer.comments.front().text = "one line";
    EXPECT_TRUE(model.InsertLayer(0u, layer, diagnostic)) << diagnostic.message;
}

// The golden document has one input, bulgeRadius, which its layer `bulge` reads.
TEST(EditorDocumentModelParameters, AnInputCanBeAddedChangedAndTakenOut) {
    using Vixen::Editor::DocumentParameter;
    const auto source = CommentedGolden();
    EditorDocumentModel model;
    DocumentDiagnostic diagnostic;
    ASSERT_TRUE(model.Load(source.path, diagnostic)) << diagnostic.message;

    DocumentParameter radius;
    ASSERT_TRUE(model.MakeParameter("tank_radius", radius, diagnostic)) << diagnostic.message;
    ASSERT_TRUE(model.InsertParameter(0u, radius, diagnostic)) << diagnostic.message;
    ASSERT_EQ(model.ParameterCount(), 2u);
    EXPECT_EQ(model.ParameterName(0u), "tank_radius");
    EXPECT_EQ(model.ParameterSlot(0u), 1u) << "slot 0 is bulgeRadius's";
    DocumentParameter bulge;
    ASSERT_TRUE(model.GetParameter(1u, bulge, diagnostic)) << diagnostic.message;
    ASSERT_EQ(bulge.comments.size(), 1u) << "a comment stays with its input";
    EXPECT_EQ(bulge.comments.front().text, " input 0");

    ASSERT_TRUE(model.GetParameter(0u, radius, diagnostic)) << diagnostic.message;
    radius.header.minValue = 0.5f;
    radius.header.maxValue = 6.0f;
    ASSERT_TRUE(model.SetParameter(0u, radius, diagnostic)) << diagnostic.message;
    EXPECT_FLOAT_EQ(model.ParameterMax(0u), 6.0f);
    EXPECT_FALSE(model.SetParameterValue(0u, 7.0f, diagnostic));

    ASSERT_TRUE(model.DeleteParameter(0u, diagnostic)) << diagnostic.message;
    EXPECT_FALSE(model.HasUnsavedChanges()) << "the document is what it was, with its comments";
}

TEST(EditorDocumentModelParameters, AnInputThatWouldBreakTheDocumentIsRefused) {
    using Vixen::Editor::DocumentParameter;
    EditorDocumentModel model;
    DocumentDiagnostic diagnostic;
    ASSERT_TRUE(model.Load(VXD_GOLDEN_PATH, diagnostic)) << diagnostic.message;
    const uint64_t revision = model.Revision();
    DocumentParameter input;
    EXPECT_FALSE(model.MakeParameter("", input, diagnostic));
    EXPECT_FALSE(model.MakeParameter(std::string(32u, 'a'), input, diagnostic));
    EXPECT_FALSE(model.MakeParameter("bulgeRadius", input, diagnostic)) << "the text names inputs, so a name is unique";
    EXPECT_EQ(diagnostic.code, DocumentDiagnosticCode::InvalidParameterName);

    ASSERT_TRUE(model.GetParameter(0u, input, diagnostic)) << diagnostic.message;
    input.header.maxValue = 0.5f;
    EXPECT_FALSE(model.SetParameter(0u, input, diagnostic)) << "its value is 0.6";
    EXPECT_EQ(diagnostic.code, DocumentDiagnosticCode::InvalidParameterValue);

    EXPECT_FALSE(model.DeleteParameter(0u, diagnostic));
    EXPECT_EQ(diagnostic.code, DocumentDiagnosticCode::ParameterInUse);
    EXPECT_NE(diagnostic.message.find("'bulge'"), std::string::npos) << diagnostic.message;
    EXPECT_EQ(model.Revision(), revision);

    ASSERT_TRUE(model.MakeParameter("out of range", input, diagnostic));
    input.header.slot = Yeroket::Sdf::Generated::VoxelDocParameterSlotLimit;
    EXPECT_FALSE(model.InsertParameter(1u, input, diagnostic));
    EXPECT_EQ(diagnostic.code, DocumentDiagnosticCode::TooManyParameters);
}

TEST(EditorDocumentModelParameters, SnapshotValuesAndMetadataSurviveSaveAndRejectStaleUse) {
    EditorDocumentModel model;
    DocumentDiagnostic diagnostic;
    ASSERT_TRUE(model.Load(VXD_GOLDEN_PATH, diagnostic)) << diagnostic.message;

    ASSERT_EQ(model.ParameterCount(), 1u);
    EXPECT_EQ(model.ParameterName(0), "bulgeRadius");
    EXPECT_EQ(model.ParameterUnit(0), "voxels");
    EXPECT_EQ(model.ParameterSlot(0), 0u);
    EXPECT_FLOAT_EQ(model.ParameterDefault(0), 0.6f);
    EXPECT_FLOAT_EQ(model.ParameterMin(0), 0.25f);
    EXPECT_FLOAT_EQ(model.ParameterMax(0), 1.5f);

    const auto original = model.CaptureBakeSnapshot();
    EXPECT_FLOAT_EQ(original.parameterValues[0], 0.6f);
    Vixen::SVO::RecipeRegistry::RecipeEntry originalEntry;
    ASSERT_TRUE(model.FlattenToRecipeEntry(originalEntry, original, diagnostic)) << diagnostic.message;
    ASSERT_EQ(originalEntry.parameterValues.size(), model.ParameterSlot(0u) + 1u);
    EXPECT_FLOAT_EQ(originalEntry.parameterValues[0], original.parameterValues[0]);

    ASSERT_TRUE(model.SetParameterValue(0u, 0.9f, diagnostic)) << diagnostic.message;
    EXPECT_GT(model.Revision(), original.revision);
    Vixen::SVO::RecipeRegistry::RecipeEntry staleEntry;
    EXPECT_FALSE(model.FlattenToRecipeEntry(staleEntry, original, diagnostic));
    EXPECT_EQ(diagnostic.code, DocumentDiagnosticCode::StaleBakeSnapshot);

    const auto current = model.CaptureBakeSnapshot();
    Vixen::SVO::RecipeRegistry::RecipeEntry currentEntry;
    ASSERT_TRUE(model.FlattenToRecipeEntry(currentEntry, current, diagnostic)) << diagnostic.message;
    EXPECT_FLOAT_EQ(currentEntry.parameterValues[0], 0.9f);

    auto savedPath = MakeTempDocumentPath("parameter-save-reopen");
    ASSERT_TRUE(model.Save(savedPath.path, diagnostic)) << diagnostic.message;
    EditorDocumentModel reopened;
    ASSERT_TRUE(reopened.Load(savedPath.path, diagnostic)) << diagnostic.message;
    EXPECT_EQ(reopened.ParameterName(0), "bulgeRadius");
    EXPECT_EQ(reopened.ParameterUnit(0), "voxels");
    EXPECT_FLOAT_EQ(reopened.ParameterValue(0), 0.9f);
    EXPECT_EQ(reopened.CaptureBakeSnapshot().parameterValues, current.parameterValues);

    Vixen::SVO::RecipeRegistry::RecipeEntry reopenedEntry;
    ASSERT_TRUE(reopened.FlattenToRecipeEntry(reopenedEntry, diagnostic)) << diagnostic.message;
    ASSERT_EQ(reopenedEntry.bytecode.size(), currentEntry.bytecode.size());
    EXPECT_EQ(std::memcmp(reopenedEntry.bytecode.data(), currentEntry.bytecode.data(),
                          currentEntry.bytecode.size() * sizeof(currentEntry.bytecode[0])), 0);
    EXPECT_EQ(reopenedEntry.parameterValues, currentEntry.parameterValues);
}

TEST(EditorDocumentModelOperations, LayerInsertDeleteMoveAndProgramFieldEditPersist) {
    EditorDocumentModel model;
    DocumentDiagnostic diagnostic;
    ASSERT_TRUE(model.Load(VXD_GOLDEN_PATH, diagnostic)) << diagnostic.message;

    Vixen::Editor::EditableDocumentLayer inserted;
    inserted.type = 0u;
    inserted.op = 0u;
    inserted.enabled = false;
    inserted.name = "guide";
    Yeroket::Sdf::Generated::SdfInstruction guideSphere{};
    guideSphere.opCode = 0u;
    guideSphere.data[3] = 0.25f;
    inserted.program.push_back(guideSphere);
    ASSERT_TRUE(model.InsertLayer(1u, inserted, diagnostic)) << diagnostic.message;
    ASSERT_EQ(model.LayerCount(), 4u);
    EXPECT_EQ(model.LayerName(1u), "guide");
    EXPECT_EQ(model.EnabledMask(), 0xDu);

    float oldField = 0.0f;
    ASSERT_TRUE(model.GetLayerProgramField(0u, 0u, 3u, oldField, diagnostic)) << diagnostic.message;
    ASSERT_TRUE(model.SetLayerProgramField(0u, 0u, 3u, oldField + 0.5f, diagnostic)) << diagnostic.message;
    float editedField = 0.0f;
    ASSERT_TRUE(model.GetLayerProgramField(0u, 0u, 3u, editedField, diagnostic)) << diagnostic.message;
    EXPECT_FLOAT_EQ(editedField, oldField + 0.5f);

    ASSERT_TRUE(model.MoveLayer(0u, 2u, diagnostic)) << diagnostic.message;
    EXPECT_EQ(model.LayerName(2u), "base");
    ASSERT_TRUE(model.MoveLayer(2u, 0u, diagnostic)) << diagnostic.message;
    EXPECT_EQ(model.LayerName(0u), "base");

    Vixen::Editor::EditableDocumentLayer removed;
    ASSERT_TRUE(model.DeleteLayer(1u, &removed, diagnostic)) << diagnostic.message;
    EXPECT_EQ(removed.name, "guide");
    ASSERT_EQ(model.LayerCount(), 3u);

    auto savedPath = MakeTempDocumentPath("layer-operations-save-reopen");
    ASSERT_TRUE(model.Save(savedPath.path, diagnostic)) << diagnostic.message;
    EditorDocumentModel reopened;
    ASSERT_TRUE(reopened.Load(savedPath.path, diagnostic)) << diagnostic.message;
    ASSERT_EQ(reopened.LayerCount(), model.LayerCount());
    EXPECT_EQ(reopened.EnabledMask(), model.EnabledMask());
    EXPECT_EQ(reopened.LayerName(0u), "base");
    ASSERT_TRUE(reopened.GetLayerProgramField(0u, 0u, 3u, editedField, diagnostic)) << diagnostic.message;
    EXPECT_FLOAT_EQ(editedField, oldField + 0.5f);
}

// ---- Layer blend, name and placement (E3 catalogue-free half) -------------------------------

TEST(EditorDocumentModelShape, BlendRadiusAndNameRoundTripAndInvalidValuesLeaveTheDocumentUntouched) {
    EditorDocumentModel model;
    DocumentDiagnostic diagnostic;
    ASSERT_TRUE(model.Load(VXD_GOLDEN_PATH, diagnostic)) << diagnostic.message;
    const uint64_t revision = model.Revision();

    ASSERT_TRUE(model.SetLayerBlendRadius(1u, 0.5f, diagnostic)) << diagnostic.message;
    EXPECT_FLOAT_EQ(model.View().layers[1].header->blendRadius, 0.5f);
    ASSERT_TRUE(model.SetLayerName(1u, "notch", diagnostic)) << diagnostic.message;
    EXPECT_EQ(model.LayerName(1u), "notch");
    const std::string longest(EditorDocumentModel::kMaximumLayerNameBytes, 'n');
    ASSERT_TRUE(model.SetLayerName(0u, longest, diagnostic)) << diagnostic.message;
    EXPECT_EQ(model.LayerName(0u), longest);
    const uint64_t accepted = model.Revision();
    EXPECT_GT(accepted, revision);

    EXPECT_FALSE(model.SetLayerBlendRadius(model.LayerCount(), 0.5f, diagnostic));
    EXPECT_EQ(diagnostic.code, DocumentDiagnosticCode::InvalidLayerIndex);
    EXPECT_FALSE(model.SetLayerBlendRadius(1u, -0.25f, diagnostic));
    EXPECT_EQ(diagnostic.code, DocumentDiagnosticCode::InvalidBlendRadius);
    EXPECT_FALSE(model.SetLayerBlendRadius(1u, std::numeric_limits<float>::quiet_NaN(), diagnostic));
    EXPECT_EQ(diagnostic.code, DocumentDiagnosticCode::InvalidBlendRadius);
    EXPECT_FALSE(model.SetLayerName(model.LayerCount(), "x", diagnostic));
    EXPECT_EQ(diagnostic.code, DocumentDiagnosticCode::InvalidLayerIndex);
    EXPECT_FALSE(model.SetLayerName(1u, std::string(32u, 'n'), diagnostic));
    EXPECT_EQ(diagnostic.code, DocumentDiagnosticCode::InvalidLayerName);
    EXPECT_FALSE(model.SetLayerName(1u, "", diagnostic));
    EXPECT_EQ(diagnostic.code, DocumentDiagnosticCode::InvalidLayerName);
    EXPECT_FALSE(model.SetLayerName(1u, std::string("a\0b", 3u), diagnostic));
    EXPECT_EQ(diagnostic.code, DocumentDiagnosticCode::InvalidLayerName);
    EXPECT_EQ(model.Revision(), accepted);
    EXPECT_FLOAT_EQ(model.View().layers[1].header->blendRadius, 0.5f);
    EXPECT_EQ(model.LayerName(1u), "notch");

    auto saved = MakeTempDocumentPath("shape-blend-name");
    ASSERT_TRUE(model.Save(saved.path, diagnostic)) << diagnostic.message;
    EditorDocumentModel reopened;
    ASSERT_TRUE(reopened.Load(saved.path, diagnostic)) << diagnostic.message;
    EXPECT_FLOAT_EQ(reopened.View().layers[1].header->blendRadius, 0.5f);
    EXPECT_EQ(reopened.LayerName(1u), "notch");
    EXPECT_EQ(reopened.LayerName(0u), longest);
}

TEST(EditorDocumentModelShape, TransformInsertsUpdatesAndRemovesTheWrapperAndFlattensToTheHandBuiltProgram) {
    using Yeroket::Sdf::Generated::SdfInstruction;
    using Vixen::SVO::Recipe::SdfOpCode;
    EditorDocumentModel model;
    DocumentDiagnostic diagnostic;
    ASSERT_TRUE(model.Load(VXD_GOLDEN_PATH, diagnostic)) << diagnostic.message;
    ASSERT_TRUE(model.SetEnabledMask(1u, diagnostic)) << diagnostic.message;

    Vixen::Editor::EditableDocumentLayer original;
    ASSERT_TRUE(model.GetLayer(0u, original, diagnostic)) << diagnostic.message;
    Vixen::Editor::LayerTransform identity;
    Vixen::Editor::LayerTransform placed;
    ASSERT_TRUE(model.GetLayerTransform(0u, placed, diagnostic)) << diagnostic.message;
    EXPECT_TRUE(placed.IsIdentity());

    placed.position = {1.0f, 2.0f, 3.0f};
    placed.scale = {2.0f, 2.0f, 2.0f};
    ASSERT_TRUE(model.SetLayerTransform(0u, placed, diagnostic)) << diagnostic.message;

    std::vector<SdfInstruction> expected;
    SdfInstruction xform{};
    xform.opCode = static_cast<uint8_t>(SdfOpCode::Transform);
    xform.data[0] = 1.0f; xform.data[1] = 2.0f; xform.data[2] = 3.0f;
    xform.data[7] = 1.0f;
    xform.data[8] = 0.5f; xform.data[9] = 0.5f; xform.data[10] = 0.5f;
    xform.data[11] = 2.0f;
    SdfInstruction restore{};
    restore.opCode = static_cast<uint8_t>(SdfOpCode::RestorePos);
    expected.push_back(xform);
    expected.insert(expected.end(), original.program.begin(), original.program.end());
    expected.push_back(restore);

    Vixen::SVO::RecipeRegistry::RecipeEntry entry;
    ASSERT_TRUE(model.FlattenToRecipeEntry(entry, diagnostic)) << diagnostic.message;
    ASSERT_EQ(entry.bytecode.size(), expected.size());
    EXPECT_EQ(std::memcmp(entry.bytecode.data(), expected.data(),
                          expected.size() * sizeof(expected[0])), 0)
        << "flattened transformed layer differs from the hand-built Transform..RestorePos program";

    // Updating replaces the wrapper (no nesting) and the euler angles round-trip.
    placed.position = {0.0f, -1.5f, 0.25f};
    placed.rotationDegrees = {10.0f, -35.0f, 80.0f};
    placed.scale = {1.5f, 1.0f, 0.75f};
    ASSERT_TRUE(model.SetLayerTransform(0u, placed, diagnostic)) << diagnostic.message;
    Vixen::Editor::EditableDocumentLayer updated;
    ASSERT_TRUE(model.GetLayer(0u, updated, diagnostic)) << diagnostic.message;
    EXPECT_EQ(updated.program.size(), original.program.size() + 2u);
    Vixen::Editor::LayerTransform read;
    ASSERT_TRUE(model.GetLayerTransform(0u, read, diagnostic)) << diagnostic.message;
    for (int i = 0; i < 3; ++i) {
        EXPECT_NEAR(read.position[i], placed.position[i], 1e-5f);
        EXPECT_NEAR(read.rotationDegrees[i], placed.rotationDegrees[i], 1e-3f);
        EXPECT_NEAR(read.scale[i], placed.scale[i], 1e-5f);
    }

    // An untouched axis never reads back as -0 (the inspector would print it).
    Vixen::Editor::LayerTransform moved;
    moved.position = {1.0f, 0.0f, 0.0f};
    ASSERT_TRUE(model.SetLayerTransform(0u, moved, diagnostic)) << diagnostic.message;
    ASSERT_TRUE(model.GetLayerTransform(0u, read, diagnostic)) << diagnostic.message;
    for (const float degrees : read.rotationDegrees) {
        EXPECT_EQ(degrees, 0.0f);
        EXPECT_FALSE(std::signbit(degrees));
    }

    // A quarter turn about z: inverse rotation quaternion is (0, 0, -sin45, cos45).
    Vixen::Editor::LayerTransform quarter;
    quarter.rotationDegrees = {0.0f, 0.0f, 90.0f};
    ASSERT_TRUE(model.SetLayerTransform(0u, quarter, diagnostic)) << diagnostic.message;
    ASSERT_TRUE(model.GetLayer(0u, updated, diagnostic)) << diagnostic.message;
    EXPECT_NEAR(updated.program.front().data[6], -0.70710678f, 1e-6f);
    EXPECT_NEAR(updated.program.front().data[7], 0.70710678f, 1e-6f);

    // Serialize -> Load keeps the placement, and the identity removes the wrapper again.
    auto saved = MakeTempDocumentPath("shape-transform");
    ASSERT_TRUE(model.Save(saved.path, diagnostic)) << diagnostic.message;
    EditorDocumentModel reopened;
    ASSERT_TRUE(reopened.Load(saved.path, diagnostic)) << diagnostic.message;
    ASSERT_TRUE(reopened.GetLayerTransform(0u, read, diagnostic)) << diagnostic.message;
    EXPECT_NEAR(read.rotationDegrees[2], 90.0f, 1e-3f);
    ASSERT_TRUE(model.SetLayerTransform(0u, identity, diagnostic)) << diagnostic.message;
    ASSERT_TRUE(model.GetLayer(0u, updated, diagnostic)) << diagnostic.message;
    EXPECT_TRUE(SameBytes(updated.program, original.program));

    // SetLayerProgram is the exact inverse of a placement edit.
    ASSERT_TRUE(model.SetLayerTransform(0u, placed, diagnostic)) << diagnostic.message;
    ASSERT_TRUE(model.SetLayerProgram(0u, original.program, diagnostic)) << diagnostic.message;
    ASSERT_TRUE(model.GetLayer(0u, updated, diagnostic)) << diagnostic.message;
    EXPECT_TRUE(SameBytes(updated.program, original.program));
}

TEST(EditorDocumentModelShape, InvalidTransformAndProgramAreRejectedWithoutChangingTheRevision) {
    EditorDocumentModel model;
    DocumentDiagnostic diagnostic;
    ASSERT_TRUE(model.Load(VXD_GOLDEN_PATH, diagnostic)) << diagnostic.message;
    const uint64_t revision = model.Revision();
    Vixen::Editor::LayerTransform bad;
    EXPECT_FALSE(model.SetLayerTransform(model.LayerCount(), bad, diagnostic));
    EXPECT_EQ(diagnostic.code, DocumentDiagnosticCode::InvalidLayerIndex);
    bad.scale = {1.0f, 0.0f, 1.0f};
    EXPECT_FALSE(model.SetLayerTransform(0u, bad, diagnostic));
    EXPECT_EQ(diagnostic.code, DocumentDiagnosticCode::InvalidTransform);
    bad.scale = {1.0f, -2.0f, 1.0f};
    EXPECT_FALSE(model.SetLayerTransform(0u, bad, diagnostic));
    bad.scale = {1.0f, 1.0f, 1.0f};
    bad.position = {std::numeric_limits<float>::infinity(), 0.0f, 0.0f};
    EXPECT_FALSE(model.SetLayerTransform(0u, bad, diagnostic));
    EXPECT_EQ(diagnostic.code, DocumentDiagnosticCode::InvalidTransform);
    std::vector<Yeroket::Sdf::Generated::SdfInstruction> program(1u);
    program[0].data[0] = std::numeric_limits<float>::quiet_NaN();
    EXPECT_FALSE(model.SetLayerProgram(0u, program, diagnostic));
    EXPECT_EQ(diagnostic.code, DocumentDiagnosticCode::InvalidProgramField);
    EXPECT_FALSE(model.SetLayerProgram(model.LayerCount(), program, diagnostic));
    EXPECT_EQ(model.Revision(), revision);
}

TEST(EditorDocumentFraming, FramesThreeDifferentlyBoundedDocumentsAndParameterizedRecipe) {
    using Vixen::SVO::Recipe::SdfInstruction;
    using Vixen::SVO::Recipe::SdfOpCode;

    const SdfInstruction sphere = [] {
        SdfInstruction instruction{};
        instruction.opCode = static_cast<uint8_t>(SdfOpCode::Sphere);
        instruction.data[3] = 0.5f;
        return instruction;
    }();
    const SdfInstruction box = [] {
        SdfInstruction instruction{};
        instruction.opCode = static_cast<uint8_t>(SdfOpCode::Box);
        instruction.data[0] = 1.0f;
        instruction.data[1] = 2.0f;
        instruction.data[2] = 0.75f;
        return instruction;
    }();
    const SdfInstruction cylinder = [] {
        SdfInstruction instruction{};
        instruction.opCode = static_cast<uint8_t>(SdfOpCode::Cylinder);
        instruction.data[0] = 3.0f;
        instruction.data[1] = 1.0f;
        return instruction;
    }();
    const std::vector<std::vector<SdfInstruction>> programs = {
        {sphere}, {box}, {cylinder},
    };

    std::vector<Vixen::Editor::EditorCameraFrame> frames;
    for (const auto& program : programs) {
        Vixen::SVO::RecipeRegistry::RecipeEntry entry;
        entry.bytecode = program;
        const auto analysis = Vixen::SVO::Recipe::AnalyzeRecipeRegistration(entry, 24.0f, 0.9f);
        ASSERT_EQ(analysis.boundSource,
                  Vixen::SVO::Recipe::RecipeRegistrationAnalysis::BoundSource::Derived);
        frames.push_back(Vixen::Editor::FitEditorCameraToBounds(
            entry.boundCenter, entry.boundRadius, glm::vec3(32.0f), 64));
    }
    ASSERT_EQ(frames.size(), 3u);
    EXPECT_NE(frames[0].distance, frames[1].distance);
    EXPECT_NE(frames[1].distance, frames[2].distance);
    EXPECT_LT(frames[0].distance, frames[1].distance);
    EXPECT_LT(frames[0].distance, frames[2].distance);
    for (const auto& frame : frames) {
        EXPECT_GT(frame.distance, 0.0f);
        EXPECT_NEAR(frame.center.x, 25.0f, 1e-5f);
        EXPECT_NEAR(frame.center.y, 25.0f, 1e-5f);
        EXPECT_NEAR(frame.center.z, 25.0f, 1e-5f);
        EXPECT_GE(frame.distance * std::sin(45.0f * 3.14159265358979323846f / 360.0f),
                  frame.worldRadius);
    }

    const SdfInstruction parameterized[] = {
        sphere,
        [] {
            SdfInstruction instruction{};
            instruction.opCode = static_cast<uint8_t>(SdfOpCode::ReadParam);
            instruction.paramMask = 1u;
            instruction.data[0] = 0.0f;
            return instruction;
        }(),
        [] {
            SdfInstruction instruction{};
            instruction.opCode = static_cast<uint8_t>(SdfOpCode::MathSub);
            return instruction;
        }(),
    };
    const float parameterValues[] = {1.25f};
    Vixen::SVO::RecipeRegistry::RecipeEntry parameterizedEntry;
    parameterizedEntry.bytecode.assign(parameterized, parameterized + 3u);
    parameterizedEntry.parameterValues.assign(parameterValues, parameterValues + 1u);
    const auto parameterizedAnalysis = Vixen::SVO::Recipe::AnalyzeRecipeRegistration(
        parameterizedEntry, 24.0f, 0.9f);
    ASSERT_EQ(parameterizedAnalysis.boundSource,
              Vixen::SVO::Recipe::RecipeRegistrationAnalysis::BoundSource::Derived);
    EXPECT_GE(parameterizedEntry.boundRadius, 1.75f);
}

TEST(EditorDocumentFraming, StoredAndProceduralPlacementShareTheCameraBoundsSource) {
    const glm::vec3 recipeCenter(2.0f, -1.0f, 0.5f);
    constexpr float recipeRadius = 12.0f;
    const auto procedural = Vixen::Editor::PlaceEditorBody(recipeCenter, recipeRadius, false);
    const auto stored = Vixen::Editor::PlaceEditorBody(recipeCenter, recipeRadius, true);
    const auto proceduralFrame = Vixen::Editor::FitEditorCameraToWorldBounds(
        procedural.worldCenter, procedural.worldRadius, 60.0f, 1.15f);
    const auto storedFrame = Vixen::Editor::FitEditorCameraToWorldBounds(
        stored.worldCenter, stored.worldRadius, 60.0f, 1.15f);

    EXPECT_NEAR(stored.worldCenter.x, procedural.worldCenter.x, 1e-5f);
    EXPECT_NEAR(stored.worldCenter.y, procedural.worldCenter.y, 1e-5f);
    EXPECT_NEAR(stored.worldCenter.z, procedural.worldCenter.z, 1e-5f);
    EXPECT_NEAR(stored.worldRadius, procedural.worldRadius, 1e-5f);
    EXPECT_NEAR(storedFrame.center.x, proceduralFrame.center.x, 1e-5f);
    EXPECT_NEAR(storedFrame.center.y, proceduralFrame.center.y, 1e-5f);
    EXPECT_NEAR(storedFrame.center.z, proceduralFrame.center.z, 1e-5f);
    EXPECT_NEAR(storedFrame.worldRadius, proceduralFrame.worldRadius, 1e-5f);
    EXPECT_NEAR(storedFrame.distance, proceduralFrame.distance, 1e-5f);
}

// The panels cover part of the window, and the projection still spans all of it. The framed sphere has to fit the
// uncovered rectangle, and has to fill most of it: too close crops the object, too far leaves it tiny.
TEST(EditorDocumentFraming, FramedSphereFillsTheUncoveredViewportWithoutLeavingIt) {
    struct Layout { const char* name; float windowHeight, viewportWidth, viewportHeight; };
    constexpr float kFov = 60.0f;
    constexpr float kMargin = 24.0f;
    const float halfFovTangent = std::tan(kFov * 3.14159265358979323846f / 360.0f);
    for (const Layout& layout : {Layout{"landscape", 1080.0f, 1260.0f, 1050.0f},
                                 Layout{"portrait", 1840.0f, 418.0f, 1812.0f},
                                 Layout{"wide", 1440.0f, 2700.0f, 1412.0f}}) {
        for (const float radius : {0.5f, 12.0f, 50.4f}) {  // 50.4 is core:wayfarer_tug_hull
            Vixen::Editor::EditorCameraFrame frame;
            frame.worldRadius = radius;
            Vixen::Editor::EditorViewWindow window;
            window.half = halfFovTangent / layout.windowHeight *
                          (glm::vec2(layout.viewportWidth, layout.viewportHeight) - 2.0f * kMargin);
            const float distance = Vixen::Editor::FitEditorView(frame, window).distance;
            ASSERT_GT(distance, radius) << layout.name << " radius " << radius;
            const float silhouettePixels = std::tan(std::asin(radius / distance)) / halfFovTangent *
                                           layout.windowHeight * 0.5f;
            const float usablePixels = std::min(layout.viewportWidth, layout.viewportHeight) * 0.5f - kMargin;
            EXPECT_LE(silhouettePixels, usablePixels) << layout.name << " radius " << radius << " is cropped";
            EXPECT_GE(silhouettePixels, usablePixels * 0.8f) << layout.name << " radius " << radius << " is tiny";
        }
    }
}

// A long ship in the sphere of its own length leaves most of the window empty. The same goes for a part of 0.2 units.
TEST(EditorDocumentFraming, ALongDocumentFillsItsPartOfTheWindowFromEveryDirection) {
    using enum Vixen::SVO::Recipe::SdfOpCode;
    EditorDocumentModel model;
    for (const float scale : {1.0f, 0.002f}) {
        Vixen::SVO::RecipeRegistry::RecipeEntry entry;
        entry.bytecode.resize(1u);
        entry.bytecode[0].opCode = static_cast<std::uint8_t>(Box);
        const glm::vec3 halfExtents = scale * glm::vec3(50.0f, 12.0f, 12.0f);
        std::copy_n(&halfExtents.x, 3, entry.bytecode[0].data);
        std::array<float, 3> center{};
        model.DeriveBoundsOf(entry, center, entry.boundRadius);
        Vixen::Editor::EditorCameraFrame frame;
        frame.worldRadius = entry.boundRadius;
        entry.boundCenter = frame.center;
        Vixen::Editor::DeriveFilledCells(entry, frame);

        // The view the editor opens with, the capture test's view from above, and one from below and behind.
        for (const auto [yaw, pitch] : {std::pair(0.65f, 0.55f), std::pair(0.0f, 1.45f), std::pair(2.6f, -0.4f)}) {
            const glm::vec3 forward(-std::cos(pitch) * std::sin(yaw), -std::sin(pitch), -std::cos(pitch) * std::cos(yaw));
            const glm::vec3 right = glm::normalize(glm::cross(forward, glm::vec3(0.0f, 1.0f, 0.0f)));
            const glm::vec3 up = glm::cross(right, forward);
            // Panels leave a tall, a wide and a square part of a 1920 x 1080 window free.
            for (const glm::vec4 part : {glm::vec4(900, 20, 500, 1000), glm::vec4(300, 60, 1500, 500), glm::vec4(500, 40, 900, 900)}) {
                constexpr float kMargin = 24.0f, kFov = 60.0f;
                const glm::vec2 freeMin(part.x, part.y), freeSize(part.z, part.w);
                const auto window = Vixen::Editor::ViewWindow(yaw, pitch, {1920, 1080}, freeMin, freeSize, kFov, kMargin);
                const auto fit = Vixen::Editor::FitEditorView(frame, window);
                const glm::vec3 eye = fit.center - (window.right * window.centre.x + window.up * window.centre.y) * fit.distance -
                                      window.forward * fit.distance;
                const float pixelsPerTangent = 540.0f / std::tan(glm::radians(kFov * 0.5f));
                glm::vec2 reach(0.0f);  // 1 is the edge of the free part, without its margin
                for (int corner = 0; corner < 8; ++corner) {
                    const glm::vec3 p = halfExtents * glm::vec3(corner & 1 ? 1 : -1, corner & 2 ? 1 : -1, corner & 4 ? 1 : -1) - eye;
                    const glm::vec2 pixel = glm::vec2(960, 540) + pixelsPerTangent *
                        glm::vec2(glm::dot(p, right), glm::dot(p, up)) / glm::dot(p, forward);
                    reach = glm::max(reach, glm::abs(pixel - freeMin - 0.5f * freeSize) / (0.5f * freeSize - kMargin));
                }
                EXPECT_LE(std::max(reach.x, reach.y), 1.0f) << "cropped: scale " << scale << " yaw " << yaw << " width " << part.z;
                EXPECT_GE(std::max(reach.x, reach.y), 0.75f) << "tiny: scale " << scale << " yaw " << yaw << " width " << part.z;
            }
        }
    }
}

// The copies that a set places can stand far outside the main shape, such as an antenna on a hull.
TEST(EditorDocumentFraming, APlacedCopyIsPartOfWhatTheCameraFrames) {
    using enum Vixen::SVO::Recipe::SdfOpCode;
    EditorDocumentModel model;
    Vixen::SVO::RecipeRegistry::RecipeEntry entry;
    entry.bytecode.resize(1u);
    entry.bytecode[0].opCode = static_cast<std::uint8_t>(Sphere);
    entry.bytecode[0].data[3] = 4.0f;
    entry.planProgram = entry.bytecode;
    entry.planProgram[0].data[1] = 20.0f;
    entry.boundRadius = 30.0f;
    Vixen::Editor::EditorCameraFrame frame;
    Vixen::Editor::DeriveFilledCells(entry, frame);
    float top = 0.0f;
    for (const glm::vec3& cell : frame.cells) top = std::max(top, cell.y + 0.5f * frame.cellSize);
    EXPECT_GE(top, 24.0f);
}

TEST(EditorDocumentFraming, SamplesTransformAndDomainWrapperBoundsInsideTheBakeDomain) {
    using Vixen::SVO::Recipe::SdfInstruction;
    using Vixen::SVO::Recipe::SdfOpCode;

    EditorDocumentModel model;
    DocumentDiagnostic diagnostic;
    ASSERT_TRUE(model.Load(VXD_GOLDEN_PATH, diagnostic)) << diagnostic.message;

    const auto makeSphere = [](float radius) {
        SdfInstruction instruction{};
        instruction.opCode = static_cast<std::uint8_t>(SdfOpCode::Sphere);
        instruction.data[3] = radius;
        return instruction;
    };
    const auto makeWrapper = [](SdfOpCode opcode) {
        SdfInstruction instruction{};
        instruction.opCode = static_cast<std::uint8_t>(opcode);
        return instruction;
    };
    const SdfInstruction restore = makeWrapper(SdfOpCode::RestorePos);

    SdfInstruction transform = makeWrapper(SdfOpCode::Transform);
    transform.data[0] = 24.0f;
    transform.data[7] = 1.0f;
    transform.data[8] = 1.0f;
    transform.data[9] = 1.0f;
    transform.data[10] = 1.0f;
    transform.data[11] = 1.0f;
    SdfInstruction mirror = makeWrapper(SdfOpCode::MirrorX);
    SdfInstruction repeat = makeWrapper(SdfOpCode::RepeatLimited);
    repeat.data[0] = 8.0f;
    repeat.data[1] = 1.0f;

    const std::array<std::vector<SdfInstruction>, 3> programs{{
        {transform, makeSphere(4.0f), restore},
        {mirror, makeSphere(4.0f), restore},
        {repeat, makeSphere(2.0f), restore},
    }};
    for (std::size_t index = 0u; index < programs.size(); ++index) {
        Vixen::SVO::RecipeRegistry::RecipeEntry entry;
        entry.bytecode = programs[index];
        std::array<float, 3> center{};
        float radius = 0.0f;
        model.DeriveBoundsOf(entry, center, radius);
        EXPECT_GT(radius, 0.0f) << "program=" << index;
        EXPECT_LT(radius, 20.0f) << "program=" << index;
        if (index == 0u) {
            EXPECT_NEAR(center[0], 24.0f, 0.001f);
            EXPECT_NEAR(radius, 4.0f, 0.001f);
        }
    }
}

// ---- R872.1 catalogue consumer -------------------------------------------------------------

// Samples a flattened recipe on a coarse grid and reports whether it has a surface (both signs).
bool HasSurface(const Vixen::SVO::RecipeRegistry::RecipeEntry& entry) {
    float lowest = std::numeric_limits<float>::infinity();
    float highest = -std::numeric_limits<float>::infinity();
    for (int x = 0; x <= 20; ++x) for (int y = 0; y <= 20; ++y) for (int z = 0; z <= 20; ++z) {
        const glm::vec3 p(-2.0f + 0.2f * x, -2.0f + 0.2f * y, -2.0f + 0.2f * z);
        const float d = Vixen::SVO::Recipe::evalRecipe(entry.bytecode.data(),
                                                       static_cast<uint32_t>(entry.bytecode.size()), p);
        lowest = std::min(lowest, d);
        highest = std::max(highest, d);
    }
    return lowest < 0.0f && highest > 0.0f;
}

TEST(EditorDocumentModelCatalogue, EveryCreatablePrimitiveMakesALayerThatSerializesLoadsFlattensAndHasASurface) {
    using Vixen::SVO::Recipe::SdfOpCategory;
    using Vixen::SVO::Recipe::SdfOpCode;
    EditorDocumentModel model;
    DocumentDiagnostic diagnostic;
    ASSERT_TRUE(model.Load(VXD_GOLDEN_PATH, diagnostic)) << diagnostic.message;
    const uint32_t original = model.LayerCount();

    size_t primitives = 0;
    size_t refused = 0;
    for (const auto& info : Vixen::SVO::Recipe::SdfOpInfoTable) {
        if (info.category != SdfOpCategory::Primitive) continue;
        const auto opcode = static_cast<SdfOpCode>(info.opcode);
        ++primitives;
        std::string reason;
        if (!EditorDocumentModel::CanMakePrimitive(opcode, &reason)) {
            // Instance-typed primitives (no declared default for the instance reference) are refused by name.
            EXPECT_NE(reason.find("declares no default"), std::string::npos) << info.name << ": " << reason;
            ++refused;
            continue;
        }
        Vixen::Editor::EditableDocumentLayer layer;
        ASSERT_TRUE(EditorDocumentModel::MakePrimitiveLayer(opcode, info.name, layer, diagnostic))
            << info.name << ": " << diagnostic.message;
        ASSERT_EQ(layer.program.size(), 1u);
        ASSERT_EQ(layer.program[0].opCode, info.opcode);
        // Every InstructionData argument holds exactly its declared default.
        const auto* arguments = Vixen::SVO::Recipe::SdfOpArguments(info);
        for (uint32_t i = 0; i < info.argumentCount; ++i) {
            if (arguments[i].source != Vixen::SVO::Recipe::SdfArgumentSource::InstructionData) continue;
            for (uint32_t c = 0; c < arguments[i].width; ++c) {
                EXPECT_EQ(layer.program[0].data[arguments[i].offset + c], arguments[i].defaultValue[c])
                    << info.name << "." << arguments[i].name;
            }
        }
        const uint32_t index = model.LayerCount();
        ASSERT_TRUE(model.InsertLayer(index, layer, diagnostic)) << info.name << ": " << diagnostic.message;
        ASSERT_TRUE(model.SetEnabledMask(1u << index, diagnostic)) << diagnostic.message;

        // Serialize -> Load keeps the layer, and flatten + CPU evaluation finds a surface.
        auto saved = MakeTempDocumentPath(std::string("catalogue-") + info.name);
        ASSERT_TRUE(model.Save(saved.path, diagnostic)) << info.name << ": " << diagnostic.message;
        EditorDocumentModel reopened;
        ASSERT_TRUE(reopened.Load(saved.path, diagnostic)) << info.name << ": " << diagnostic.message;
        Vixen::Editor::EditableDocumentLayer reloaded;
        ASSERT_TRUE(reopened.GetLayer(index, reloaded, diagnostic)) << diagnostic.message;
        EXPECT_TRUE(SameBytes(reloaded.program, layer.program)) << info.name;
        Vixen::SVO::RecipeRegistry::RecipeEntry entry;
        ASSERT_TRUE(reopened.FlattenToRecipeEntry(entry, diagnostic)) << info.name << ": " << diagnostic.message;
        EXPECT_TRUE(HasSurface(entry)) << info.name << " at its declared defaults has no surface on [-2,2]^3";

        ASSERT_TRUE(model.DeleteLayer(index, nullptr, diagnostic)) << diagnostic.message;
        ASSERT_TRUE(model.SetEnabledMask(0xFFFFFFFFu & ((1u << original) - 1u), diagnostic)) << diagnostic.message;
    }
    EXPECT_EQ(primitives, 24u);
    EXPECT_EQ(refused, 2u) << "GlyphOutline and PathDistance take typed instance references";
    EXPECT_EQ(model.LayerCount(), original);

    // A non-Primitive opcode is refused.
    Vixen::Editor::EditableDocumentLayer none;
    EXPECT_FALSE(EditorDocumentModel::MakePrimitiveLayer(SdfOpCode::Union, "x", none, diagnostic));
    EXPECT_EQ(diagnostic.code, DocumentDiagnosticCode::InvalidPrimitive);
    EXPECT_FALSE(EditorDocumentModel::MakePrimitiveLayer(SdfOpCode::GlyphOutline, "x", none, diagnostic));
    EXPECT_NE(diagnostic.message.find("glyph"), std::string::npos) << diagnostic.message;
}

TEST(EditorDocumentModelCatalogue, SetLayerOpCoversTheLayerOpTableAndRefusesUnknownValues) {
    EditorDocumentModel model;
    DocumentDiagnostic diagnostic;
    ASSERT_TRUE(model.Load(VXD_GOLDEN_PATH, diagnostic)) << diagnostic.message;
    for (const auto& entry : Vixen::SVO::Recipe::SdfLayerOpTable) {
        ASSERT_TRUE(model.SetLayerOp(1u, entry.layerOp, diagnostic)) << entry.name << ": " << diagnostic.message;
        EXPECT_EQ(model.View().layers[1].header->op, entry.layerOp);
        EXPECT_STREQ(EditorDocumentModel::OpName(entry.layerOp), entry.name);
        auto saved = MakeTempDocumentPath(std::string("layerop-") + entry.name);
        ASSERT_TRUE(model.Save(saved.path, diagnostic)) << diagnostic.message;
        EditorDocumentModel reopened;
        ASSERT_TRUE(reopened.Load(saved.path, diagnostic)) << diagnostic.message;
        EXPECT_EQ(reopened.View().layers[1].header->op, entry.layerOp);
    }
    const uint64_t revision = model.Revision();
    EXPECT_FALSE(model.SetLayerOp(1u, 9u, diagnostic));
    EXPECT_EQ(diagnostic.code, DocumentDiagnosticCode::InvalidLayerOp);
    EXPECT_FALSE(model.SetLayerOp(99u, 0u, diagnostic));
    EXPECT_EQ(diagnostic.code, DocumentDiagnosticCode::InvalidLayerIndex);
    EXPECT_EQ(model.Revision(), revision);
    EXPECT_STREQ(EditorDocumentModel::OpName(9u), "unknown");
}

TEST(EditorDocumentModelCatalogue, PrimitiveFieldsRoundTripAreRangeCheckedAndNonEditableLayersReportIt) {
    using Vixen::SVO::Recipe::SdfOpCode;
    EditorDocumentModel model;
    DocumentDiagnostic diagnostic;
    ASSERT_TRUE(model.Load(VXD_GOLDEN_PATH, diagnostic)) << diagnostic.message;

    Vixen::Editor::EditableDocumentLayer box;
    ASSERT_TRUE(EditorDocumentModel::MakePrimitiveLayer(SdfOpCode::Box, "boxed", box, diagnostic)) << diagnostic.message;
    const uint32_t index = model.LayerCount();
    ASSERT_TRUE(model.InsertLayer(index, box, diagnostic)) << diagnostic.message;

    std::vector<Vixen::Editor::PrimitiveFieldInfo> fields;
    ASSERT_TRUE(model.GetLayerPrimitiveFields(index, fields, diagnostic)) << diagnostic.message;
    ASSERT_EQ(fields.size(), 1u);
    EXPECT_STREQ(fields[0].name, "b");
    EXPECT_EQ(fields[0].width, 3u);
    EXPECT_TRUE(fields[0].hasRange);
    EXPECT_FLOAT_EQ(fields[0].value[0], 0.5f);

    // Set -> get round trip, then Serialize -> Load keeps it.
    ASSERT_TRUE(model.SetLayerPrimitiveField(index, "b", {1.0f, 2.0f, 3.0f, 9.0f}, diagnostic)) << diagnostic.message;
    std::array<float, 4> read{};
    ASSERT_TRUE(model.GetLayerPrimitiveField(index, "b", read, diagnostic)) << diagnostic.message;
    EXPECT_EQ(read[0], 1.0f); EXPECT_EQ(read[1], 2.0f); EXPECT_EQ(read[2], 3.0f);
    Vixen::Editor::EditableDocumentLayer stored;
    ASSERT_TRUE(model.GetLayer(index, stored, diagnostic)) << diagnostic.message;
    EXPECT_EQ(stored.program[0].data[3], 0.0f) << "components beyond the argument width are ignored";
    auto saved = MakeTempDocumentPath("primitive-field");
    ASSERT_TRUE(model.Save(saved.path, diagnostic)) << diagnostic.message;
    EditorDocumentModel reopened;
    ASSERT_TRUE(reopened.Load(saved.path, diagnostic)) << diagnostic.message;
    ASSERT_TRUE(reopened.GetLayerPrimitiveField(index, "b", read, diagnostic)) << diagnostic.message;
    EXPECT_EQ(read[2], 3.0f);

    // A placement wrapper keeps the layer editable (the primitive sits between Transform and RestorePos).
    Vixen::Editor::LayerTransform placed;
    placed.position = {1.0f, 0.0f, 0.0f};
    ASSERT_TRUE(model.SetLayerTransform(index, placed, diagnostic)) << diagnostic.message;
    ASSERT_TRUE(model.SetLayerPrimitiveField(index, "b", {0.25f, 0.25f, 0.25f, 0.0f}, diagnostic)) << diagnostic.message;
    ASSERT_TRUE(model.GetLayerTransform(index, placed, diagnostic)) << diagnostic.message;
    EXPECT_FLOAT_EQ(placed.position[0], 1.0f);

    // Range refusal (the declared range of b is non-negative), non-finite refusal, unknown field: the
    // document and its revision stay untouched.
    const uint64_t revision = model.Revision();
    EXPECT_FALSE(model.SetLayerPrimitiveField(index, "b", {-1.0f, 1.0f, 1.0f, 0.0f}, diagnostic));
    EXPECT_EQ(diagnostic.code, DocumentDiagnosticCode::InvalidPrimitiveField);
    EXPECT_NE(diagnostic.message.find("declared range"), std::string::npos) << diagnostic.message;
    EXPECT_FALSE(model.SetLayerPrimitiveField(index, "b", {std::numeric_limits<float>::quiet_NaN(), 1.0f, 1.0f, 0.0f}, diagnostic));
    EXPECT_FALSE(model.SetLayerPrimitiveField(index, "nope", {1.0f, 1.0f, 1.0f, 0.0f}, diagnostic));
    EXPECT_EQ(model.Revision(), revision);

    // A program that is not Transform + one primitive (+RestorePos) reports its fields as not editable.
    std::vector<Yeroket::Sdf::Generated::SdfInstruction> two = box.program;
    two.push_back(box.program[0]);
    Yeroket::Sdf::Generated::SdfInstruction combine{};
    combine.opCode = static_cast<uint8_t>(SdfOpCode::Union);
    two.push_back(combine);
    ASSERT_TRUE(model.SetLayerProgram(index, two, diagnostic)) << diagnostic.message;
    EXPECT_FALSE(model.GetLayerPrimitiveFields(index, fields, diagnostic));
    EXPECT_EQ(diagnostic.code, DocumentDiagnosticCode::FieldNotEditable);
    EXPECT_FALSE(model.SetLayerPrimitiveField(index, "b", {1.0f, 1.0f, 1.0f, 0.0f}, diagnostic));
    EXPECT_EQ(diagnostic.code, DocumentDiagnosticCode::FieldNotEditable);
}

// sn-editorpicker1: labels come from the generated catalogue, never from a hand list.
TEST(EditorDocumentModelCatalogue, PrimitiveFieldsCarryTheCataloguesLabelAndDefault) {
    using Vixen::SVO::Recipe::SdfOpCategory;
    using Vixen::SVO::Recipe::SdfOpCode;
    EditorDocumentModel model;
    DocumentDiagnostic diagnostic;
    ASSERT_TRUE(model.Load(VXD_GOLDEN_PATH, diagnostic)) << diagnostic.message;
    size_t fieldsChecked = 0;
    for (const auto& info : Vixen::SVO::Recipe::SdfOpInfoTable) {
        if (info.category != SdfOpCategory::Primitive) continue;
        const auto opcode = static_cast<SdfOpCode>(info.opcode);
        if (!EditorDocumentModel::CanMakePrimitive(opcode)) continue;
        Vixen::Editor::EditableDocumentLayer layer;
        ASSERT_TRUE(EditorDocumentModel::MakePrimitiveLayer(opcode, "probe", layer, diagnostic)) << diagnostic.message;
        const uint32_t index = model.LayerCount();
        ASSERT_TRUE(model.InsertLayer(index, layer, diagnostic)) << info.name << ": " << diagnostic.message;
        std::vector<Vixen::Editor::PrimitiveFieldInfo> fields;
        ASSERT_TRUE(model.GetLayerPrimitiveFields(index, fields, diagnostic)) << info.name << ": " << diagnostic.message;
        const auto* arguments = Vixen::SVO::Recipe::SdfOpArguments(info);
        size_t next = 0;
        for (uint32_t i = 0; i < info.argumentCount; ++i) {
            if (arguments[i].source != Vixen::SVO::Recipe::SdfArgumentSource::InstructionData) continue;
            ASSERT_LT(next, fields.size());
            EXPECT_STREQ(fields[next].label, arguments[i].label) << info.name << "." << arguments[i].name;
            EXPECT_NE(std::string(fields[next].label), "") << info.name << "." << arguments[i].name;
            EXPECT_TRUE(fields[next].hasDefault);
            // A freshly made layer holds exactly the declared defaults, which the reset button writes back.
            for (uint32_t c = 0; c < arguments[i].width; ++c) {
                EXPECT_EQ(fields[next].defaultValue[c], arguments[i].defaultValue[c]);
                EXPECT_EQ(fields[next].value[c], fields[next].defaultValue[c]);
                ++fieldsChecked;
            }
            ++next;
        }
        EXPECT_EQ(next, fields.size()) << info.name;
        ASSERT_TRUE(model.DeleteLayer(index, nullptr, diagnostic)) << diagnostic.message;
    }
    EXPECT_GT(fieldsChecked, 20u);
}

TEST(EditorDocumentModelGraph, DerivesNodesAndRoutesArgumentsAndRewritesThroughGeneratedGraph) {
    using Vixen::SVO::Recipe::SdfGraphDiagnosticCode;
    using Vixen::SVO::Recipe::SdfOpCode;
    EditorDocumentModel model;
    DocumentDiagnostic diagnostic;
    ASSERT_TRUE(model.Load(VXD_GOLDEN_PATH, diagnostic)) << diagnostic.message;

    Vixen::Editor::EditableDocumentLayer sphere;
    ASSERT_TRUE(EditorDocumentModel::MakePrimitiveLayer(SdfOpCode::Sphere, "graph", sphere, diagnostic));
    const uint32_t index = model.LayerCount();
    ASSERT_TRUE(model.InsertLayer(index, sphere, diagnostic)) << diagnostic.message;

    const auto* graph = model.GetLayerGraph(index, diagnostic);
    ASSERT_NE(graph, nullptr);
    ASSERT_FALSE(graph->raw);
    ASSERT_EQ(graph->view.nodeCount, 1u);
    ASSERT_STREQ(graph->view.nodes[0].opcodeInfo->name, "Sphere");

    ASSERT_TRUE(model.SetNodeArgument(index, 0u, "radius", {2.5f, 0.0f, 0.0f, 0.0f}, diagnostic))
        << diagnostic.message;
    std::array<float, 4> radius{};
    ASSERT_TRUE(model.GetLayerPrimitiveField(index, "radius", radius, diagnostic)) << diagnostic.message;
    EXPECT_FLOAT_EQ(radius[0], 2.5f);
    const auto original = [&]() {
        Vixen::Editor::EditableDocumentLayer layer;
        EXPECT_TRUE(model.GetLayer(index, layer, diagnostic));
        return layer.program;
    }();

    ASSERT_TRUE(model.InsertNodeAfter(index, 0u, "Round", diagnostic)) << diagnostic.message;
    graph = model.GetLayerGraph(index, diagnostic);
    ASSERT_FALSE(graph->raw);
    ASSERT_EQ(graph->view.nodeCount, 2u);
    EXPECT_STREQ(graph->view.nodes[1].opcodeInfo->name, "Round");
    ASSERT_TRUE(model.RemoveNode(index, 1u, diagnostic)) << diagnostic.message;
    Vixen::Editor::EditableDocumentLayer restored;
    ASSERT_TRUE(model.GetLayer(index, restored, diagnostic)) << diagnostic.message;
    EXPECT_TRUE(SameBytes(restored.program, original));

    ASSERT_TRUE(model.WrapNodes(index, 0u, 0u, "Transform", diagnostic)) << diagnostic.message;
    graph = model.GetLayerGraph(index, diagnostic);
    ASSERT_FALSE(graph->raw);
    ASSERT_EQ(graph->view.nodeCount, 3u);
    EXPECT_STREQ(graph->view.nodes[0].opcodeInfo->name, "Transform");
    EXPECT_STREQ(graph->view.nodes[2].opcodeInfo->name, "RestorePos");
    ASSERT_TRUE(model.SetLayerProgram(index, original, diagnostic)) << diagnostic.message;

    auto invalid = original;
    invalid.front().opCode = 0xFFu;
    ASSERT_TRUE(model.SetLayerProgram(index, invalid, diagnostic)) << diagnostic.message;
    graph = model.GetLayerGraph(index, diagnostic);
    ASSERT_TRUE(graph->raw);
    EXPECT_EQ(graph->diagnostic.code, SdfGraphDiagnosticCode::UnknownOpcode);
    ASSERT_FALSE(model.RemoveNode(index, 0u, diagnostic));
    EXPECT_EQ(diagnostic.code, DocumentDiagnosticCode::InvalidGraphEdit);
    EXPECT_NE(diagnostic.message.find("generated graph diagnostic"), std::string::npos);
}

TEST(EditorDocumentModelGraph, RealUndertowLayersRoundTripArgumentsAndGeneratedRewrites) {
    using Vixen::SVO::Recipe::SdfArgumentSource;

    struct LayerSpec {
        const char* path;
        const char* text;
        std::initializer_list<const char*> names;
    };
    const LayerSpec documents[] = {
        {VXD_ASTEROID_PATH, "core/content/core/recipes/asteroid.vxdt", {"body", "ring"}},
        {VXD_BOULDER_PATH, "modpacks/_templates/render_recipe/boulder.vxdt", {"body", "lump", "chip"}},
    };
    const std::filesystem::path undertow = VXD_NAMED_UNDERTOW_ROOT;
    for (const auto& document : documents) {
        if (undertow.empty()) {
            if (!std::filesystem::exists(document.path))
                GTEST_SKIP() << document.path << " was not built: configure with UNDERTOW_ROOT set to an undertow checkout";
            continue;
        }
        ASSERT_TRUE(std::filesystem::exists(undertow / document.text))
            << "UNDERTOW_ROOT " << undertow << " has no " << document.text
            << ": name an undertow checkout that has it, or give this test its new place (cmake/VixenRecipeText.cmake too)";
        ASSERT_TRUE(std::filesystem::exists(document.path)) << document.path << " was not built from " << document.text;
    }

    for (const auto& document : documents) {
        EditorDocumentModel model;
        DocumentDiagnostic diagnostic;
        ASSERT_TRUE(model.Load(document.path, diagnostic)) << document.path << ": " << diagnostic.message;

        for (const char* expectedName : document.names) {
            uint32_t layerIndex = model.LayerCount();
            for (uint32_t i = 0; i < model.LayerCount(); ++i) {
                if (model.LayerName(i) == expectedName) {
                    layerIndex = i;
                    break;
                }
            }
            ASSERT_LT(layerIndex, model.LayerCount()) << document.path << ": missing layer " << expectedName;

            const auto* graph = model.GetLayerGraph(layerIndex, diagnostic);
            ASSERT_NE(graph, nullptr) << diagnostic.message;
            ASSERT_FALSE(graph->raw) << expectedName << ": "
                                      << EditorDocumentModel::GraphDiagnosticMessage(graph->diagnostic);
            ASSERT_GT(graph->view.nodeCount, 0u) << expectedName;

            std::vector<Yeroket::Sdf::Generated::SdfInstruction> before;
            const auto layer = model.View().layers[layerIndex];
            before.assign(layer.instructions, layer.instructions + layer.header->instructionCount);
            struct ArgumentEdit {
                uint32_t nodeIndex;
                std::string name;
                std::array<float, 4> value{};
            };
            std::vector<ArgumentEdit> edits;
            for (uint32_t nodeIndex = 0; nodeIndex < graph->view.nodeCount; ++nodeIndex) {
                const auto& node = graph->view.nodes[nodeIndex];
                const auto& instruction = layer.instructions[node.instructionIndex];
                const auto* arguments = Vixen::SVO::Recipe::SdfOpArguments(*node.opcodeInfo);
                for (uint32_t i = 0; i < node.opcodeInfo->argumentCount; ++i) {
                    const auto& argument = arguments[i];
                    if (argument.source != SdfArgumentSource::InstructionData) continue;
                    ArgumentEdit edit{nodeIndex, argument.name};
                    for (uint32_t component = 0; component < argument.width; ++component)
                        edit.value[component] = instruction.data[argument.offset + static_cast<int16_t>(component)];
                    edits.push_back(std::move(edit));
                }
            }
            ASSERT_GT(edits.size(), 0u) << expectedName;
            for (const auto& edit : edits) {
                ASSERT_TRUE(model.SetNodeArgument(layerIndex, edit.nodeIndex, edit.name, edit.value, diagnostic))
                    << expectedName << ".node" << edit.nodeIndex << "." << edit.name << ": "
                    << diagnostic.message;
            }
            const auto after = model.View().layers[layerIndex];
            ASSERT_EQ(after.header->instructionCount, before.size());
            EXPECT_TRUE(std::equal(before.begin(), before.end(), after.instructions,
                                   [](const auto& lhs, const auto& rhs) {
                                       return std::memcmp(&lhs, &rhs, sizeof(lhs)) == 0;
                                   }))
                << expectedName << ": setting current catalogue values changed bytes";
        }
    }

    EditorDocumentModel model;
    DocumentDiagnostic diagnostic;
    ASSERT_TRUE(model.Load(VXD_BOULDER_PATH, diagnostic)) << diagnostic.message;
    uint32_t bodyIndex = model.LayerCount();
    for (uint32_t i = 0; i < model.LayerCount(); ++i)
        if (model.LayerName(i) == "body") bodyIndex = i;
    ASSERT_LT(bodyIndex, model.LayerCount());

    const auto* graph = model.GetLayerGraph(bodyIndex, diagnostic);
    ASSERT_NE(graph, nullptr);
    ASSERT_FALSE(graph->raw);
    uint32_t sphereNode = graph->view.nodeCount;
    for (uint32_t i = 0; i < graph->view.nodeCount; ++i)
        if (std::string_view(graph->view.nodes[i].opcodeInfo->name) == "Sphere") sphereNode = i;
    ASSERT_LT(sphereNode, graph->view.nodeCount);

    const auto original = [&]() {
        const auto layer = model.View().layers[bodyIndex];
        return std::vector<Yeroket::Sdf::Generated::SdfInstruction>(
            layer.instructions, layer.instructions + layer.header->instructionCount);
    }();

    ASSERT_FALSE(model.RemoveNode(bodyIndex, sphereNode, diagnostic));
    EXPECT_EQ(diagnostic.code, DocumentDiagnosticCode::InvalidGraphEdit);
    EXPECT_NE(diagnostic.message.find("generated graph diagnostic"), std::string::npos);

    ASSERT_TRUE(model.InsertNodeAfter(bodyIndex, sphereNode, "Round", diagnostic)) << diagnostic.message;
    graph = model.GetLayerGraph(bodyIndex, diagnostic);
    ASSERT_FALSE(graph->raw);
    uint32_t roundNode = graph->view.nodeCount;
    for (uint32_t i = 0; i < graph->view.nodeCount; ++i)
        if (std::string_view(graph->view.nodes[i].opcodeInfo->name) == "Round") roundNode = i;
    ASSERT_LT(roundNode, graph->view.nodeCount);
    ASSERT_TRUE(model.RemoveNode(bodyIndex, roundNode, diagnostic)) << diagnostic.message;
    auto restored = model.View().layers[bodyIndex];
    ASSERT_EQ(restored.header->instructionCount, original.size());
    EXPECT_TRUE(std::equal(original.begin(), original.end(), restored.instructions,
                           [](const auto& lhs, const auto& rhs) {
                               return std::memcmp(&lhs, &rhs, sizeof(lhs)) == 0;
                           }));

    graph = model.GetLayerGraph(bodyIndex, diagnostic);
    ASSERT_FALSE(graph->raw);
    ASSERT_TRUE(model.WrapNodes(bodyIndex, 0u, graph->view.nodeCount - 1u, "Transform", diagnostic))
        << diagnostic.message;
    graph = model.GetLayerGraph(bodyIndex, diagnostic);
    ASSERT_FALSE(graph->raw);
    ASSERT_GT(graph->view.nodeCount, 2u);
    ASSERT_TRUE(model.SetLayerProgram(bodyIndex, original, diagnostic)) << diagnostic.message;
    graph = model.GetLayerGraph(bodyIndex, diagnostic);
    ASSERT_FALSE(graph->raw);
    EXPECT_EQ(graph->view.nodeCount, original.size());
}

TEST(EditorDocumentModelCatalogue, DisplayNamesSplitAtCamelCaseBoundariesAndIdsKeepTheOpcodeName) {
    EXPECT_EQ(EditorDocumentModel::DisplayName("Torus"), "Torus");
    EXPECT_EQ(EditorDocumentModel::DisplayName("CappedTorus"), "Capped Torus");
    EXPECT_EQ(EditorDocumentModel::DisplayName("BoxRounded"), "Box Rounded");
    EXPECT_EQ(EditorDocumentModel::DisplayName("SDFBox"), "SDF Box");
    EXPECT_EQ(EditorDocumentModel::DisplayName(""), "");
    // Every creatable primitive's default layer name ("<display> <n>", n up to 32) must fit a layer name.
    for (const auto& choice : EditorDocumentModel::CreatablePrimitives()) {
        EXPECT_EQ(choice.name.find(' '), std::string::npos) << "the exact opcode name is the id";
        EXPECT_LE(choice.display.size() + 3u, EditorDocumentModel::kMaximumLayerNameBytes) << choice.display;
    }
}

TEST(EditorDocumentModelCatalogue, FlyoutRowsAreTheCreatablePrimitivesAndTheFilterRanksPrefixThenWordThenSubstring) {
    using Vixen::SVO::Recipe::SdfOpCategory;
    size_t creatable = 0;
    for (const auto& info : Vixen::SVO::Recipe::SdfOpInfoTable) {
        if (info.category == SdfOpCategory::Primitive &&
            EditorDocumentModel::CanMakePrimitive(static_cast<Vixen::SVO::Recipe::SdfOpCode>(info.opcode))) ++creatable;
    }
    const auto all = EditorDocumentModel::CreatablePrimitives();
    EXPECT_EQ(all.size(), creatable);
    EXPECT_GT(creatable, 0u);
    for (size_t i = 1; i < all.size(); ++i) EXPECT_LT(all[i - 1].name, all[i].name) << "no filter: ordered by name";

    const auto names = [](const std::vector<EditorDocumentModel::PrimitiveChoice>& rows) {
        std::vector<std::string> out;
        for (const auto& row : rows) out.push_back(row.name);
        return out;
    };
    // "tor": Torus (prefix) before CappedTorus (a display word starts with it); nothing else in the catalogue matches.
    EXPECT_EQ(names(EditorDocumentModel::CreatablePrimitives("tor")), (std::vector<std::string>{"Torus", "CappedTorus"}));
    EXPECT_EQ(names(EditorDocumentModel::CreatablePrimitives("TOR")), (std::vector<std::string>{"Torus", "CappedTorus"}));
    EXPECT_EQ(names(EditorDocumentModel::CreatablePrimitives("capped t")), (std::vector<std::string>{"CappedTorus"}));
    EXPECT_TRUE(EditorDocumentModel::CreatablePrimitives("zzzz").empty());
    EXPECT_EQ(EditorDocumentModel::FilterRank("CappedTorus", "orus"), 2) << "a substring inside a word";
    EXPECT_EQ(EditorDocumentModel::FilterRank("CappedTorus", "cap"), 0);
    EXPECT_EQ(EditorDocumentModel::FilterRank("CappedTorus", "x"), -1);
    EXPECT_EQ(EditorDocumentModel::FilterRank("Box", ""), 0);
}

// ---- R872.9 Q1: a new primitive lands visible --------------------------------------------------

namespace {
Vixen::SVO::RecipeRegistry::RecipeEntry FlattenWithMask(EditorDocumentModel& model, uint32_t mask) {
    DocumentDiagnostic diagnostic;
    EXPECT_TRUE(model.SetEnabledMask(mask, diagnostic)) << diagnostic.message;
    Vixen::SVO::RecipeRegistry::RecipeEntry entry;
    EXPECT_TRUE(model.FlattenToRecipeEntry(entry, diagnostic)) << diagnostic.message;
    return entry;
}
float EvalAt(const Vixen::SVO::RecipeRegistry::RecipeEntry& entry, const glm::vec3& p) {
    return Vixen::SVO::Recipe::evalRecipe(entry.bytecode.data(), static_cast<uint32_t>(entry.bytecode.size()), p);
}
}  // namespace

TEST(EditorDocumentModelPlacement, EveryCreatablePrimitiveLandsWithShapeOutsideTheDocumentsSurface) {
    EditorDocumentModel model;
    DocumentDiagnostic diagnostic;
    ASSERT_TRUE(model.Load(VXD_GOLDEN_PATH, diagnostic)) << diagnostic.message;
    const uint32_t original = model.LayerCount();
    const uint32_t originalMask = model.EnabledMask();
    std::array<float, 3> docCenter{};
    float docRadius = 0.0f;
    model.DerivePreviewBounds(docCenter, docRadius);
    ASSERT_GT(docRadius, 1.0f);
    const auto oldEntry = FlattenWithMask(model, originalMask);

    size_t checked = 0;
    for (const auto& choice : EditorDocumentModel::CreatablePrimitives()) {
        Vixen::SVO::Recipe::SdfOpCode opcode{};
        ASSERT_TRUE(Vixen::SVO::Recipe::FindSdfOpCode(choice.name, opcode));
        Vixen::Editor::EditableDocumentLayer layer;
        ASSERT_TRUE(EditorDocumentModel::MakePrimitiveLayer(opcode, choice.name, layer, diagnostic)) << diagnostic.message;
        const uint64_t revision = model.Revision();
        // Placing is pure: it reads the document and changes only the layer it is handed.
        auto again = layer;
        ASSERT_TRUE(model.PlaceNewPrimitive(layer, 0u, diagnostic)) << choice.name << ": " << diagnostic.message;
        ASSERT_TRUE(model.PlaceNewPrimitive(again, 0u, diagnostic)) << diagnostic.message;
        EXPECT_EQ(model.Revision(), revision) << choice.name;
        ASSERT_EQ(layer.program.size(), again.program.size());
        EXPECT_EQ(0, std::memcmp(layer.program.data(), again.program.data(),
                                 layer.program.size() * sizeof(layer.program.front()))) << "deterministic: " << choice.name;
        ASSERT_EQ(layer.program.size(), 3u) << "Transform + primitive + RestorePos: " << choice.name;

        const uint32_t index = model.LayerCount();
        ASSERT_TRUE(model.InsertLayer(index, layer, diagnostic)) << choice.name << ": " << diagnostic.message;
        const auto newEntry = FlattenWithMask(model, 1u << index);

        // Sample inside the new layer's own placement sphere: some point is inside the new shape (d < 0)
        // while the previous union has it outside (d > 0): the shape is visible in principle.
        Vixen::Editor::LayerTransform placed;
        ASSERT_TRUE(model.GetLayerTransform(index, placed, diagnostic)) << diagnostic.message;
        const float reach = EditorDocumentModel::kNewPrimitiveBoundsFraction * docRadius;
        EXPECT_NEAR(placed.scale[0], placed.scale[1], 1e-6f) << "uniform scale";
        const glm::vec3 centre(placed.position[0], placed.position[1], placed.position[2]);
        const float step = reach / 24.0f;
        bool visible = false;
        for (int x = -28; x <= 28 && !visible; ++x) for (int y = -28; y <= 28 && !visible; ++y) for (int z = -28; z <= 28; ++z) {
            const glm::vec3 p = centre + step * glm::vec3(static_cast<float>(x), static_cast<float>(y), static_cast<float>(z));
            if (EvalAt(newEntry, p) < 0.0f && EvalAt(oldEntry, p) > 0.0f) { visible = true; break; }
        }
        EXPECT_TRUE(visible) << choice.name << " has no point outside the previous union's surface (scale " << placed.scale[0] << ")";

        ASSERT_TRUE(model.DeleteLayer(index, nullptr, diagnostic)) << diagnostic.message;
        ASSERT_TRUE(model.SetEnabledMask(originalMask, diagnostic)) << diagnostic.message;
        ++checked;
    }
    EXPECT_EQ(checked, 22u);
    EXPECT_EQ(model.LayerCount(), original);
}

TEST(EditorDocumentModelPlacement, SizeIsTheDeclaredFractionOfTheBoundsAndPositionFollowsTheSelectedLayer) {
    EditorDocumentModel model;
    DocumentDiagnostic diagnostic;
    ASSERT_TRUE(model.Load(VXD_GOLDEN_PATH, diagnostic)) << diagnostic.message;
    std::array<float, 3> docCenter{};
    float docRadius = 0.0f;
    model.DerivePreviewBounds(docCenter, docRadius);

    Vixen::Editor::EditableDocumentLayer sphere;
    ASSERT_TRUE(EditorDocumentModel::MakePrimitiveLayer(Vixen::SVO::Recipe::SdfOpCode::Sphere, "s", sphere, diagnostic));
    const auto own = Vixen::SVO::Recipe::DeriveConservativeBounds(sphere.program.data(), 1u);
    ASSERT_TRUE(own.ok);
    auto placed = sphere;
    ASSERT_TRUE(model.PlaceNewPrimitive(placed, 0u, diagnostic)) << diagnostic.message;
    // Round-trip through the model to read the placement back (no private decoding in the test).
    ASSERT_TRUE(model.InsertLayer(model.LayerCount(), placed, diagnostic));
    const uint32_t index = model.LayerCount() - 1u;
    Vixen::Editor::LayerTransform t0;
    ASSERT_TRUE(model.GetLayerTransform(index, t0, diagnostic));
    EXPECT_NEAR(t0.scale[0] * own.radius, EditorDocumentModel::kNewPrimitiveBoundsFraction * docRadius, 1e-3f * docRadius)
        << "the new shape's bound radius is the declared fraction of the document's";
    // Moving the selected layer moves the landing spot by exactly the same offset.
    Vixen::Editor::LayerTransform base;
    ASSERT_TRUE(model.GetLayerTransform(0u, base, diagnostic));
    auto moved = base;
    moved.position = {base.position[0] + 7.0f, base.position[1] - 3.0f, base.position[2] + 1.0f};
    ASSERT_TRUE(model.SetLayerTransform(0u, moved, diagnostic)) << diagnostic.message;
    auto placedMoved = sphere;
    ASSERT_TRUE(model.PlaceNewPrimitive(placedMoved, 0u, diagnostic)) << diagnostic.message;
    ASSERT_TRUE(model.InsertLayer(model.LayerCount(), placedMoved, diagnostic));
    Vixen::Editor::LayerTransform t1;
    ASSERT_TRUE(model.GetLayerTransform(model.LayerCount() - 1u, t1, diagnostic));
    // The first layer's scale is unchanged by moving it, so its bound radius (and the +Y offset) is the same;
    // only the 'bounds' of the document may differ, which moves the size: compare positions only.
    EXPECT_NEAR(t1.position[0] - t0.position[0], 7.0f, 1e-3f);
    EXPECT_NEAR(t1.position[2] - t0.position[2], 1.0f, 1e-3f);
}

TEST(EditorDocumentModelPlacement, WithNoSelectedLayerTheShapeSitsAtTheDocumentBoundsCentre) {
    EditorDocumentModel model;
    DocumentDiagnostic diagnostic;
    ASSERT_TRUE(model.Load(VXD_GOLDEN_PATH, diagnostic)) << diagnostic.message;
    std::array<float, 3> docCenter{};
    float docRadius = 0.0f;
    model.DerivePreviewBounds(docCenter, docRadius);
    Vixen::Editor::EditableDocumentLayer layer;
    ASSERT_TRUE(EditorDocumentModel::MakePrimitiveLayer(Vixen::SVO::Recipe::SdfOpCode::Sphere, "s", layer, diagnostic));
    ASSERT_TRUE(model.PlaceNewPrimitive(layer, std::nullopt, diagnostic)) << diagnostic.message;
    const uint32_t index = model.LayerCount();
    ASSERT_TRUE(model.InsertLayer(index, layer, diagnostic));
    Vixen::Editor::LayerTransform placed;
    ASSERT_TRUE(model.GetLayerTransform(index, placed, diagnostic));
    for (size_t axis = 0; axis < 3; ++axis) EXPECT_NEAR(placed.position[axis], docCenter[axis], 1e-3f);
}

TEST(EditorDocumentModelPlacement, MaterialSuffixDoesNotChangePreviewBounds) {
    EditorDocumentModel model;
    DocumentDiagnostic diagnostic;
    ASSERT_TRUE(model.Load(VXD_GOLDEN_PATH, diagnostic)) << diagnostic.message;
    std::array<float, 3> neutralCenter{};
    float neutralRadius = 0.0f;
    model.DerivePreviewBounds(neutralCenter, neutralRadius);

    ASSERT_TRUE(model.SetLayerMaterial(model.LayerId(0u), "core:hull_metal_major", diagnostic))
        << diagnostic.message;
    std::array<float, 3> materialCenter{};
    float materialRadius = 0.0f;
    model.DerivePreviewBounds(materialCenter, materialRadius);

    for (size_t axis = 0; axis < 3; ++axis)
        EXPECT_NEAR(materialCenter[axis], neutralCenter[axis], 1e-5f);
    EXPECT_NEAR(materialRadius, neutralRadius, 1e-5f);
}

TEST(EditorDocumentModelVdc1, MaterialsAndRecipeReferencesRoundTripWithValidation) {
    const std::string recipeId = std::string("pack") + ":" + "recipe";
    const auto original = ReadFile(VXD_GOLDEN_PATH);
    ASSERT_FALSE(original.empty());

    EditorDocumentModel model;
    DocumentDiagnostic diagnostic;
    ASSERT_TRUE(model.Load(VXD_GOLDEN_PATH, diagnostic)) << diagnostic.message;
    ASSERT_EQ(model.FormatVersion(), 2u);

    std::vector<std::uint8_t> untouched;
    ASSERT_TRUE(model.Serialize(untouched, diagnostic)) << diagnostic.message;
    EXPECT_EQ(untouched, original) << "an untouched v2 document must remain byte-identical";
    ASSERT_TRUE(model.SetLayerEnabled(0u, false, diagnostic)) << diagnostic.message;
    std::vector<std::uint8_t> toggled;
    ASSERT_TRUE(model.Serialize(toggled, diagnostic)) << diagnostic.message;
    Yeroket::Sdf::Generated::VoxelDocumentView toggledView{};
    ASSERT_TRUE(Yeroket::Sdf::Generated::ReadVoxelDocument(
        toggled.data(), toggled.size(), toggledView));
    EXPECT_EQ(toggledView.header.formatVersion, 2u)
        << "a v2 layer-state edit must not silently upgrade the authored format";

    EXPECT_FALSE(model.SetDocumentMaterials(7u, 0u, 50u, diagnostic));
    EXPECT_EQ(diagnostic.code, DocumentDiagnosticCode::InvalidDocumentMaterial);
    ASSERT_TRUE(model.SetDocumentMaterials(7u, 9u, 75u, diagnostic)) << diagnostic.message;
    EXPECT_EQ(model.FormatVersion(), 3u);
    EXPECT_EQ(model.MajorMaterialId(), 7u);
    EXPECT_EQ(model.MinorMaterialId(), 9u);
    EXPECT_EQ(model.MajorMaterialPercent(), 75u);

    Vixen::SVO::RecipeRegistry::RecipeEntry materialEntry;
    ASSERT_TRUE(model.FlattenToRecipeEntry(materialEntry, model.CaptureBakeSnapshot(), diagnostic))
        << diagnostic.message;
    // Legacy v3 fields remain document metadata. They do not add a typed output instruction;
    // authored v4 MaterialRef/Attach suffixes are the only layer material lowering seam.
    ASSERT_GE(materialEntry.bytecode.size(), 5u);
    EXPECT_NE(materialEntry.bytecode.back().opCode,
              static_cast<uint8_t>(Vixen::SVO::Recipe::SdfOpCode::Output));

    EXPECT_FALSE(model.AddReference("invalid", diagnostic));
    EXPECT_EQ(diagnostic.code, DocumentDiagnosticCode::InvalidReferenceId);
    EXPECT_FALSE(model.AddReference("test-pack:test:too-many-colons", diagnostic));
    EXPECT_EQ(diagnostic.code, DocumentDiagnosticCode::InvalidReferenceId);
    ASSERT_TRUE(model.AddReference(recipeId, diagnostic)) << diagnostic.message;
    EXPECT_FALSE(model.AddReference(recipeId, diagnostic));
    EXPECT_EQ(diagnostic.code, DocumentDiagnosticCode::DuplicateReference);

    Vixen::Editor::EditableDocumentLayer layer;
    ASSERT_TRUE(model.MakeRecipeReferenceLayer(recipeId, "Recipe test", layer, diagnostic))
        << diagnostic.message;
    ASSERT_EQ(layer.program.size(), 1u);
    EXPECT_EQ(layer.program.front().opCode,
              static_cast<uint8_t>(Vixen::SVO::Recipe::SdfOpCode::InvokeRecipe));
    EXPECT_FLOAT_EQ(layer.program.front().data[0], 0.0f);
    ASSERT_TRUE(model.PlaceNewPrimitive(layer, std::nullopt, diagnostic)) << diagnostic.message;
    ASSERT_TRUE(model.InsertLayer(model.LayerCount(), layer, diagnostic)) << diagnostic.message;
    const uint32_t referenceLayer = model.LayerCount() - 1u;
    std::string identified;
    ASSERT_TRUE(model.IsRecipeReferenceLayer(referenceLayer, &identified, diagnostic))
        << diagnostic.message;
    EXPECT_EQ(identified, recipeId);
    EXPECT_EQ(model.FormatVersion(), 4u);
    EXPECT_EQ(model.View().referenceCount, 1u);
    ASSERT_FALSE(model.RemoveReference(recipeId, diagnostic));
    EXPECT_EQ(diagnostic.code, DocumentDiagnosticCode::ReferenceInUse);

    Vixen::SVO::RecipeRegistry::RecipeEntry entry;
    ASSERT_TRUE(model.FlattenToRecipeEntry(
        entry, model.CaptureBakeSnapshot(),
        [&recipeId](const std::string& id, uint32_t& resolved) {
            if (id != recipeId) return false;
            resolved = 77u;
            return true;
        }, false, diagnostic)) << diagnostic.message;
    bool foundResolvedInvoke = false;
    for (const auto& instruction : entry.bytecode) {
        if (instruction.opCode ==
            static_cast<uint8_t>(Vixen::SVO::Recipe::SdfOpCode::InvokeRecipe) &&
            instruction.data[0] == 77.0f) {
            foundResolvedInvoke = true;
            break;
        }
    }
    EXPECT_TRUE(foundResolvedInvoke);

    ASSERT_TRUE(model.DeleteLayer(referenceLayer, nullptr, diagnostic)) << diagnostic.message;
    ASSERT_TRUE(model.RemoveReference(recipeId, diagnostic)) << diagnostic.message;
    EXPECT_TRUE(model.References().empty());
    EXPECT_EQ(model.FormatVersion(), 3u) << "material fields keep the authored feature version current";

    auto saved = MakeTempDocumentPath("vdc1-v4");
    ASSERT_TRUE(model.Save(saved.path, diagnostic)) << diagnostic.message;
    EditorDocumentModel reopened;
    ASSERT_TRUE(reopened.Load(saved.path, diagnostic)) << diagnostic.message;
    EXPECT_EQ(reopened.MajorMaterialId(), 7u);
    EXPECT_EQ(reopened.MinorMaterialId(), 9u);
    EXPECT_EQ(reopened.MajorMaterialPercent(), 75u);
    EXPECT_EQ(reopened.FormatVersion(), 3u);
}

TEST(EditorDocumentModelVdc1, LayerMaterialRoundTripsThroughTypedReferenceAndRestoresBytes) {
    const auto original = ReadFile(VXD_GOLDEN_PATH);
    ASSERT_FALSE(original.empty());

    EditorDocumentModel model;
    DocumentDiagnostic diagnostic;
    ASSERT_TRUE(model.Load(VXD_GOLDEN_PATH, diagnostic)) << diagnostic.message;
    std::vector<uint8_t> before;
    ASSERT_TRUE(model.Serialize(before, diagnostic)) << diagnostic.message;
    ASSERT_EQ(before, original);

    const uint32_t layerId = model.LayerId(0u);
    std::string material;
    ASSERT_TRUE(model.GetLayerMaterial(layerId, material, diagnostic)) << diagnostic.message;
    EXPECT_TRUE(material.empty());
    ASSERT_TRUE(model.SetLayerMaterial(layerId, "core:hull_metal_major", diagnostic))
        << diagnostic.message;
    ASSERT_TRUE(model.GetLayerMaterial(layerId, material, diagnostic)) << diagnostic.message;
    EXPECT_EQ(material, "core:hull_metal_major");

    Vixen::SVO::RecipeRegistry::RecipeEntry entry;
    ASSERT_TRUE(model.FlattenToRecipeEntry(
        entry, model.CaptureBakeSnapshot(), {},
        [](const std::string& id, uint32_t& resolved) {
            if (id != "core:hull_metal_major") return false;
            resolved = 5u;
            return true;
        }, false, diagnostic)) << diagnostic.message;
    bool foundMaterial = false;
    for (const auto& instruction : entry.bytecode) {
        if (instruction.opCode ==
                static_cast<uint8_t>(Vixen::SVO::Recipe::SdfOpCode::MaterialRef) &&
            instruction.data[0] == 5.0f) {
            foundMaterial = true;
            break;
        }
    }
    EXPECT_TRUE(foundMaterial);

    ASSERT_TRUE(model.ClearLayerMaterial(layerId, diagnostic)) << diagnostic.message;
    ASSERT_TRUE(model.Serialize(before, diagnostic)) << diagnostic.message;
    EXPECT_EQ(before, original) << "clearing the only material reference restores the exact document bytes";
}

TEST(EditorDocumentModelVdc1, DocumentDefaultMaterialPersistsAndFeedsFlattenOutput) {
    EditorDocumentModel model;
    DocumentDiagnostic diagnostic;
    ASSERT_TRUE(model.Load(VXD_GOLDEN_PATH, diagnostic)) << diagnostic.message;

    ASSERT_TRUE(model.SetDocumentDefaultMaterial("core:emissive_trim", diagnostic))
        << diagnostic.message;
    EXPECT_EQ(model.DocumentDefaultMaterial(), "core:emissive_trim");
    EXPECT_EQ(model.FormatVersion(), 5u);

    std::vector<uint8_t> savedBytes;
    ASSERT_TRUE(model.Serialize(savedBytes, diagnostic)) << diagnostic.message;
    Yeroket::Sdf::Generated::VoxelDocumentView savedView{};
    ASSERT_TRUE(Yeroket::Sdf::Generated::ReadVoxelDocument(
        savedBytes.data(), savedBytes.size(), savedView));
    EXPECT_EQ(savedView.header.formatVersion, 5u);
    EXPECT_EQ(savedView.defaultMaterialReference, 1u);
    EXPECT_EQ(savedView.header.minorMaterialId, 0u);
    EXPECT_EQ(savedView.header.majorWeightPercent, 0u);

    const auto path = MakeTempDocumentPath("document-default");
    ASSERT_TRUE(model.Save(path.path, diagnostic)) << diagnostic.message;
    EditorDocumentModel reopened;
    ASSERT_TRUE(reopened.Load(path.path, diagnostic)) << diagnostic.message;
    EXPECT_EQ(reopened.DocumentDefaultMaterial(), "core:emissive_trim");
    EXPECT_TRUE(reopened.IsMaterialReference("core:emissive_trim"));
    std::vector<uint8_t> reopenedBytes;
    ASSERT_TRUE(reopened.Serialize(reopenedBytes, diagnostic)) << diagnostic.message;
    EXPECT_EQ(reopenedBytes, savedBytes);

    uint32_t resolvedDefault = 0u;
    Vixen::SVO::RecipeRegistry::RecipeEntry entry;
    const auto materialResolver = [](const std::string& reference, uint32_t& materialId) {
        if (reference != "core:emissive_trim") return false;
        materialId = 8u;
        return true;
    };
    ASSERT_TRUE(reopened.FlattenToRecipeEntry(
        entry, reopened.CaptureBakeSnapshot(), EditorDocumentModel::RecipeReferenceResolver{},
        materialResolver, true, resolvedDefault, diagnostic)) << diagnostic.message;
    EXPECT_EQ(resolvedDefault, 8u);
    EXPECT_EQ(entry.defaultMaterialId, 8u);

    ASSERT_TRUE(reopened.SetDocumentDefaultMaterial({}, diagnostic)) << diagnostic.message;
    EXPECT_TRUE(reopened.DocumentDefaultMaterial().empty());
    EXPECT_FALSE(reopened.IsMaterialReference("core:emissive_trim"));
    std::vector<uint8_t> clearedBytes;
    ASSERT_TRUE(reopened.Serialize(clearedBytes, diagnostic)) << diagnostic.message;
    Yeroket::Sdf::Generated::VoxelDocumentView clearedView{};
    ASSERT_TRUE(Yeroket::Sdf::Generated::ReadVoxelDocument(
        clearedBytes.data(), clearedBytes.size(), clearedView));
    EXPECT_EQ(clearedView.header.formatVersion, 5u);
    EXPECT_EQ(clearedView.defaultMaterialReference, 0u);
}

TEST(EditorDocumentModelMaterialCarry, FlattenAndSimdUseTransparentAndDocumentDefault) {
    constexpr uint32_t kMaterialA = 5u;
    constexpr uint32_t kMaterialB = 8u;
    constexpr std::array<glm::vec3, 4> kFixedPoints = {
        glm::vec3{0.0f, 0.0f, 0.0f},
        glm::vec3{1.0f, 0.9f, 0.0f},
        glm::vec3{0.0f, 0.0f, 1.2f},
        glm::vec3{0.35f, 0.0f, 0.0f},
    };
    const auto materialResolver = [](const std::string& id, uint32_t& materialId) {
        if (id == "core:hull_metal_major") {
            materialId = kMaterialA;
            return true;
        }
        if (id == "core:emissive_trim") {
            materialId = kMaterialB;
            return true;
        }
        return false;
    };

    auto expectMaterialCase = [&](const char* name, EditorDocumentModel& model,
                                  uint32_t expectedDefault, uint32_t expectedMaterial) {
        Vixen::SVO::RecipeRegistry::RecipeEntry entry;
        uint32_t resolvedDefault = 0u;
        DocumentDiagnostic diagnostic;
        ASSERT_TRUE(model.FlattenToRecipeEntry(
            entry, model.CaptureBakeSnapshot(), {}, materialResolver, false,
            resolvedDefault, diagnostic))
            << name << ": " << diagnostic.message;
        ASSERT_EQ(resolvedDefault, expectedDefault) << name;
        ASSERT_EQ(entry.defaultMaterialId, expectedDefault) << name;

        Vixen::SVO::Recipe::LoweredRecipeProgram simd;
        std::string lowerError;
        ASSERT_TRUE(simd.Lower(
            entry.bytecode.data(), static_cast<uint32_t>(entry.bytecode.size()),
            entry.parameterValues, true, entry.DefaultMaterial(), lowerError))
            << name << ": " << lowerError;
        ASSERT_EQ(simd.OutputCount(), 2u) << name;
        const auto& distanceOutput = simd.OutputAt(0u);
        const auto& materialOutput = simd.OutputAt(1u);
        ASSERT_EQ(distanceOutput.channel, static_cast<uint32_t>(Vixen::SVO::SEM_SDF)) << name;
        ASSERT_EQ(materialOutput.channel, static_cast<uint32_t>(Vixen::SVO::SEM_MATERIAL_ID)) << name;
        ASSERT_TRUE(materialOutput.materialSidecar) << name;

        glm::vec3 positions[4] = {
            kFixedPoints[0], kFixedPoints[1], kFixedPoints[2], kFixedPoints[3],
        };
        float output[8]{};
        std::string evaluateError;
        ASSERT_TRUE(simd.EvaluateOutputSet4(
            positions, output, std::size(output), nullptr, &evaluateError))
            << name << ": " << evaluateError;
        for (std::size_t lane = 0; lane < kFixedPoints.size(); ++lane) {
            EXPECT_FLOAT_EQ(output[materialOutput.valueOffset * 4u + lane],
                            static_cast<float>(expectedMaterial))
                << name << " fixed point " << lane;
        }
    };

    EditorDocumentModel allUnmaterialedDefaultB;
    DocumentDiagnostic diagnostic;
    ASSERT_TRUE(allUnmaterialedDefaultB.Load(VXD_GOLDEN_PATH, diagnostic)) << diagnostic.message;
    for (uint32_t layer = 0u; layer < allUnmaterialedDefaultB.LayerCount(); ++layer) {
        ASSERT_TRUE(allUnmaterialedDefaultB.ClearLayerMaterial(
            allUnmaterialedDefaultB.LayerId(layer), diagnostic)) << diagnostic.message;
    }
    ASSERT_TRUE(allUnmaterialedDefaultB.SetDocumentDefaultMaterial(
        "core:emissive_trim", diagnostic)) << diagnostic.message;
    expectMaterialCase("a: no layer material, default B", allUnmaterialedDefaultB,
                       kMaterialB, kMaterialB);

    EditorDocumentModel allUnmaterialedNoDefault;
    ASSERT_TRUE(allUnmaterialedNoDefault.Load(VXD_GOLDEN_PATH, diagnostic)) << diagnostic.message;
    for (uint32_t layer = 0u; layer < allUnmaterialedNoDefault.LayerCount(); ++layer) {
        ASSERT_TRUE(allUnmaterialedNoDefault.ClearLayerMaterial(
            allUnmaterialedNoDefault.LayerId(layer), diagnostic)) << diagnostic.message;
    }
    expectMaterialCase("b: no layer material, no default", allUnmaterialedNoDefault,
                       0u, 0u);

    EditorDocumentModel baseAWithDefaultB;
    ASSERT_TRUE(baseAWithDefaultB.Load(VXD_GOLDEN_PATH, diagnostic)) << diagnostic.message;
    for (uint32_t layer = 0u; layer < baseAWithDefaultB.LayerCount(); ++layer) {
        ASSERT_TRUE(baseAWithDefaultB.ClearLayerMaterial(
            baseAWithDefaultB.LayerId(layer), diagnostic)) << diagnostic.message;
    }
    ASSERT_TRUE(baseAWithDefaultB.SetLayerMaterial(
        baseAWithDefaultB.LayerId(0u), "core:hull_metal_major", diagnostic))
        << diagnostic.message;
    ASSERT_TRUE(baseAWithDefaultB.SetDocumentDefaultMaterial(
        "core:emissive_trim", diagnostic)) << diagnostic.message;
    expectMaterialCase("c: base A, transparent bulge, default B", baseAWithDefaultB,
                       kMaterialB, kMaterialA);
    ASSERT_TRUE(baseAWithDefaultB.SetDocumentDefaultMaterial({}, diagnostic)) << diagnostic.message;
    expectMaterialCase("c-clear: base A, transparent bulge, no default", baseAWithDefaultB,
                       Vixen::SVO::kMaterialRefNone, kMaterialA);
}

TEST(EditorDocumentModelVdc1, UnresolvedReferencesAreLocatedAndCanBeSkippedForPreview) {
    const std::string recipeId = std::string("missing") + ":" + "recipe";
    EditorDocumentModel model;
    DocumentDiagnostic diagnostic;
    ASSERT_TRUE(model.Load(VXD_GOLDEN_PATH, diagnostic)) << diagnostic.message;
    ASSERT_TRUE(model.AddReference(recipeId, diagnostic)) << diagnostic.message;
    Vixen::Editor::EditableDocumentLayer layer;
    ASSERT_TRUE(model.MakeRecipeReferenceLayer(recipeId, "Missing recipe", layer, diagnostic));
    ASSERT_TRUE(model.InsertLayer(model.LayerCount(), layer, diagnostic));

    Vixen::SVO::RecipeRegistry::RecipeEntry entry;
    ASSERT_FALSE(model.FlattenToRecipeEntry(
        entry, model.CaptureBakeSnapshot(), {}, false, diagnostic));
    EXPECT_EQ(diagnostic.code, DocumentDiagnosticCode::FlattenError);
    EXPECT_NE(diagnostic.message.find("layer"), std::string::npos);

    ASSERT_TRUE(model.FlattenToRecipeEntry(
        entry, model.CaptureBakeSnapshot(), {}, true, diagnostic)) << diagnostic.message;
    EXPECT_EQ(diagnostic.code, DocumentDiagnosticCode::FlattenError);
    EXPECT_NE(diagnostic.message.find(recipeId), std::string::npos);
}

namespace {

std::ptrdiff_t CountOpcode(const std::vector<Vixen::SVO::Recipe::SdfInstruction>& program,
                           Vixen::SVO::Recipe::SdfOpCode opcode) {
    return std::count_if(program.begin(), program.end(), [opcode](const auto& instruction) {
        return static_cast<Vixen::SVO::Recipe::SdfOpCode>(instruction.opCode) == opcode;
    });
}

} // namespace

TEST(EditorDocumentModelPlan, RivetDocumentKeepsTheExpandedCopiesBesideTheField) {
    using Vixen::SVO::Recipe::SdfOpCode;
    EditorDocumentModel model;
    DocumentDiagnostic diagnostic;
    ASSERT_TRUE(model.Load(VXD_RIVET_PLAN_PATH, diagnostic)) << diagnostic.message;

    Vixen::SVO::RecipeRegistry::RecipeEntry entry;
    ASSERT_TRUE(model.FlattenToRecipeEntry(entry, diagnostic)) << diagnostic.message;
    EXPECT_EQ(entry.planLayerOp, 1u);
    ASSERT_EQ(entry.bytecode.size(), 1u);
    EXPECT_EQ(entry.bytecode.front().opCode, static_cast<uint8_t>(SdfOpCode::RoundedBox));

    EXPECT_GT(CountOpcode(entry.planProgram, SdfOpCode::Cylinder), 0);
    EXPECT_EQ(CountOpcode(entry.planProgram, SdfOpCode::SampleSurface), 0);
    EXPECT_EQ(CountOpcode(entry.planProgram, SdfOpCode::Instance), 0);
}

TEST(EditorDocumentModelLayerPorts, LegacyBytesStayStableUntilAFeatureIsUsed) {
    const auto original = ReadFile(VXD_GOLDEN_PATH);
    ASSERT_FALSE(original.empty());
    EditorDocumentModel model;
    DocumentDiagnostic diagnostic;
    ASSERT_TRUE(model.Load(VXD_GOLDEN_PATH, diagnostic)) << diagnostic.message;
    ASSERT_FALSE(model.UsesLayerPorts());
    std::vector<std::uint8_t> saved;
    ASSERT_TRUE(model.Serialize(saved, diagnostic)) << diagnostic.message;
    EXPECT_EQ(saved, original);
    ASSERT_GE(model.LayerCount(), 2u);
    EXPECT_EQ(model.LayerId(0u), 1u);
    EXPECT_EQ(model.LayerId(1u), 2u);
}

TEST(EditorDocumentModelLayerPorts, WiresUseStableIdsAndRefuseUpwardReorder) {
    EditorDocumentModel model;
    DocumentDiagnostic diagnostic;
    ASSERT_TRUE(model.Load(VXD_GOLDEN_PATH, diagnostic)) << diagnostic.message;
    ASSERT_GE(model.LayerCount(), 2u);
    const uint32_t sourceId = model.LayerId(0u);
    const uint32_t readerId = model.LayerId(1u);
    const uint8_t ordinaryOp = model.View().layers[0].header->op;
    ASSERT_TRUE(model.SetLayerProvide(sourceId, true, diagnostic)) << diagnostic.message;
    ASSERT_TRUE(model.SetLayerProvide(sourceId, false, diagnostic)) << diagnostic.message;
    EXPECT_EQ(model.View().layers[0].header->op, ordinaryOp);
    ASSERT_TRUE(model.SetLayerProvide(sourceId, true, diagnostic)) << diagnostic.message;
    ASSERT_TRUE(model.AddWire(readerId, "field", sourceId, "field", diagnostic)) << diagnostic.message;
    ASSERT_EQ(model.FormatVersion(), 5u);
    ASSERT_EQ(model.Wires().size(), 1u);
    EXPECT_EQ(model.Wires().front().readerLayerId, readerId);
    EXPECT_EQ(model.Wires().front().sourceLayerId, sourceId);

    const uint64_t revision = model.Revision();
    ASSERT_FALSE(model.MoveLayer(1u, 0u, diagnostic));
    EXPECT_EQ(diagnostic.code, DocumentDiagnosticCode::LayerDependencyOrder);
    EXPECT_EQ(model.Revision(), revision);

    ASSERT_TRUE(model.SetLayerEnabled(0u, false, diagnostic)) << diagnostic.message;
    const auto warnings = model.LayerWarnings(readerId);
    ASSERT_EQ(warnings.size(), 1u);
    EXPECT_NE(warnings.front().find("using default"), std::string::npos);
    std::vector<std::uint8_t> fallbackFlatten;
    ASSERT_TRUE(model.Flatten(fallbackFlatten, diagnostic)) << diagnostic.message;

    const auto path = MakeTempDocumentPath("vdc1-v5-wires");
    ASSERT_TRUE(model.Save(path.path, diagnostic)) << diagnostic.message;
    EditorDocumentModel reopened;
    ASSERT_TRUE(reopened.Load(path.path, diagnostic)) << diagnostic.message;
    EXPECT_EQ(reopened.FormatVersion(), 5u);
    EXPECT_EQ(reopened.LayerId(0u), sourceId);
    EXPECT_EQ(reopened.LayerId(1u), readerId);
    ASSERT_EQ(reopened.Wires().size(), 1u);
    EXPECT_EQ(reopened.Wires().front().readerLayerId, readerId);
    ASSERT_TRUE(reopened.RemoveWire(readerId, "field", diagnostic)) << diagnostic.message;
    EXPECT_TRUE(reopened.Wires().empty());
    ASSERT_TRUE(reopened.AddWire(readerId, "field", sourceId, "field", diagnostic)) << diagnostic.message;

    const uint64_t soloRevision = reopened.Revision();
    ASSERT_TRUE(reopened.SetSoloLayer(readerId, diagnostic)) << diagnostic.message;
    EXPECT_EQ(reopened.Revision(), soloRevision);
    EXPECT_TRUE(reopened.SoloLayerId().has_value());
    reopened.ClearSoloLayer();
    EXPECT_FALSE(reopened.SoloLayerId().has_value());

    Vixen::Editor::EditableDocumentLayer removed;
    ASSERT_FALSE(reopened.DeleteLayer(0u, nullptr, diagnostic)) << "the other layer reads it";
    ASSERT_TRUE(reopened.DeleteLayer(1u, &removed, diagnostic)) << diagnostic.message;
    EXPECT_EQ(removed.id, readerId);
    EXPECT_TRUE(reopened.Wires().empty()) << "a link goes with the layer that reads through it";
    ASSERT_TRUE(reopened.DeleteLayer(0u, &removed, diagnostic)) << diagnostic.message;
    EXPECT_EQ(removed.id, sourceId);
}

TEST(EditorDocumentModelLayerPorts, TypedAndCapacityDiagnosticsAreGeneratedAndLocated) {
    EditorDocumentModel model;
    DocumentDiagnostic diagnostic;
    ASSERT_TRUE(model.Load(VXD_GOLDEN_PATH, diagnostic)) << diagnostic.message;
    ASSERT_GE(model.LayerCount(), 2u);
    const uint32_t sourceId = model.LayerId(0u);
    const uint32_t readerId = model.LayerId(1u);

    EXPECT_FALSE(model.AddWire(readerId, "radius", sourceId, "field", diagnostic));
    EXPECT_EQ(diagnostic.code, DocumentDiagnosticCode::WireTypeMismatch);
    EXPECT_NE(diagnostic.message.find("radius"), std::string::npos);
    EXPECT_FALSE(model.RemoveWire(readerId, "missing", diagnostic));
    EXPECT_EQ(diagnostic.code, DocumentDiagnosticCode::WireNotFound);

    for (uint32_t i = 0; i < 64u; ++i) {
        ASSERT_TRUE(model.AddWire(readerId, "input" + std::to_string(i), sourceId,
                                  "port" + std::to_string(i), diagnostic)) << diagnostic.message;
    }
    EXPECT_EQ(model.Wires().size(), 64u);
    EXPECT_FALSE(model.AddWire(readerId, "input64", sourceId, "port64", diagnostic));
    EXPECT_EQ(diagnostic.code, DocumentDiagnosticCode::WireCapacityExceeded);
}

TEST(EditorDocumentModelLayerPorts, RemovingAReadPortNodeRemovesItsWire) {
    EditorDocumentModel model;
    DocumentDiagnostic diagnostic;
    ASSERT_TRUE(model.Load(VXD_GOLDEN_PATH, diagnostic)) << diagnostic.message;
    ASSERT_GE(model.LayerCount(), 2u);
    const uint32_t sourceId = model.LayerId(0u);
    const uint32_t readerId = model.LayerId(1u);
    ASSERT_TRUE(model.SetLayerProvide(sourceId, true, diagnostic)) << diagnostic.message;

    ASSERT_TRUE(model.InsertPortRead(readerId, 0u, model.LayerName(0u) + ".field", diagnostic))
        << diagnostic.message;
    ASSERT_EQ(model.Wires().size(), 1u);
    const auto* graph = model.GetLayerGraph(1u, diagnostic);
    ASSERT_NE(graph, nullptr);
    ASSERT_FALSE(graph->raw);
    ASSERT_GE(graph->view.nodeCount, 1u);
    uint32_t readNode = graph->view.nodeCount;
    for (uint32_t i = 0u; i < graph->view.nodeCount; ++i) {
        if (graph->view.nodes[i].opcodeInfo->opcode ==
            static_cast<uint8_t>(Vixen::SVO::Recipe::SdfOpCode::ReadPort)) {
            readNode = i;
            break;
        }
    }
    ASSERT_LT(readNode, graph->view.nodeCount);
    Vixen::SVO::RecipeRegistry::RecipeEntry flattened;
    ASSERT_TRUE(model.FlattenToRecipeEntry(flattened, diagnostic)) << diagnostic.message;
    ASSERT_TRUE(model.RemoveNode(1u, readNode, diagnostic)) << diagnostic.message;
    EXPECT_TRUE(model.Wires().empty());
    flattened = {};
    ASSERT_TRUE(model.FlattenToRecipeEntry(flattened, diagnostic)) << diagnostic.message;
}

namespace {

uint32_t AddBarePrimitive(EditorDocumentModel& model,
                          Vixen::SVO::Recipe::SdfOpCode opcode,
                          const char* name,
                          DocumentDiagnostic& diagnostic) {
    Vixen::Editor::EditableDocumentLayer layer;
    EXPECT_TRUE(EditorDocumentModel::MakePrimitiveLayer(opcode, name, layer, diagnostic))
        << diagnostic.message;
    const uint32_t index = model.LayerCount();
    EXPECT_TRUE(model.InsertLayer(index, layer, diagnostic)) << diagnostic.message;
    return index;
}

TEST(EditorDocumentModelParameters, SparseEighthInputSurvivesSaveReopenAndExport) {
    using Vixen::SVO::Recipe::SdfOpCode;
    EditorDocumentModel model;
    DocumentDiagnostic diagnostic;
    ASSERT_TRUE(model.Load(VXD_GOLDEN_PATH, diagnostic)) << diagnostic.message;
    Vixen::Editor::DocumentParameter input;
    constexpr uint32_t index = 7u;
    constexpr uint32_t slot = 32u;  // Previously aliased slot zero in the generated reader's mask.
    for (uint32_t i = 1u; i <= index; ++i) {
        ASSERT_TRUE(model.MakeParameter("input" + std::to_string(i), input, diagnostic)) << diagnostic.message;
        if (i == index) input.header.slot = slot;
        ASSERT_TRUE(model.InsertParameter(i, input, diagnostic)) << diagnostic.message;
    }
    const auto layer = AddBarePrimitive(model, SdfOpCode::Sphere, "tank", diagnostic);
    std::vector<Vixen::SVO::Recipe::SdfInstruction> grown;
    ASSERT_TRUE(model.MakeGrownProgram(layer, 0u, index, grown, diagnostic)) << diagnostic.message;
    ASSERT_TRUE(model.SetLayerProgram(layer, grown, diagnostic)) << diagnostic.message;
    ASSERT_TRUE(model.SetParameterValue(index, 4.25f, diagnostic)) << diagnostic.message;
    auto saved = MakeTempDocumentPath("sparse-parameter");
    ASSERT_TRUE(model.Save(saved.path, diagnostic)) << diagnostic.message;
    EditorDocumentModel reopened;
    ASSERT_TRUE(reopened.Load(saved.path, diagnostic)) << diagnostic.message;
    EXPECT_EQ(reopened.ParameterSlot(index), slot);
    auto snapshot = reopened.CaptureBakeSnapshot();
    ASSERT_EQ(snapshot.parameterValues.size(), slot + 1u);
    EXPECT_FLOAT_EQ(snapshot.parameterValues[0], 0.6f);
    EXPECT_FLOAT_EQ(snapshot.parameterValues[index], 0.f);
    EXPECT_FLOAT_EQ(snapshot.parameterValues[slot], 4.25f);
    Vixen::SVO::RecipeRegistry::RecipeEntry entry;
    ASSERT_TRUE(reopened.FlattenToRecipeEntry(entry, snapshot, diagnostic)) << diagnostic.message;
    EXPECT_EQ(entry.parameterValues, snapshot.parameterValues);
    ASSERT_TRUE(Vixen::Editor::WriteOutParameterReads(entry, diagnostic)) << diagnostic.message;
    EXPECT_TRUE(std::any_of(entry.bytecode.begin(), entry.bytecode.end(), [](const auto& op) {
        return op.opCode == static_cast<uint8_t>(SdfOpCode::PushParam) && op.data[0] == 4.25f;
    }));
}

// Two spheres of radius 0 that grow by one input: one value edit makes both as large, and no instruction changes, so
// nothing is compiled.
TEST(EditorDocumentModelParameters, OneInputDrivesTheSizeOfSeveralLayers) {
    using Vixen::SVO::Recipe::SdfOpCode;
    EditorDocumentModel model;
    DocumentDiagnostic diagnostic;
    ASSERT_TRUE(model.Load(VXD_GOLDEN_PATH, diagnostic)) << diagnostic.message;
    Vixen::Editor::DocumentParameter radius;
    ASSERT_TRUE(model.MakeParameter("tank_radius", radius, diagnostic)) << diagnostic.message;
    ASSERT_TRUE(model.InsertParameter(1u, radius, diagnostic)) << diagnostic.message;
    std::vector<uint32_t> tanks;
    std::vector<Vixen::SVO::Recipe::SdfInstruction> grown;
    for (const char* name : {"tank left", "tank right"}) {
        tanks.push_back(AddBarePrimitive(model, SdfOpCode::Sphere, name, diagnostic));
        ASSERT_TRUE(model.MakeGrownProgram(tanks.back(), 0u, 1u, grown, diagnostic)) << diagnostic.message;
        ASSERT_TRUE(model.SetLayerProgram(tanks.back(), grown, diagnostic)) << diagnostic.message;
        const auto& layer = model.View().layers[tanks.back()];
        ASSERT_EQ(layer.header->instructionCount, 3u);
        EXPECT_EQ(layer.instructions[1].opCode, static_cast<uint8_t>(SdfOpCode::ReadParam));
        EXPECT_EQ(layer.instructions[1].data[0], static_cast<float>(model.ParameterSlot(1u)));
    }
    EXPECT_FALSE(model.CanDeleteParameter(1u, diagnostic)) << "two layers read it";
    EXPECT_FALSE(model.MakeGrownProgram(tanks.back(), 1u, 1u, grown, diagnostic)) << "the read itself has no shape";

    Vixen::SVO::RecipeRegistry::RecipeEntry before, after;
    ASSERT_TRUE(model.FlattenToRecipeEntry(before, model.CaptureBakeSnapshot(), diagnostic)) << diagnostic.message;
    ASSERT_TRUE(model.SetParameterValue(1u, 4.0f, diagnostic)) << diagnostic.message;
    ASSERT_TRUE(model.FlattenToRecipeEntry(after, model.CaptureBakeSnapshot(), diagnostic)) << diagnostic.message;
    ASSERT_EQ(before.bytecode.size(), after.bytecode.size());
    EXPECT_EQ(std::memcmp(before.bytecode.data(), after.bytecode.data(),
                          before.bytecode.size() * sizeof(before.bytecode[0])), 0);
    EXPECT_FLOAT_EQ(after.parameterValues[model.ParameterSlot(1u)], 4.0f);
}

// A distance and a plain number have the same type, so the type of a value does not say whether it can grow.
TEST(EditorDocumentModelParameters, OnlyANodeWithAShapeCanGrowByAnInput) {
    using Vixen::SVO::Recipe::SdfOpCode;
    EditorDocumentModel model;
    DocumentDiagnostic diagnostic;
    ASSERT_TRUE(model.Load(VXD_GOLDEN_PATH, diagnostic)) << diagnostic.message;
    const uint32_t layer = AddBarePrimitive(model, SdfOpCode::Sphere, "tank", diagnostic);
    using Nodes = std::vector<std::pair<SdfOpCode, bool>>;
    for (const Nodes& nodes : {
             Nodes{{SdfOpCode::Sphere, true}, {SdfOpCode::Elongate, false}, {SdfOpCode::Sphere, true},
                   {SdfOpCode::RestorePos, true}, {SdfOpCode::Union, true}},
             Nodes{{SdfOpCode::Sphere, true}, {SdfOpCode::ReadParam, false}, {SdfOpCode::MathSub, true}},
             Nodes{{SdfOpCode::Sphere, true}, {SdfOpCode::ReadParam, false}, {SdfOpCode::ReadParam, false},
                   {SdfOpCode::MathMul, false}, {SdfOpCode::MathSub, true}}}) {
        std::vector<Vixen::SVO::Recipe::SdfInstruction> program(nodes.size()), grown;
        for (size_t node = 0; node < nodes.size(); ++node) {
            Vixen::SVO::Recipe::SdfGraphDefaultInstruction(static_cast<uint8_t>(nodes[node].first), program[node]);
            if (nodes[node].first != SdfOpCode::ReadParam) continue;
            program[node].paramMask = 1u;
            program[node].data[0] = static_cast<float>(model.ParameterSlot(0u));
        }
        ASSERT_TRUE(model.SetLayerProgram(layer, program, diagnostic)) << diagnostic.message;
        for (uint32_t node = 0; node < nodes.size(); ++node)
            EXPECT_EQ(model.MakeGrownProgram(layer, node, 0u, grown, diagnostic), nodes[node].second)
                << "node " << node << " of " << nodes.size() << ", op " << static_cast<int>(nodes[node].first);
    }
}

uint32_t FindGraphNode(const EditorDocumentModel& model, uint32_t layerIndex,
                       Vixen::SVO::Recipe::SdfOpCode opcode,
                       DocumentDiagnostic& diagnostic) {
    const auto* graph = model.GetLayerGraph(layerIndex, diagnostic);
    EXPECT_NE(graph, nullptr) << diagnostic.message;
    if (graph == nullptr) return 0u;
    for (uint32_t node = 0u; node < graph->view.nodeCount; ++node) {
        if (graph->view.nodes[node].opcode == static_cast<uint8_t>(opcode)) return node;
    }
    ADD_FAILURE() << "missing graph node " << static_cast<unsigned>(opcode)
                  << " in layer " << layerIndex;
    return 0u;
}

} // namespace

namespace {

// Three layers: the first one is read by the other two. Each reader has its own link in the document's table.
void MakeTwoReaders(EditorDocumentModel& model, DocumentDiagnostic& diagnostic) {
    using Vixen::SVO::Recipe::SdfOpCode;
    ASSERT_TRUE(model.Load(VXD_GOLDEN_PATH, diagnostic)) << diagnostic.message;
    while (model.LayerCount() > 1u)
        ASSERT_TRUE(model.DeleteLayer(model.LayerCount() - 1u, nullptr, diagnostic)) << diagnostic.message;
    ASSERT_TRUE(model.SetLayerProvide(model.LayerId(0u), true, diagnostic)) << diagnostic.message;
    for (const char* name : {"first", "second"}) {
        const uint32_t reader = AddBarePrimitive(model, SdfOpCode::Sphere, name, diagnostic);
        ASSERT_TRUE(model.InsertPortRead(model.LayerId(reader), 0u, model.LayerName(0u) + ".field", diagnostic))
            << diagnostic.message;
    }
    ASSERT_EQ(model.Wires().size(), 2u);
}

} // namespace

TEST(EditorDocumentModelLayerPorts, DeletingAReaderLeavesTheOtherReadersLinked) {
    EditorDocumentModel model;
    DocumentDiagnostic diagnostic;
    ASSERT_NO_FATAL_FAILURE(MakeTwoReaders(model, diagnostic));

    std::vector<std::uint8_t> before, after;
    ASSERT_TRUE(model.Serialize(before, diagnostic)) << diagnostic.message;
    Vixen::Editor::LayerSnapshot removed;
    ASSERT_TRUE(model.GetLayerSnapshot(1u, removed, diagnostic)) << diagnostic.message;
    ASSERT_TRUE(model.DeleteLayer(1u, nullptr, diagnostic)) << diagnostic.message;

    ASSERT_EQ(model.Wires().size(), 1u);
    EXPECT_EQ(model.Wires().front().readerLayerId, model.LayerId(1u));
    Vixen::SVO::RecipeRegistry::RecipeEntry flattened;
    EXPECT_TRUE(model.FlattenToRecipeEntry(flattened, diagnostic)) << diagnostic.message;

    ASSERT_TRUE(model.InsertLayer(removed, diagnostic)) << diagnostic.message;
    ASSERT_TRUE(model.Serialize(after, diagnostic)) << diagnostic.message;
    EXPECT_EQ(after, before);
}

TEST(EditorDocumentModelUnsaved, ALayerThatIsAddedAndTakenOutAgainDoesNotCount) {
    EditorDocumentModel model;
    DocumentDiagnostic diagnostic;
    ASSERT_NO_FATAL_FAILURE(MakeTwoReaders(model, diagnostic));
    model.MarkSaved();

    const uint32_t added = AddBarePrimitive(model, Vixen::SVO::Recipe::SdfOpCode::Box, "added", diagnostic);
    EXPECT_TRUE(model.HasUnsavedChanges());
    ASSERT_TRUE(model.DeleteLayer(added, nullptr, diagnostic)) << diagnostic.message;
    EXPECT_FALSE(model.HasUnsavedChanges());
}

TEST(EditorDocumentModelOperations, ADuplicateIsItsOwnLayerDirectlyAboveTheOriginal) {
    EditorDocumentModel model;
    DocumentDiagnostic diagnostic;
    ASSERT_NO_FATAL_FAILURE(MakeTwoReaders(model, diagnostic));
    ASSERT_TRUE(model.SetLayerBlendRadius(1u, 2.0f, diagnostic)) << diagnostic.message;
    std::vector<std::uint8_t> before, after;
    ASSERT_TRUE(model.Serialize(before, diagnostic)) << diagnostic.message;

    for (const char* name : {"first 2", "first 3"}) {
        Vixen::Editor::LayerSnapshot copy;
        ASSERT_TRUE(model.MakeDuplicate(1u, copy, diagnostic)) << diagnostic.message;
        ASSERT_TRUE(model.InsertLayer(copy, diagnostic)) << diagnostic.message;
        EXPECT_EQ(model.LayerName(2u), name);
    }
    ASSERT_EQ(model.LayerCount(), 5u);
    ASSERT_EQ(model.Wires().size(), 4u);
    EXPECT_EQ(model.LayerName(1u), "first");
    EXPECT_EQ(model.LayerName(4u), "second");
    Vixen::Editor::EditableDocumentLayer copied;
    ASSERT_TRUE(model.GetLayer(2u, copied, diagnostic)) << diagnostic.message;
    EXPECT_FLOAT_EQ(copied.blendRadius, 2.0f);
    ASSERT_FALSE(copied.program.empty());
    const auto wire = static_cast<size_t>(copied.program.front().data[0]);
    ASSERT_LT(wire, model.Wires().size());
    EXPECT_EQ(model.Wires()[wire].readerLayerId, copied.id);
    Vixen::SVO::RecipeRegistry::RecipeEntry flattened;
    EXPECT_TRUE(model.FlattenToRecipeEntry(flattened, diagnostic)) << diagnostic.message;

    ASSERT_TRUE(model.DeleteLayer(2u, nullptr, diagnostic)) << diagnostic.message;
    ASSERT_TRUE(model.DeleteLayer(2u, nullptr, diagnostic)) << diagnostic.message;
    ASSERT_TRUE(model.Serialize(after, diagnostic)) << diagnostic.message;
    EXPECT_EQ(after, before);
}

TEST(EditorDocumentModelLayerPorts, ALayerThatOthersReadIsNotDeleted) {
    EditorDocumentModel model;
    DocumentDiagnostic diagnostic;
    ASSERT_NO_FATAL_FAILURE(MakeTwoReaders(model, diagnostic));
    const uint64_t revision = model.Revision();

    EXPECT_FALSE(model.DeleteLayer(0u, nullptr, diagnostic));

    EXPECT_NE(diagnostic.message.find("first"), std::string::npos) << diagnostic.message;
    EXPECT_EQ(model.Revision(), revision);
    EXPECT_EQ(model.Wires().size(), 2u);
}

TEST(EditorDocumentModelServices, RivetPlateOpensWithMissingAnalysisAndPlanServices) {
    using Vixen::SVO::Recipe::RecipeServiceApis;
    using Vixen::SVO::Recipe::SdfInstruction;
    using Vixen::SVO::Recipe::SdfOpCode;

    RecipeServiceApis unavailable{};
    EditorDocumentModel model(&unavailable);
    DocumentDiagnostic diagnostic;
    ASSERT_TRUE(model.Load(VXD_GOLDEN_PATH, diagnostic)) << diagnostic.message;
    while (model.LayerCount() != 0u) {
        ASSERT_TRUE(model.DeleteLayer(model.LayerCount() - 1u, nullptr, diagnostic))
            << diagnostic.message;
    }

    const uint32_t hull = AddBarePrimitive(model, SdfOpCode::RoundedBox, "hull", diagnostic);
    const uint32_t spots = AddBarePrimitive(model, SdfOpCode::Sphere, "spots", diagnostic);
    ASSERT_TRUE(model.InsertPortRead(model.LayerId(spots), 0u,
                                     model.LayerName(hull) + ".field", diagnostic))
        << diagnostic.message;
    ASSERT_TRUE(model.InsertNodeAfter(spots, 0u, "SampleSurface", diagnostic))
        << diagnostic.message;
    const uint32_t sampleNode = FindGraphNode(model, spots, SdfOpCode::SampleSurface, diagnostic);
    ASSERT_TRUE(model.SetNodeArgument(spots, sampleNode, "count",
                                      {12.0f, 0.0f, 0.0f, 0.0f}, diagnostic))
        << diagnostic.message;
    ASSERT_TRUE(model.SetLayerProvide(model.LayerId(spots), true, diagnostic)) << diagnostic.message;
    ASSERT_TRUE(model.AddWire(model.LayerId(spots), "surface", model.LayerId(hull), "field",
                              diagnostic)) << diagnostic.message;

    const uint32_t rivet = AddBarePrimitive(model, SdfOpCode::Cylinder, "rivet", diagnostic);
    ASSERT_TRUE(model.SetLayerProvide(model.LayerId(rivet), true, diagnostic)) << diagnostic.message;
    const uint32_t rivets = AddBarePrimitive(model, SdfOpCode::Sphere, "rivets", diagnostic);
    SdfInstruction instance{};
    instance.opCode = static_cast<uint8_t>(SdfOpCode::Instance);
    ASSERT_TRUE(model.SetLayerProgram(rivets, {instance}, diagnostic)) << diagnostic.message;
    ASSERT_TRUE(model.SetLayerOp(rivets, 1u, diagnostic)) << diagnostic.message;
    ASSERT_TRUE(model.AddWire(model.LayerId(rivets), "at", model.LayerId(spots), "points",
                              diagnostic)) << diagnostic.message;
    ASSERT_TRUE(model.AddWire(model.LayerId(rivets), "element", model.LayerId(rivet), "field",
                              diagnostic)) << diagnostic.message;

    const auto setState = model.GetLayerSetState(spots);
    EXPECT_TRUE(setState.producer);
    EXPECT_EQ(setState.status, "set points unavailable");
    EXPECT_NE(setState.diagnostic.find("kernel analysis and plan services are unavailable"),
              std::string::npos);
    EXPECT_NE(setState.diagnostic.find("set layers show no points"), std::string::npos);
    EXPECT_NE(setState.diagnostic.find("rebuild the pinned kernel provider"), std::string::npos);

    std::array<float, 3> center{};
    float radius = 0.0f;
    model.DerivePreviewBounds(center, radius);
    EXPECT_TRUE(std::isfinite(radius));
    EXPECT_GT(radius, 0.0f);

    Vixen::SVO::RecipeRegistry::RecipeEntry entry;
    EXPECT_FALSE(model.FlattenToRecipeEntry(entry, diagnostic));
    EXPECT_NE(diagnostic.message.find("kernel analysis and plan services are unavailable"),
              std::string::npos);
}

namespace {

// A ball at the origin and, away from it, twelve small balls on a sphere of radius 2 around (10, 0, 0). The sphere only
// gives the surface and is not drawn itself.
void MakeSetBesideTheBody(EditorDocumentModel& model, DocumentDiagnostic& diagnostic) {
    using Vixen::SVO::Recipe::SdfOpCode;
    ASSERT_TRUE(model.Load(VXD_GOLDEN_PATH, diagnostic)) << diagnostic.message;
    while (model.LayerCount() != 0u)
        ASSERT_TRUE(model.DeleteLayer(model.LayerCount() - 1u, nullptr, diagnostic)) << diagnostic.message;
    const auto addBall = [&](const char* name, const std::array<float, 4>& center, float radius) {
        const uint32_t layer = AddBarePrimitive(model, SdfOpCode::Sphere, name, diagnostic);
        EXPECT_TRUE(model.SetNodeArgument(layer, 0u, "center", center, diagnostic)) << diagnostic.message;
        EXPECT_TRUE(model.SetNodeArgument(layer, 0u, "radius", {radius, 0.0f, 0.0f, 0.0f}, diagnostic))
            << diagnostic.message;
        return layer;
    };
    addBall("body", {0.0f, 0.0f, 0.0f, 0.0f}, 1.0f);
    const uint32_t pad = addBall("pad", {10.0f, 0.0f, 0.0f, 0.0f}, 2.0f);
    const uint32_t stud = addBall("stud", {0.0f, 0.0f, 0.0f, 0.0f}, 0.25f);
    ASSERT_TRUE(model.SetLayerProvide(model.LayerId(pad), true, diagnostic)) << diagnostic.message;
    ASSERT_TRUE(model.SetLayerProvide(model.LayerId(stud), true, diagnostic)) << diagnostic.message;

    const uint32_t spots = AddBarePrimitive(model, SdfOpCode::Sphere, "spots", diagnostic);
    ASSERT_TRUE(model.InsertPortRead(model.LayerId(spots), 0u, "pad.field", diagnostic)) << diagnostic.message;
    ASSERT_TRUE(model.InsertNodeAfter(spots, 0u, "SampleSurface", diagnostic)) << diagnostic.message;
    const uint32_t sample = FindGraphNode(model, spots, SdfOpCode::SampleSurface, diagnostic);
    ASSERT_TRUE(model.SetNodeArgument(spots, sample, "count", {12.0f, 0.0f, 0.0f, 0.0f}, diagnostic))
        << diagnostic.message;
    ASSERT_TRUE(model.SetLayerProvide(model.LayerId(spots), true, diagnostic)) << diagnostic.message;
    ASSERT_TRUE(model.AddWire(model.LayerId(spots), "surface", model.LayerId(pad), "field", diagnostic))
        << diagnostic.message;

    const uint32_t studs = AddBarePrimitive(model, SdfOpCode::Sphere, "studs", diagnostic);
    Vixen::SVO::Recipe::SdfInstruction instance{};
    instance.opCode = static_cast<uint8_t>(SdfOpCode::Instance);
    instance.data[4] = 1.0f;
    ASSERT_TRUE(model.SetLayerProgram(studs, {instance}, diagnostic)) << diagnostic.message;
    ASSERT_TRUE(model.AddWire(model.LayerId(studs), "at", model.LayerId(spots), "points", diagnostic))
        << diagnostic.message;
    ASSERT_TRUE(model.AddWire(model.LayerId(studs), "element", model.LayerId(stud), "field", diagnostic))
        << diagnostic.message;
}

// Where the renderer's tape puts the copies.
std::vector<glm::vec3> DrawnCopies(const Vixen::SVO::RecipeRegistry::RecipeEntry& entry) {
    const auto tape = Vixen::SVO::Recipe::RecipeGpuTape(entry);
    EXPECT_EQ(tape.status, YK_RECIPE_GPU_OK) << tape.diagnostic;
    std::vector<glm::vec3> copies;
    for (const auto& record : tape.instructions) {
        Vixen::SVO::Recipe::SdfInstruction instruction{};
        static_assert(sizeof(record) == sizeof(instruction));
        std::memcpy(&instruction, &record, sizeof(instruction));
        if (static_cast<Vixen::SVO::Recipe::SdfOpCode>(instruction.opCode) != Vixen::SVO::Recipe::SdfOpCode::Transform)
            continue;
        copies.emplace_back(instruction.data[0], instruction.data[1], instruction.data[2]);
    }
    return copies;
}

} // namespace

TEST(EditorDocumentModelSets, CopiesAreDrawnOnTheSurfaceTheSetIsLinkedTo) {
    EditorDocumentModel model;
    DocumentDiagnostic diagnostic;
    ASSERT_NO_FATAL_FAILURE(MakeSetBesideTheBody(model, diagnostic));
    Vixen::SVO::RecipeRegistry::RecipeEntry entry;
    ASSERT_TRUE(model.FlattenToRecipeEntry(entry, diagnostic)) << diagnostic.message;
    std::array<float, 3> center{};
    model.DeriveBoundsOf(entry, center, entry.boundRadius);
    entry.boundCenter = {center[0], center[1], center[2]};

    const auto copies = DrawnCopies(entry);

    ASSERT_EQ(copies.size(), 12u);
    for (const glm::vec3& copy : copies)
        EXPECT_NEAR(glm::length(copy - glm::vec3(10.0f, 0.0f, 0.0f)), 2.0f, 1e-3f)
            << copy.x << ", " << copy.y << ", " << copy.z;
}

TEST(EditorDocumentModelSets, NoCopyIsOutsideWhatTheRendererMarches) {
    EditorDocumentModel model;
    DocumentDiagnostic diagnostic;
    ASSERT_NO_FATAL_FAILURE(MakeSetBesideTheBody(model, diagnostic));
    Vixen::SVO::RecipeRegistry::RecipeEntry entry;
    ASSERT_TRUE(model.FlattenToRecipeEntry(entry, diagnostic)) << diagnostic.message;
    const auto copies = DrawnCopies(entry);
    ASSERT_EQ(copies.size(), 12u);

    Vixen::SVO::Recipe::RecipeRegistrationOptions options;
    options.preferDerivedBound = true;
    const auto analysis = Vixen::SVO::Recipe::AnalyzeRecipeRegistration(entry, 64.0f, 0.9f, 64u, 16u, options);

    ASSERT_EQ(analysis.status, YK_RECIPE_ANALYSIS_OK) << analysis.diagnostic;
    for (const glm::vec3& copy : copies) {
        EXPECT_LE(glm::length(copy - entry.boundCenter) + 0.25f, entry.boundRadius + 1e-3f)
            << copy.x << ", " << copy.y << ", " << copy.z << " is outside the bound";
        if (entry.occupancyGridDim == 0u) continue;
        // A cell holds how far every point in it is from the shape at least; the march steps over that distance.
        const glm::ivec3 cell = glm::clamp(
            glm::ivec3(glm::floor((copy - entry.occupancyGridAabbMin) / entry.occupancyGridCellSize)), glm::ivec3(0),
            glm::ivec3(static_cast<int>(entry.occupancyGridDim) - 1));
        const uint32_t dim = entry.occupancyGridDim;
        EXPECT_LE(entry.occupancyGridValues[(static_cast<uint32_t>(cell.z) * dim + static_cast<uint32_t>(cell.y)) * dim +
                                            static_cast<uint32_t>(cell.x)], 0.25f + 1e-3f)
            << copy.x << ", " << copy.y << ", " << copy.z << " is stepped over";
    }
}

TEST(EditorDocumentModelSets, CopiesKeepTheMaterialOfTheirElement) {
    using Vixen::SVO::Recipe::SdfOpCode;
    EditorDocumentModel model;
    DocumentDiagnostic diagnostic;
    ASSERT_NO_FATAL_FAILURE(MakeSetBesideTheBody(model, diagnostic));
    ASSERT_TRUE(model.SetLayerMaterial(model.LayerId(0u), "test:body", diagnostic)) << diagnostic.message;
    ASSERT_EQ(model.LayerName(2u), "stud");
    ASSERT_TRUE(model.SetLayerMaterial(model.LayerId(2u), "test:stud", diagnostic)) << diagnostic.message;
    Vixen::SVO::RecipeRegistry::RecipeEntry entry;

    ASSERT_TRUE(model.FlattenToRecipeEntry(
        entry, model.CaptureBakeSnapshot(), {},
        [](const std::string& id, uint32_t& material) { material = id == "test:stud" ? 80u : 50u; return true; },
        false, diagnostic)) << diagnostic.message;

    EXPECT_EQ(CountOpcode(entry.planProgram, SdfOpCode::MaterialRef), 12);
    for (const auto& instruction : entry.planProgram)
        if (static_cast<SdfOpCode>(instruction.opCode) == SdfOpCode::MaterialRef)
            EXPECT_EQ(instruction.data[0], 80.0f);
}

TEST(EditorDocumentModelSets, ARecipeWithPlacedCopiesIsNotExported) {
    EditorDocumentModel model;
    DocumentDiagnostic diagnostic;
    ASSERT_NO_FATAL_FAILURE(MakeSetBesideTheBody(model, diagnostic));
    std::vector<uint8_t> exported;

    EXPECT_FALSE(model.Flatten(exported, diagnostic)) << "the exported recipe has lost its copies";
    EXPECT_TRUE(exported.empty());
    EXPECT_NE(diagnostic.message.find("'studs'"), std::string::npos) << diagnostic.message;
    EXPECT_NE(diagnostic.message.find("the game cannot show"), std::string::npos) << diagnostic.message;

    const uint32_t studs = model.LayerCount() - 1u;
    ASSERT_EQ(model.LayerName(studs), "studs");
    ASSERT_TRUE(model.SetLayerEnabled(studs, false, diagnostic)) << diagnostic.message;
    EXPECT_TRUE(model.Flatten(exported, diagnostic)) << diagnostic.message;
}

// A document without wires and Provide layers is written by the older flattener, which knows no copies either.
TEST(EditorDocumentModelSets, AnUnlinkedSetLayerIsNotExported) {
    EditorDocumentModel model;
    DocumentDiagnostic diagnostic;
    ASSERT_TRUE(model.Load(VXD_GOLDEN_PATH, diagnostic)) << diagnostic.message;
    const uint32_t studs = AddBarePrimitive(model, Vixen::SVO::Recipe::SdfOpCode::Sphere, "studs", diagnostic);
    std::vector<uint8_t> exported;
    ASSERT_TRUE(model.Flatten(exported, diagnostic)) << diagnostic.message;
    Vixen::SVO::Recipe::SdfInstruction instance{};
    instance.opCode = static_cast<uint8_t>(Vixen::SVO::Recipe::SdfOpCode::Instance);
    instance.data[4] = 1.0f;
    ASSERT_TRUE(model.SetLayerProgram(studs, {instance}, diagnostic)) << diagnostic.message;

    EXPECT_FALSE(model.Flatten(exported, diagnostic)) << "the exported recipe has lost its copies";
    EXPECT_NE(diagnostic.message.find("'studs'"), std::string::npos) << diagnostic.message;
}

TEST(EditorDocumentModelGraph, RivetPlateGraphRouteExpandsTwelvePointsOnCpu) {
    using Vixen::SVO::Recipe::SdfInstruction;
    using Vixen::SVO::Recipe::SdfOpCode;

    EditorDocumentModel model;
    DocumentDiagnostic diagnostic;
    ASSERT_TRUE(model.Load(VXD_GOLDEN_PATH, diagnostic)) << diagnostic.message;
    // The model requires a document file as its bootstrap, while the four layers below are
    // authored with the same primitive/graph calls used by the AppFlow handlers.
    while (model.LayerCount() != 0u) {
        ASSERT_TRUE(model.DeleteLayer(model.LayerCount() - 1u, nullptr, diagnostic))
            << diagnostic.message;
    }

    const uint32_t hull = AddBarePrimitive(model, SdfOpCode::RoundedBox, "hull", diagnostic);
    ASSERT_TRUE(model.SetNodeArgument(hull, 0u, "halfExtents",
                                      {2.0f, 0.35f, 1.25f, 0.0f}, diagnostic))
        << diagnostic.message;
    ASSERT_TRUE(model.SetNodeArgument(hull, 0u, "roundRadius",
                                      {0.2f, 0.0f, 0.0f, 0.0f}, diagnostic))
        << diagnostic.message;

    const uint32_t rivet = AddBarePrimitive(model, SdfOpCode::Cylinder, "rivet", diagnostic);
    ASSERT_TRUE(model.SetNodeArgument(rivet, 0u, "height",
                                      {0.18f, 0.0f, 0.0f, 0.0f}, diagnostic))
        << diagnostic.message;
    ASSERT_TRUE(model.SetNodeArgument(rivet, 0u, "radius",
                                      {0.12f, 0.0f, 0.0f, 0.0f}, diagnostic))
        << diagnostic.message;
    ASSERT_TRUE(model.SetLayerProvide(model.LayerId(rivet), true, diagnostic)) << diagnostic.message;

    const uint32_t spots = AddBarePrimitive(model, SdfOpCode::Sphere, "spots", diagnostic);
    // InsertPortRead is the graph-route way to seed a typed field input. The SampleSurface node
    // is then inserted after that read and its typed surface wire is declared separately.
    ASSERT_TRUE(model.InsertPortRead(model.LayerId(spots), 0u,
                                     model.LayerName(hull) + ".field", diagnostic))
        << diagnostic.message;
    ASSERT_TRUE(model.InsertNodeAfter(spots, 0u, "SampleSurface", diagnostic))
        << diagnostic.message;
    const uint32_t sampleNode = FindGraphNode(model, spots, SdfOpCode::SampleSurface, diagnostic);
    ASSERT_TRUE(model.SetNodeArgument(spots, sampleNode, "count",
                                      {12.0f, 0.0f, 0.0f, 0.0f}, diagnostic))
        << diagnostic.message;
    ASSERT_TRUE(model.SetNodeArgument(spots, sampleNode, "seed",
                                      {7.0f, 0.0f, 0.0f, 0.0f}, diagnostic))
        << diagnostic.message;
    ASSERT_TRUE(model.SetNodeArgument(spots, sampleNode, "spacing",
                                      {0.5f, 0.0f, 0.0f, 0.0f}, diagnostic))
        << diagnostic.message;
    ASSERT_TRUE(model.SetNodeArgument(spots, sampleNode, "limit",
                                      {12.0f, 0.0f, 0.0f, 0.0f}, diagnostic))
        << diagnostic.message;
    ASSERT_TRUE(model.SetLayerProvide(model.LayerId(spots), true, diagnostic)) << diagnostic.message;
    ASSERT_TRUE(model.AddWire(model.LayerId(spots), "surface", model.LayerId(hull), "field",
                              diagnostic)) << diagnostic.message;

    // A graph editor can dispatch the SampleSurface insertion before the Provide toggle. That
    // transient, located authoring state must stay a neutral field in the preview rather than
    // reaching the GLSL field splice as an unexpanded set operand.
    ASSERT_TRUE(model.SetLayerProvide(model.LayerId(spots), false, diagnostic)) << diagnostic.message;
    Vixen::SVO::RecipeRegistry::RecipeEntry incompleteProducerEntry;
    ASSERT_TRUE(model.FlattenToRecipeEntry(incompleteProducerEntry, diagnostic)) << diagnostic.message;
    EXPECT_EQ(std::count_if(incompleteProducerEntry.bytecode.begin(), incompleteProducerEntry.bytecode.end(),
                            [](const auto& instruction) {
                                const auto opcode = static_cast<SdfOpCode>(instruction.opCode);
                                return opcode == SdfOpCode::SampleSurface || opcode == SdfOpCode::Instance;
                            }), 0);
    ASSERT_TRUE(model.SetLayerProvide(model.LayerId(spots), true, diagnostic)) << diagnostic.message;

    const uint32_t rivets = AddBarePrimitive(model, SdfOpCode::Sphere, "rivets", diagnostic);
    // Instance is a set-producing input with no scalar primitive predecessor. The current
    // graph edit seam cannot make that one-node program through InsertNodeAfter without first
    // accepting an invalid two-field stack, so this is the minimal validated model operation
    // used by the AppFlow route after its seed layer is created.
    SdfInstruction instance{};
    instance.opCode = static_cast<uint8_t>(SdfOpCode::Instance);
    instance.data[4] = 1.0f;
    ASSERT_TRUE(model.SetLayerProgram(rivets, {instance}, diagnostic)) << diagnostic.message;
    ASSERT_TRUE(model.SetNodeArgument(rivets, 0u, "align",
                                      {1.0f, 0.0f, 0.0f, 0.0f}, diagnostic))
        << diagnostic.message; // Normal
    instance.data[5] = 1.0f;
    ASSERT_TRUE(model.SetLayerOp(rivets, 1u, diagnostic)) << diagnostic.message; // SmoothUnion
    ASSERT_TRUE(model.SetLayerBlendRadius(rivets, 0.5f, diagnostic)) << diagnostic.message;
    ASSERT_TRUE(model.AddWire(model.LayerId(rivets), "at", model.LayerId(spots), "points",
                              diagnostic)) << diagnostic.message;
    ASSERT_TRUE(model.AddWire(model.LayerId(rivets), "element", model.LayerId(rivet), "field",
                              diagnostic)) << diagnostic.message;

    Vixen::SVO::RecipeRegistry::RecipeEntry entry;
    ASSERT_TRUE(model.FlattenToRecipeEntry(entry, diagnostic)) << diagnostic.message;
    const auto state = model.GetLayerSetState(spots);
    EXPECT_EQ(state.status, "12 points") << state.status;
    EXPECT_EQ(state.produced, 12u);
    EXPECT_EQ(state.limit, 12u);
    EXPECT_EQ(state.requested, 12u);
    EXPECT_FALSE(state.stale);

    ASSERT_EQ(entry.bytecode.size(), 1u);
    EXPECT_EQ(static_cast<SdfOpCode>(entry.bytecode.front().opCode), SdfOpCode::RoundedBox);
    EXPECT_EQ(entry.planLayerOp, 1u);
    EXPECT_FLOAT_EQ(entry.planBlendRadius, 0.5f);
    EXPECT_EQ(CountOpcode(entry.planProgram, SdfOpCode::Cylinder), 12);

    const auto cylinderCount = std::count_if(entry.bytecode.begin(), entry.bytecode.end(),
        [](const auto& instruction) {
            return static_cast<SdfOpCode>(instruction.opCode) == SdfOpCode::Cylinder;
        });
    EXPECT_EQ(cylinderCount, 0);
    EXPECT_EQ(std::count_if(entry.bytecode.begin(), entry.bytecode.end(), [](const auto& instruction) {
        const auto opcode = static_cast<SdfOpCode>(instruction.opCode);
        return opcode == SdfOpCode::SampleSurface || opcode == SdfOpCode::Instance;
    }), 0);

    // Count, seed and limit are all authored inputs to the same plan. The row-facing state must
    // only become current after the fresh expansion, and the generated tape must carry the same
    // point count as the status rather than retaining the previous 12-point result.
    ASSERT_TRUE(model.SetNodeArgument(spots, sampleNode, "count",
                                      {20.0f, 0.0f, 0.0f, 0.0f}, diagnostic)) << diagnostic.message;
    ASSERT_TRUE(model.SetNodeArgument(spots, sampleNode, "seed",
                                      {8.0f, 0.0f, 0.0f, 0.0f}, diagnostic)) << diagnostic.message;
    ASSERT_TRUE(model.SetNodeArgument(spots, sampleNode, "limit",
                                      {0.0f, 0.0f, 0.0f, 0.0f}, diagnostic)) << diagnostic.message;
    EXPECT_TRUE(model.GetLayerSetState(spots).stale);
    Vixen::SVO::RecipeRegistry::RecipeEntry count20Entry;
    ASSERT_TRUE(model.FlattenToRecipeEntry(count20Entry, diagnostic)) << diagnostic.message;
    const auto count20 = model.GetLayerSetState(spots);
    EXPECT_EQ(count20.status, "20 points") << count20.status;
    EXPECT_EQ(count20.requested, 20u);
    EXPECT_EQ(count20.produced, 20u);
    EXPECT_FALSE(count20.stale);
    EXPECT_EQ(CountOpcode(count20Entry.planProgram, SdfOpCode::Cylinder), 20);

    ASSERT_TRUE(model.SetNodeArgument(spots, sampleNode, "limit",
                                      {8.0f, 0.0f, 0.0f, 0.0f}, diagnostic)) << diagnostic.message;
    Vixen::SVO::RecipeRegistry::RecipeEntry limitedEntry;
    ASSERT_TRUE(model.FlattenToRecipeEntry(limitedEntry, diagnostic)) << diagnostic.message;
    const auto limited = model.GetLayerSetState(spots);
    EXPECT_EQ(limited.status, "8 of 20 points (limit)") << limited.status;
    EXPECT_EQ(limited.requested, 20u);
    EXPECT_EQ(limited.produced, 8u);
    EXPECT_EQ(CountOpcode(limitedEntry.planProgram, SdfOpCode::Cylinder), 8);

    ASSERT_TRUE(model.SetNodeArgument(spots, sampleNode, "count",
                                      {12.0f, 0.0f, 0.0f, 0.0f}, diagnostic)) << diagnostic.message;
    ASSERT_TRUE(model.SetNodeArgument(spots, sampleNode, "seed",
                                      {7.0f, 0.0f, 0.0f, 0.0f}, diagnostic)) << diagnostic.message;
    ASSERT_TRUE(model.SetNodeArgument(spots, sampleNode, "limit",
                                      {12.0f, 0.0f, 0.0f, 0.0f}, diagnostic)) << diagnostic.message;
    ASSERT_TRUE(model.FlattenToRecipeEntry(entry, diagnostic)) << diagnostic.message;

    // Authored VDC1 set nodes carry their ports in the layer-wire table and are intentionally
    // one-instruction programs.  Their graph view is raw (ValueStackLeftover), but AppFlow's
    // SetNodeArgument must still edit the catalogue data and preserve the flatten contract.
    ASSERT_TRUE(model.SetNodeArgument(spots, sampleNode, "seed",
                                      {8.0f, 0.0f, 0.0f, 0.0f}, diagnostic)) << diagnostic.message;
    ASSERT_TRUE(model.SetNodeArgument(spots, sampleNode, "seed",
                                      {7.0f, 0.0f, 0.0f, 0.0f}, diagnostic)) << diagnostic.message;
    ASSERT_TRUE(model.SetNodeArgument(rivets, 0u, "size",
                                      {1.5f, 0.0f, 0.0f, 0.0f}, diagnostic)) << diagnostic.message;
    ASSERT_TRUE(model.SetNodeArgument(rivets, 0u, "size",
                                      {1.0f, 0.0f, 0.0f, 0.0f}, diagnostic)) << diagnostic.message;

    // Exercise the exact edited state used by the live witness before restoring the authored
    // values for the byte-parity checks below.  Save/reload must preserve the expanded tape, not
    // merely the VDC1 fields.
    ASSERT_TRUE(model.SetNodeArgument(spots, sampleNode, "seed",
                                      {8.0f, 0.0f, 0.0f, 0.0f}, diagnostic)) << diagnostic.message;
    ASSERT_TRUE(model.SetNodeArgument(spots, sampleNode, "count",
                                      {20.0f, 0.0f, 0.0f, 0.0f}, diagnostic)) << diagnostic.message;
    ASSERT_TRUE(model.SetNodeArgument(rivets, 0u, "size",
                                      {1.5f, 0.0f, 0.0f, 0.0f}, diagnostic)) << diagnostic.message;
    Vixen::SVO::RecipeRegistry::RecipeEntry editedEntry;
    ASSERT_TRUE(model.FlattenToRecipeEntry(editedEntry, diagnostic)) << diagnostic.message;
    Vixen::SVO::RecipeRegistry::RecipeEntry editedAgainEntry;
    ASSERT_TRUE(model.FlattenToRecipeEntry(editedAgainEntry, diagnostic)) << diagnostic.message;
    ASSERT_EQ(editedAgainEntry.bytecode.size(), editedEntry.bytecode.size());
    EXPECT_EQ(std::memcmp(editedAgainEntry.bytecode.data(), editedEntry.bytecode.data(),
                          editedEntry.bytecode.size() * sizeof(editedEntry.bytecode[0])), 0)
        << "same model changed its edited flatten before save";
    const auto editedPath = MakeTempDocumentPath("rivet-plate-edited-save-reopen");
    ASSERT_TRUE(model.Save(editedPath.path, diagnostic)) << diagnostic.message;
    EditorDocumentModel editedReopened;
    ASSERT_TRUE(editedReopened.Load(editedPath.path, diagnostic)) << diagnostic.message;
    ASSERT_EQ(editedReopened.LayerCount(), model.LayerCount());
    for (uint32_t layerIndex = 0u; layerIndex < model.LayerCount(); ++layerIndex) {
        Vixen::Editor::EditableDocumentLayer beforeLayer;
        Vixen::Editor::EditableDocumentLayer afterLayer;
        ASSERT_TRUE(model.GetLayer(layerIndex, beforeLayer, diagnostic)) << diagnostic.message;
        ASSERT_TRUE(editedReopened.GetLayer(layerIndex, afterLayer, diagnostic)) << diagnostic.message;
        ASSERT_EQ(afterLayer.program.size(), beforeLayer.program.size()) << "layer=" << layerIndex;
        EXPECT_EQ(std::memcmp(afterLayer.program.data(), beforeLayer.program.data(),
                              beforeLayer.program.size() * sizeof(beforeLayer.program[0])), 0)
            << "raw program changed after save/reopen layer=" << layerIndex;
    }
    Vixen::SVO::RecipeRegistry::RecipeEntry editedReopenedEntry;
    ASSERT_TRUE(editedReopened.FlattenToRecipeEntry(editedReopenedEntry, diagnostic))
        << diagnostic.message;
    ASSERT_EQ(editedReopenedEntry.bytecode.size(), editedEntry.bytecode.size());
    EXPECT_EQ(std::memcmp(editedReopenedEntry.bytecode.data(), editedEntry.bytecode.data(),
                          editedEntry.bytecode.size() * sizeof(editedEntry.bytecode[0])), 0)
        << "edited rivet plate flatten changed across save/reopen";
    for (size_t i = 0; i < editedEntry.bytecode.size(); ++i) {
        if (std::memcmp(&editedReopenedEntry.bytecode[i], &editedEntry.bytecode[i],
                        sizeof(editedEntry.bytecode[i])) == 0) continue;
        ADD_FAILURE() << "first edited tape difference index=" << i
                      << " op=" << static_cast<unsigned>(editedEntry.bytecode[i].opCode)
                      << "/" << static_cast<unsigned>(editedReopenedEntry.bytecode[i].opCode)
                      << " data0=" << editedEntry.bytecode[i].data[0]
                      << "/" << editedReopenedEntry.bytecode[i].data[0];
        break;
    }

    ASSERT_TRUE(model.SetNodeArgument(spots, sampleNode, "count",
                                      {12.0f, 0.0f, 0.0f, 0.0f}, diagnostic)) << diagnostic.message;
    ASSERT_TRUE(model.SetNodeArgument(spots, sampleNode, "seed",
                                      {7.0f, 0.0f, 0.0f, 0.0f}, diagnostic)) << diagnostic.message;
    ASSERT_TRUE(model.SetNodeArgument(rivets, 0u, "size",
                                      {1.0f, 0.0f, 0.0f, 0.0f}, diagnostic)) << diagnostic.message;

    Vixen::Editor::EditableDocumentLayer hullLayer;
    ASSERT_TRUE(model.GetLayer(hull, hullLayer, diagnostic)) << diagnostic.message;
    ASSERT_EQ(hullLayer.program.size(), 1u);
    std::vector<SdfInstruction> consumer = hullLayer.program;
    Vixen::Editor::EditableDocumentLayer spotsLayer;
    ASSERT_TRUE(model.GetLayer(spots, spotsLayer, diagnostic)) << diagnostic.message;
    const auto sampleIt = std::find_if(spotsLayer.program.begin(), spotsLayer.program.end(),
        [](const auto& instruction) {
            return static_cast<SdfOpCode>(instruction.opCode) == SdfOpCode::SampleSurface;
        });
    ASSERT_NE(sampleIt, spotsLayer.program.end());
    consumer.push_back(*sampleIt);
    Vixen::Editor::EditableDocumentLayer rivetLayer;
    ASSERT_TRUE(model.GetLayer(rivet, rivetLayer, diagnostic)) << diagnostic.message;
    consumer.insert(consumer.end(), rivetLayer.program.begin(), rivetLayer.program.end());
    SdfInstruction expansionInstance = instance;
    expansionInstance.data[2] = static_cast<float>(hullLayer.program.size() + 1u);
    expansionInstance.data[3] = static_cast<float>(rivetLayer.program.size());
    consumer.push_back(expansionInstance);

    std::array<float, 3> center{};
    float radius = 0.0f;
    Vixen::SVO::RecipeRegistry::RecipeEntry surfaceEntry;
    surfaceEntry.bytecode = hullLayer.program;
    model.DeriveBoundsOf(surfaceEntry, center, radius);
    const std::array<float, 3> boundsMin{center[0] - radius, center[1] - radius, center[2] - radius};
    const std::array<float, 3> boundsMax{center[0] + radius, center[1] + radius, center[2] + radius};
    Vixen::SVO::Recipe::RecipePlanWorkspace service;
    const auto expanded = service.EvaluateAndExpand(
        consumer, "spots", "rivet", model.View().layers[rivets].header->op,
        model.View().layers[rivets].header->blendRadius, hullLayer.program, {}, boundsMin, boundsMax);
    ASSERT_TRUE(expanded.valid()) << expanded.diagnostic;
    ASSERT_EQ(expanded.pointCount, 12u);
    EXPECT_GT(expanded.producerCount, 0u);
    EXPECT_EQ(std::count_if(expanded.tape.begin(), expanded.tape.end(), [](const auto& instruction) {
        return static_cast<SdfOpCode>(instruction.opCode) == SdfOpCode::Cylinder;
    }), 12);
    EXPECT_TRUE(std::none_of(expanded.tape.begin(), expanded.tape.end(), [](const auto& instruction) {
        const auto opcode = static_cast<SdfOpCode>(instruction.opCode);
        return opcode == SdfOpCode::SampleSurface || opcode == SdfOpCode::Instance;
    }));
    EXPECT_EQ(static_cast<SdfOpCode>(expanded.tape.back().opCode), SdfOpCode::SmoothUnion);

    for (uint32_t pointIndex = 0u; pointIndex < expanded.pointCount; ++pointIndex) {
        const auto& point = expanded.points[pointIndex];
        const glm::vec3 p(point.position[0], point.position[1], point.position[2]);
        const float baseDistance = Vixen::SVO::Recipe::evalRecipe(
            entry.bytecode.data(), static_cast<uint32_t>(entry.bytecode.size()), p);
        const float planDistance = Vixen::SVO::Recipe::evalRecipe(
            expanded.tape.data(), static_cast<uint32_t>(expanded.tape.size()), p);
        const float distance = Yeroket::Sdf::Generated::SdfCore_SmoothUnion(
            baseDistance, planDistance, entry.planBlendRadius);
        EXPECT_LE(distance, 1e-4f) << "point=" << pointIndex << " p="
                                  << p.x << "," << p.y << "," << p.z;
    }
    const std::array<glm::vec3, 8> hullCandidates{
        glm::vec3(1.9f, 0.0f, 1.1f), glm::vec3(-1.9f, 0.0f, -1.1f),
        glm::vec3(1.9f, 0.0f, -1.1f), glm::vec3(-1.9f, 0.0f, 1.1f),
        glm::vec3(0.0f, 0.34f, 1.1f), glm::vec3(0.0f, -0.34f, -1.1f),
        glm::vec3(1.6f, 0.0f, 0.9f), glm::vec3(-1.6f, 0.0f, -0.9f)};
    float bestHullDifference = std::numeric_limits<float>::infinity();
    glm::vec3 bestHullPoint{};
    for (const glm::vec3& candidate : hullCandidates) {
        const float baseDistance = Vixen::SVO::Recipe::evalRecipe(
            entry.bytecode.data(), static_cast<uint32_t>(entry.bytecode.size()), candidate);
        const float planDistance = Vixen::SVO::Recipe::evalRecipe(
            expanded.tape.data(), static_cast<uint32_t>(expanded.tape.size()), candidate);
        const float fullDistance = Yeroket::Sdf::Generated::SdfCore_SmoothUnion(
            baseDistance, planDistance, entry.planBlendRadius);
        const float hullDistance = Vixen::SVO::Recipe::evalRecipe(
            hullLayer.program.data(), static_cast<uint32_t>(hullLayer.program.size()), candidate);
        if (std::fabs(fullDistance - hullDistance) < bestHullDifference) {
            bestHullDifference = std::fabs(fullDistance - hullDistance);
            bestHullPoint = candidate;
        }
    }
    EXPECT_LT(bestHullDifference, 1e-5f) << "no unaffected hull point near "
                                         << bestHullPoint.x << "," << bestHullPoint.y << ","
                                         << bestHullPoint.z;

}

#if defined(VIXEN_LINUX_EVIDENCE_FIXTURE)
// This witness consumes a lane evidence pack under codeman-cases, not a shipped fixture.
TEST(EditorDocumentModelMaterialDiagnosis, HullMaterialDistanceAndDisplayedBakeSlotGuard) {
    constexpr const char* kHullPath =
        "/home/liory/codeman-cases/undertow/reports/cx-edmat5-evidence/"
        "pack-hullproof-final9-1280/recipes/hull.vxd";
    EditorDocumentModel materialModel;
    DocumentDiagnostic diagnostic;
    ASSERT_TRUE(materialModel.Load(kHullPath, diagnostic)) << diagnostic.message;

    EditorDocumentModel neutralModel;
    ASSERT_TRUE(neutralModel.Load(kHullPath, diagnostic)) << diagnostic.message;
    // The shipped fixture defaults the bulge radius to 0.6, fully inside the base box. Raise it
    // for this material witness so both authored layer materials reach the stored surface.
    ASSERT_TRUE(materialModel.SetParameterValue(0u, 1.2f, diagnostic)) << diagnostic.message;
    ASSERT_TRUE(neutralModel.SetParameterValue(0u, 1.2f, diagnostic)) << diagnostic.message;
    for (uint32_t i = 0; i < neutralModel.LayerCount(); ++i)
        ASSERT_TRUE(neutralModel.ClearLayerMaterial(neutralModel.LayerId(i), diagnostic))
            << diagnostic.message;

    const auto materialResolver = [](const std::string& id, uint32_t& slot) {
        if (id == "core:hull_metal_major") { slot = 5u; return true; }
        if (id == "core:emissive_trim") { slot = 8u; return true; }
        return false;
    };
    Vixen::SVO::RecipeRegistry::RecipeEntry materialEntry;
    Vixen::SVO::RecipeRegistry::RecipeEntry neutralEntry;
    ASSERT_TRUE(materialModel.FlattenToRecipeEntry(
        materialEntry, materialModel.CaptureBakeSnapshot(), {}, materialResolver, false, diagnostic))
        << diagnostic.message;
    ASSERT_TRUE(neutralModel.FlattenToRecipeEntry(neutralEntry, neutralModel.CaptureBakeSnapshot(), diagnostic))
        << diagnostic.message;

    std::array<float, 3> boundsCenter{};
    float boundsRadius = 0.0f;
    neutralModel.DerivePreviewBounds(boundsCenter, boundsRadius);
    Vixen::SVO::Recipe::LoweredRecipeProgram materialSimd;
    std::string lowerError;
    ASSERT_TRUE(materialSimd.Lower(materialEntry.bytecode.data(),
                                   static_cast<uint32_t>(materialEntry.bytecode.size()),
                                   materialEntry.parameterValues, true,
                                   Vixen::SVO::kMaterialRefNone, lowerError)) << lowerError;
    Vixen::SVO::RecipeRegistry registry;
    ASSERT_EQ(registry.Register(1u, materialEntry),
              Vixen::SVO::RecipeRegistry::RegisterResult::Ok);
    Vixen::SVO::RecipeBakeConfig config{};
    constexpr uint32_t kBakeResolution = 64u;
    constexpr float kRecipeUnitsPerVoxel = 0.25f;
    config.center = glm::vec3(static_cast<float>(kBakeResolution) * 0.5f);
    config.defaultResolution = kBakeResolution;
    config.defaultBand = 2.5f;
    config.recipeUnitsPerVoxel = kRecipeUnitsPerVoxel;
    config.defaultMaterialId = Vixen::SVO::kMaterialRefNone;
    const auto bake = Vixen::SVO::BakeRegistryToPool(registry, config);
    ASSERT_TRUE(bake.ok) << bake.err;
    ASSERT_EQ(bake.owned.size(), 1u);
    ASSERT_EQ(registry.Get(1u)->octreeSlot, 0u);
    Vixen::SVO::RecipeRegistry neutralRegistry;
    ASSERT_EQ(neutralRegistry.Register(2u, neutralEntry),
              Vixen::SVO::RecipeRegistry::RegisterResult::Ok);
    const auto neutralBake = Vixen::SVO::BakeRegistryToPool(neutralRegistry, config);
    ASSERT_TRUE(neutralBake.ok) << neutralBake.err;
    ASSERT_EQ(neutralBake.owned.size(), 1u);
    const auto materialSerialized = Vixen::SVO::SerializeSdf(bake.owned[0]);
    const auto neutralSerialized = Vixen::SVO::SerializeSdf(neutralBake.owned[0]);
    EXPECT_GT(materialSerialized.channelCount, neutralSerialized.channelCount);
    EXPECT_NE(materialSerialized.channelPool, neutralSerialized.channelPool);
    EXPECT_EQ(materialSerialized.brickGridLookup, neutralSerialized.brickGridLookup);

    const auto& materialOutput = bake.owned[0].recipeOutputSet;
    const Vixen::SVO::Recipe::RecipeOutputDescriptor* distanceOutput = nullptr;
    const Vixen::SVO::Recipe::RecipeOutputDescriptor* materialOutputDescriptor = nullptr;
    for (const auto& descriptor : materialOutput.outputs) {
        if (descriptor.channel == static_cast<uint32_t>(Vixen::SVO::SEM_SDF))
            distanceOutput = &descriptor;
        if (descriptor.channel == static_cast<uint32_t>(Vixen::SVO::SEM_MATERIAL_ID))
            materialOutputDescriptor = &descriptor;
    }
    ASSERT_NE(distanceOutput, nullptr);
    ASSERT_NE(materialOutputDescriptor, nullptr);
    EXPECT_TRUE(materialOutputDescriptor->materialSidecar);
    EXPECT_TRUE(Vixen::SVO::ChannelIsCategorical(Vixen::SVO::SEM_MATERIAL_ID));
    std::map<uint32_t, uint64_t> materialSamplesById;
    uint64_t totalMaterialSurfaceSamples = 0u;
    for (int z = 0; z < materialOutput.resolution; ++z)
    for (int y = 0; y < materialOutput.resolution; ++y)
    for (int x = 0; x < materialOutput.resolution; ++x) {
        const float* values = materialOutput.sample({x, y, z});
        if (values == nullptr) continue;
        if (!std::isfinite(values[distanceOutput->valueOffset]) ||
            std::abs(values[distanceOutput->valueOffset]) > 0.5f) continue;
        const float rawId = values[materialOutputDescriptor->valueOffset];
        ASSERT_TRUE(std::isfinite(rawId));
        ASSERT_EQ(std::floor(rawId), rawId);
        ++materialSamplesById[static_cast<uint32_t>(rawId)];
        ++totalMaterialSurfaceSamples;
    }
    EXPECT_GT(totalMaterialSurfaceSamples, 0u);
    EXPECT_EQ(materialSamplesById.size(), 2u);
    EXPECT_EQ(materialSamplesById[5u] + materialSamplesById[8u], totalMaterialSurfaceSamples);
    EXPECT_GT(materialSamplesById[5u], 0u);
    EXPECT_GT(materialSamplesById[8u], 0u);
    const auto roundedPercent = [totalMaterialSurfaceSamples](uint64_t count) {
        return (count * 100u + totalMaterialSurfaceSamples / 2u) /
               totalMaterialSurfaceSamples;
    };
    EXPECT_EQ(roundedPercent(materialSamplesById[5u]) + roundedPercent(materialSamplesById[8u]), 100u);
    EXPECT_EQ(roundedPercent(materialSamplesById[5u]), 54u);
    EXPECT_EQ(roundedPercent(materialSamplesById[8u]), 46u);

    // Change every authored surface to the major material and prove the next stored bake follows
    // the accepted model revision instead of retaining the prior two-row coverage.
    for (uint32_t layer = 0u; layer < materialModel.LayerCount(); ++layer) {
        ASSERT_TRUE(materialModel.SetLayerMaterial(
            materialModel.LayerId(layer), "core:hull_metal_major", diagnostic))
            << diagnostic.message;
    }
    Vixen::SVO::RecipeRegistry changedRegistry;
    Vixen::SVO::RecipeRegistry::RecipeEntry changedEntry;
    ASSERT_TRUE(materialModel.FlattenToRecipeEntry(
        changedEntry, materialModel.CaptureBakeSnapshot(), {}, materialResolver, false, diagnostic))
        << diagnostic.message;
    ASSERT_EQ(changedRegistry.Register(1u, changedEntry),
              Vixen::SVO::RecipeRegistry::RegisterResult::Ok);
    const auto changedBake = Vixen::SVO::BakeRegistryToPool(changedRegistry, config);
    ASSERT_TRUE(changedBake.ok) << changedBake.err;
    const auto& changedOutput = changedBake.owned[0].recipeOutputSet;
    const auto changedDistance = std::find_if(
        changedOutput.outputs.begin(), changedOutput.outputs.end(), [](const auto& descriptor) {
            return descriptor.channel == static_cast<uint32_t>(Vixen::SVO::SEM_SDF);
        });
    const auto changedMaterial = std::find_if(
        changedOutput.outputs.begin(), changedOutput.outputs.end(), [](const auto& descriptor) {
            return descriptor.channel == static_cast<uint32_t>(Vixen::SVO::SEM_MATERIAL_ID);
        });
    ASSERT_NE(changedDistance, changedOutput.outputs.end());
    ASSERT_NE(changedMaterial, changedOutput.outputs.end());
    std::map<uint32_t, uint64_t> changedSamplesById;
    uint64_t changedTotal = 0u;
    for (int z = 0; z < changedOutput.resolution; ++z)
    for (int y = 0; y < changedOutput.resolution; ++y)
    for (int x = 0; x < changedOutput.resolution; ++x) {
        const float* values = changedOutput.sample({x, y, z});
        if (values == nullptr || !std::isfinite(values[changedDistance->valueOffset]) ||
            std::abs(values[changedDistance->valueOffset]) > 0.5f) continue;
        ++changedSamplesById[static_cast<uint32_t>(values[changedMaterial->valueOffset])];
        ++changedTotal;
    }
    EXPECT_EQ(changedSamplesById.size(), 1u);
    EXPECT_EQ(changedSamplesById[5u], changedTotal);
    EXPECT_EQ(roundedPercent(changedSamplesById[5u]), 100u);
    const auto readSerializedVoxel = [](const Vixen::SVO::SerializedOctree& serialized,
                                        const glm::ivec3& grid) -> std::optional<float> {
        const int n = static_cast<int>(serialized.config.bricksPerAxis) * 8;
        if (glm::any(glm::lessThan(grid, glm::ivec3(0))) ||
            glm::any(glm::greaterThanEqual(grid, glm::ivec3(n))))
            return std::nullopt;
        const glm::ivec3 brick = grid / 8;
        const uint32_t flat = static_cast<uint32_t>(brick.x +
            brick.y * static_cast<int>(serialized.config.bricksPerAxis) +
            brick.z * static_cast<int>(serialized.config.bricksPerAxis) *
                static_cast<int>(serialized.config.bricksPerAxis));
        if (static_cast<size_t>(flat + 1u) * sizeof(uint32_t) > serialized.brickGridLookup.size())
            return std::nullopt;
        uint32_t brickIndex = 0xFFFFFFFFu;
        std::memcpy(&brickIndex, serialized.brickGridLookup.data() + flat * sizeof(uint32_t), sizeof(uint32_t));
        if (brickIndex == 0xFFFFFFFFu || brickIndex >= serialized.brickCount) return std::nullopt;
        const glm::ivec3 local = grid - brick * 8;
        const uint32_t voxel = static_cast<uint32_t>(local.z * 64 + local.y * 8 + local.x);
        return serialized.readPoolVoxel(Vixen::SVO::SEM_SDF, brickIndex, voxel, 0u);
    };
    float maxStoredVoxelVsReference = 0.0f;
    float maxSerializedVsWorld = 0.0f;
    glm::ivec3 storedVoxelVsReferenceAt{};
    glm::ivec3 serializedVsWorldAt{};
    float storedAtReferenceMax = 0.0f;
    float referenceAtStoredMax = 0.0f;
    uint32_t storedNegative = 0u;
    uint32_t referenceNegative = 0u;
    uint32_t storedReferenceSignMismatch = 0u;
    const int bakeCenter = static_cast<int>(kBakeResolution / 2u);
    const auto centerEntity = bake.owned[0].world->getEntityByWorldSpace(
        glm::vec3(static_cast<float>(bakeCenter)));
    if (bake.owned[0].world->exists(centerEntity)) {
        const auto centerStored = bake.owned[0].world->getComponentValue<Vixen::GaiaVoxel::Density>(centerEntity);
        ASSERT_TRUE(centerStored.has_value());
        EXPECT_GT(centerStored.value(), 0.0f)
            << "stored bake must keep the authored round cut open at document center";
    }
    for (int z = 0; z < static_cast<int>(kBakeResolution); ++z)
    for (int y = 0; y < static_cast<int>(kBakeResolution); ++y)
    for (int x = 0; x < static_cast<int>(kBakeResolution); ++x) {
        const glm::ivec3 grid(x, y, z);
        const auto entity = bake.owned[0].world->getEntityByWorldSpace(glm::vec3(grid));
        if (!bake.owned[0].world->exists(entity)) continue;
        const auto stored = bake.owned[0].world->getComponentValue<Vixen::GaiaVoxel::Density>(entity);
        if (!stored.has_value()) continue;
        const float reference = Vixen::SVO::Recipe::evalRecipe(
            neutralEntry.bytecode.data(), static_cast<uint32_t>(neutralEntry.bytecode.size()),
            (glm::vec3(grid) - glm::vec3(static_cast<float>(bakeCenter))) * config.recipeUnitsPerVoxel,
            neutralEntry.parameterValues) / config.recipeUnitsPerVoxel;
        if (stored.value() < 0.0f) ++storedNegative;
        if (reference < 0.0f) ++referenceNegative;
        if ((stored.value() < 0.0f) != (reference < 0.0f)) ++storedReferenceSignMismatch;
        if (std::abs(stored.value() - reference) > maxStoredVoxelVsReference) {
            maxStoredVoxelVsReference = std::abs(stored.value() - reference);
            storedVoxelVsReferenceAt = grid;
            storedAtReferenceMax = stored.value();
            referenceAtStoredMax = reference;
        }
        const auto serialized = readSerializedVoxel(materialSerialized, grid);
        if (serialized.has_value() && std::abs(serialized.value() - stored.value()) > maxSerializedVsWorld) {
            maxSerializedVsWorld = std::abs(serialized.value() - stored.value());
            serializedVsWorldAt = grid;
        }
    }

    float maxMaterialVsNeutral = 0.0f;
    float maxStoredVsNeutral = 0.0f;
    glm::vec3 materialVsNeutralAt{};
    glm::vec3 storedVsNeutralAt{};
    uint32_t storedSamples = 0u;
    float neutralAtStoredMax = 0.0f;
    float storedAtMax = 0.0f;
    const auto sampleStoredTrilinear = [&](const Vixen::SVO::RecipeBakeResult& bakeResult,
                                           const glm::vec3& grid) -> std::optional<float> {
        const glm::vec3 base = glm::floor(grid);
        const glm::vec3 f = grid - base;
        const glm::ivec3 i(base);
        float sum = 0.0f;
        for (int dz = 0; dz <= 1; ++dz)
            for (int dy = 0; dy <= 1; ++dy)
                for (int dx = 0; dx <= 1; ++dx) {
                    const glm::ivec3 p = i + glm::ivec3(dx, dy, dz);
                    const auto entity = bakeResult.owned[0].world->getEntityByWorldSpace(glm::vec3(p));
                    if (!bakeResult.owned[0].world->exists(entity)) return std::nullopt;
                    const auto value = bakeResult.owned[0].world->getComponentValue<Vixen::GaiaVoxel::Density>(entity);
                    if (!value.has_value()) return std::nullopt;
                    const float wx = dx ? f.x : 1.0f - f.x;
                    const float wy = dy ? f.y : 1.0f - f.y;
                    const float wz = dz ? f.z : 1.0f - f.z;
                    sum += value.value() * wx * wy * wz;
                }
        return sum;
    };
    float maxMaterialBakeVsNeutralBake = 0.0f;
    glm::vec3 materialBakeVsNeutralBakeAt{};
    uint32_t neutralStoredSamples = 0u;
    for (int z = 0; z < 17; ++z) {
        for (int y = 0; y < 17; ++y) {
            for (int x = 0; x < 17; ++x) {
                const glm::vec3 local(
                    boundsCenter[0] + (static_cast<float>(x) / 16.0f * 2.0f - 1.0f) * boundsRadius,
                    boundsCenter[1] + (static_cast<float>(y) / 16.0f * 2.0f - 1.0f) * boundsRadius,
                    boundsCenter[2] + (static_cast<float>(z) / 16.0f * 2.0f - 1.0f) * boundsRadius);
                const float neutral = Vixen::SVO::Recipe::evalRecipe(
                    neutralEntry.bytecode.data(), static_cast<uint32_t>(neutralEntry.bytecode.size()),
                    local, neutralEntry.parameterValues);
                const float material = Vixen::SVO::Recipe::evalRecipe(
                    materialEntry.bytecode.data(), static_cast<uint32_t>(materialEntry.bytecode.size()),
                    local, materialEntry.parameterValues);
                const float materialDelta = std::abs(material - neutral);
                if (materialDelta > maxMaterialVsNeutral) {
                    maxMaterialVsNeutral = materialDelta;
                    materialVsNeutralAt = local;
                }
                const glm::vec3 grid = glm::vec3(static_cast<float>(bakeCenter)) +
                                       local / config.recipeUnitsPerVoxel;
                const auto stored = sampleStoredTrilinear(bake, grid);
                if (!stored.has_value()) continue;
                ++storedSamples;
                const float storedInRecipeUnits = stored.value() * config.recipeUnitsPerVoxel;
                const float storedDelta = std::abs(storedInRecipeUnits - neutral);
                if (storedDelta > maxStoredVsNeutral) {
                    maxStoredVsNeutral = storedDelta;
                    storedVsNeutralAt = local;
                    neutralAtStoredMax = neutral;
                    storedAtMax = storedInRecipeUnits;
                }
                const auto neutralStored = sampleStoredTrilinear(neutralBake, grid);
                if (neutralStored.has_value()) {
                    ++neutralStoredSamples;
                    const float bakeDelta = std::abs(stored.value() - neutralStored.value());
                    if (bakeDelta > maxMaterialBakeVsNeutralBake) {
                        maxMaterialBakeVsNeutralBake = bakeDelta;
                        materialBakeVsNeutralBakeAt = local;
                    }
                }
            }
        }
    }
    std::cout << "[material-diagnosis] program=" << materialEntry.bytecode.size()
              << " simdInstructions=" << materialSimd.InstructionCount()
              << " outputs=" << materialSimd.OutputCount()
              << " outputValues=" << materialSimd.OutputValueCount()
              << " bakePool=" << bake.pool.count
              << " previewSlot=" << registry.Get(1u)->octreeSlot
              << " owned=" << bake.owned.size()
              << " storedGridSamples=" << storedSamples
              << " neutralStoredGridSamples=" << neutralStoredSamples
              << " maxMaterialVsNeutral=" << maxMaterialVsNeutral
              << " at=" << materialVsNeutralAt.x << "," << materialVsNeutralAt.y << "," << materialVsNeutralAt.z
              << " maxStoredVsNeutral=" << maxStoredVsNeutral
              << " at=" << storedVsNeutralAt.x << "," << storedVsNeutralAt.y << "," << storedVsNeutralAt.z
              << " neutralAtStoredMax=" << neutralAtStoredMax
              << " storedAtMax=" << storedAtMax
              << " maxMaterialBakeVsNeutralBake=" << maxMaterialBakeVsNeutralBake
              << " at=" << materialBakeVsNeutralBakeAt.x << "," << materialBakeVsNeutralBakeAt.y << "," << materialBakeVsNeutralBakeAt.z
              << " serializedChannelCount=" << materialSerialized.channelCount
              << " serializedBrickStrideFloats=" << materialSerialized.brickStrideFloats
              << " maxStoredVoxelVsReference=" << maxStoredVoxelVsReference
              << " at=" << storedVoxelVsReferenceAt.x << "," << storedVoxelVsReferenceAt.y << "," << storedVoxelVsReferenceAt.z
              << " storedAtReferenceMax=" << storedAtReferenceMax
              << " referenceAtStoredMax=" << referenceAtStoredMax
              << " storedNegative=" << storedNegative
              << " referenceNegative=" << referenceNegative
              << " storedReferenceSignMismatch=" << storedReferenceSignMismatch
              << " maxSerializedVsWorld=" << maxSerializedVsWorld
              << " at=" << serializedVsWorldAt.x << "," << serializedVsWorldAt.y << "," << serializedVsWorldAt.z
              << " boundsCenter=" << boundsCenter[0] << "," << boundsCenter[1] << "," << boundsCenter[2]
              << " boundsRadius=" << boundsRadius
              << " outputSetResolution=" << bake.owned[0].recipeOutputSet.resolution
              << " outputSetValues=" << bake.owned[0].recipeOutputSet.values.size()
              << " samplesById=";
    for (const auto& [id, count] : materialSamplesById)
        std::cout << id << ":" << count << ",";
    std::cout
              << " totalMaterialSurfaceSamples=" << totalMaterialSurfaceSamples
              << "\n";
    std::cout << "[material-diagnosis] flattened-bytes=";
    for (const auto& instruction : materialEntry.bytecode) {
        const auto* bytes = reinterpret_cast<const std::uint8_t*>(&instruction);
        for (std::size_t byte = 0; byte < sizeof(instruction); ++byte)
            std::cout << std::hex << std::setw(2) << std::setfill('0')
                      << static_cast<unsigned>(bytes[byte]);
        std::cout << ' ';
    }
    std::cout << std::dec << "\n";
    std::cout << "[material-diagnosis] neutral-bytes=";
    for (const auto& instruction : neutralEntry.bytecode) {
        const auto* bytes = reinterpret_cast<const std::uint8_t*>(&instruction);
        for (std::size_t byte = 0; byte < sizeof(instruction); ++byte)
            std::cout << std::hex << std::setw(2) << std::setfill('0')
                      << static_cast<unsigned>(bytes[byte]);
        std::cout << ' ';
    }
    std::cout << std::dec << "\n";

    struct MaterialWitnessPoint {
        const char* name;
        glm::vec3 position;
    };
    // These are document-space probes chosen on the box/sphere silhouette, the smooth-union
    // transition, and the cylindrical cut wall. Keep the coordinates fixed so the CPU table is
    // comparable with any future procedural-frame witness.
    constexpr MaterialWitnessPoint kWitnessPoints[] = {
        {"box-face-centre", {1.0f, 0.9f, 0.0f}},
        {"box-face-lower", {1.0f, -0.9f, 0.0f}},
        {"box-corner-region", {1.0f, 1.0f, 0.0f}},
        {"box-corner-3d", {1.0f, 1.0f, 1.0f}},
        {"bulge-crest", {0.0f, 0.0f, 1.2f}},
        {"bulge-crest-x", {1.2f, 0.0f, 0.0f}},
        {"smooth-union-seam", {1.03f, 0.7f, 0.0f}},
        {"cut-wall-front", {0.35f, 0.0f, 0.0f}},
        {"cut-wall-side", {0.0f, 0.0f, 0.35f}},
    };
    ASSERT_EQ(std::size(kWitnessPoints), 9u);
    ASSERT_EQ(materialSimd.OutputCount(), 2u);
    const auto& materialDistanceOutput = materialSimd.OutputAt(0u);
    const auto& materialIdOutput = materialSimd.OutputAt(1u);
    ASSERT_EQ(materialDistanceOutput.channel, static_cast<uint32_t>(Vixen::SVO::SEM_SDF));
    ASSERT_EQ(materialIdOutput.channel, static_cast<uint32_t>(Vixen::SVO::SEM_MATERIAL_ID));
    std::cout << "[material-diagnosis] simd-points=";
    for (std::size_t first = 0; first < std::size(kWitnessPoints); first += 4u) {
        glm::vec3 positions[4]{};
        const std::size_t count = std::min<std::size_t>(4u, std::size(kWitnessPoints) - first);
        for (std::size_t lane = 0; lane < count; ++lane)
            positions[lane] = kWitnessPoints[first + lane].position;
        for (std::size_t lane = count; lane < 4u; ++lane)
            positions[lane] = positions[count - 1u];
        float output[2u * 4u]{};
        std::string evaluateError;
        ASSERT_TRUE(materialSimd.EvaluateOutputSet4(
            positions, output, std::size(output), nullptr, &evaluateError)) << evaluateError;
        for (std::size_t lane = 0; lane < count; ++lane) {
            const float distance = output[materialDistanceOutput.valueOffset * 4u + lane];
            const float materialId = output[materialIdOutput.valueOffset * 4u + lane];
            std::cout << kWitnessPoints[first + lane].name << "@"
                      << positions[lane].x << "," << positions[lane].y << "," << positions[lane].z
                      << "=distance:" << distance << ":id:" << materialId << ";";
        }
    }
    std::cout << "\n";
}
#endif

}  // namespace

namespace {
using Vixen::SVO::Recipe::SdfInstruction;
using Vixen::SVO::Recipe::SdfOpCode;

// Transform( Box, Box, Intersect ), then the material pair a layer ends with when it has one.
Vixen::Editor::EditableDocumentLayer TwoBoxesInATransform(bool withMaterial) {
    Vixen::Editor::EditableDocumentLayer layer;
    layer.name = "boxes";
    const auto add = [&layer](SdfOpCode op) {
        SdfInstruction instruction{};
        Vixen::SVO::Recipe::SdfGraphDefaultInstruction(static_cast<uint8_t>(op), instruction);
        layer.program.push_back(instruction);
    };
    for (SdfOpCode op : {SdfOpCode::Transform, SdfOpCode::Box, SdfOpCode::Box, SdfOpCode::Intersect, SdfOpCode::RestorePos})
        add(op);
    if (withMaterial) { add(SdfOpCode::MaterialRef); add(SdfOpCode::Attach); }
    return layer;
}
}  // namespace

TEST(EditorDocumentModelGraph, NodesInsideADomainOperationAreOneLevelDeeper) {
    EditorDocumentModel model;
    DocumentDiagnostic diagnostic;
    ASSERT_TRUE(model.Load(VXD_GOLDEN_PATH, diagnostic)) << diagnostic.message;
    const uint32_t index = model.LayerCount();
    ASSERT_TRUE(model.InsertLayer(index, TwoBoxesInATransform(false), diagnostic)) << diagnostic.message;
    const auto* graph = model.GetLayerGraph(index, diagnostic);
    ASSERT_NE(graph, nullptr);
    EXPECT_EQ(EditorDocumentModel::NodeDepths(*graph), (std::vector<int>{0, 1, 1, 1, 0}));

    ASSERT_TRUE(model.WrapNodes(index, 0u, 4u, "MirrorX", diagnostic)) << diagnostic.message;
    graph = model.GetLayerGraph(index, diagnostic);
    EXPECT_EQ(EditorDocumentModel::NodeDepths(*graph), (std::vector<int>{0, 1, 2, 2, 2, 1, 0}));
}

TEST(EditorDocumentModelGraph, WrappingALayerKeepsEveryShapeInItsPlacement) {
    for (const bool withMaterial : {false, true}) {
        EditorDocumentModel model;
        DocumentDiagnostic diagnostic;
        ASSERT_TRUE(model.Load(VXD_GOLDEN_PATH, diagnostic)) << diagnostic.message;
        const uint32_t index = model.LayerCount();
        ASSERT_TRUE(model.InsertLayer(index, TwoBoxesInATransform(withMaterial), diagnostic)) << diagnostic.message;
        const auto choices = model.WrapChoices(index);
        ASSERT_FALSE(choices.empty());
        for (const auto& choice : choices) {
            EXPECT_EQ(choice.firstNode, 0u) << choice.op;
            EXPECT_EQ(choice.lastNode, 4u) << choice.op << " must close after the layer's own Transform, before its material";
        }
    }
}

namespace {
Vixen::SVO::Recipe::SdfInstruction Instr(Vixen::SVO::Recipe::SdfOpCode op, std::initializer_list<float> data = {}) {
    Vixen::SVO::Recipe::SdfInstruction instruction{};
    instruction.opCode = static_cast<uint8_t>(op);
    if (op == Vixen::SVO::Recipe::SdfOpCode::ReadParam) instruction.paramMask = 1u;
    std::copy(data.begin(), data.end(), instruction.data);
    return instruction;
}

void ExpectSameProgram(const std::vector<Vixen::SVO::Recipe::SdfInstruction>& actual,
                       const std::vector<Vixen::SVO::Recipe::SdfInstruction>& expected) {
    ASSERT_EQ(actual.size(), expected.size());
    for (size_t i = 0; i < actual.size(); ++i)
        EXPECT_EQ(std::memcmp(&actual[i], &expected[i], sizeof(actual[i])), 0) << "instruction " << i;
}
}  // namespace

TEST(EditorRecipeCalls, ACalledRecipeIsWrittenIntoItsCallerWithItsOwnMaterialsAndValues) {
    using enum Vixen::SVO::Recipe::SdfOpCode;
    DocumentDiagnostic diagnostic;
    Vixen::SVO::RecipeRegistry callees;
    Vixen::SVO::RecipeRegistry::RecipeEntry inner, middle, caller;
    inner.bytecode = {Instr(Sphere, {1.0f, 0.0f, 0.0f, 2.0f}), Instr(ReadParam, {0.0f}), Instr(Union),
                      Instr(MaterialRef, {5.0f}), Instr(Attach)};
    inner.parameterValues = {0.25f};
    ASSERT_TRUE(Vixen::Editor::WriteOutParameterReads(inner, diagnostic)) << diagnostic.message;
    ASSERT_EQ(callees.Register(10u, inner), Vixen::SVO::RecipeRegistry::RegisterResult::Ok);
    middle.bytecode = {Instr(InvokeRecipe, {10.0f}), Instr(Sphere, {0.0f, 3.0f, 0.0f, 1.0f}), Instr(Union)};
    ASSERT_TRUE(Vixen::Editor::WriteOutRecipeCalls(middle, callees, diagnostic)) << diagnostic.message;
    ASSERT_EQ(callees.Register(11u, middle), Vixen::SVO::RecipeRegistry::RegisterResult::Ok);
    caller.bytecode = {Instr(Sphere, {0.0f, 0.0f, 0.0f, 1.0f}), Instr(ReadParam, {0.0f}), Instr(Union),
                       Instr(InvokeRecipe, {11.0f}), Instr(Union)};
    caller.parameterValues = {0.5f};

    ASSERT_TRUE(Vixen::Editor::WriteOutRecipeCalls(caller, callees, diagnostic)) << diagnostic.message;

    // The caller still reads its own parameter; the called recipe has the value it was authored with.
    ExpectSameProgram(caller.bytecode, {
        Instr(Sphere, {0.0f, 0.0f, 0.0f, 1.0f}), Instr(ReadParam, {0.0f}), Instr(Union),
        Instr(Sphere, {1.0f, 0.0f, 0.0f, 2.0f}), Instr(PushParam, {0.25f}), Instr(Union), Instr(MaterialRef, {5.0f}), Instr(Attach),
        Instr(Sphere, {0.0f, 3.0f, 0.0f, 1.0f}), Instr(Union),
        Instr(Union)});
    // The preview shader refuses a program that still has a call.
    EXPECT_FALSE(Vixen::SVO::Recipe::RecipeGpuField(caller.bytecode.data(),
        static_cast<uint32_t>(caller.bytecode.size()), 1u).empty());
}

namespace {
// A document with one layer for each name, which calls the recipe of that name.
void MakeCaller(EditorDocumentModel& model, std::initializer_list<std::string> names) {
    DocumentDiagnostic diagnostic;
    for (const std::string& name : names) {
        Vixen::Editor::EditableDocumentLayer layer;
        ASSERT_TRUE(model.AddReference(name, diagnostic)) << diagnostic.message;
        ASSERT_TRUE(model.MakeRecipeReferenceLayer(name, name, layer, diagnostic)) << diagnostic.message;
        ASSERT_TRUE(model.InsertLayer(model.LayerCount(), layer, diagnostic)) << diagnostic.message;
    }
}
}  // namespace

TEST(EditorRecipeCalls, TwoCalledRecipesAreBothDrawn) {
    using enum Vixen::SVO::Recipe::SdfOpCode;
    EditorDocumentModel model;
    MakeCaller(model, {"core:small", "core:large"});
    Vixen::SVO::RecipeRegistry callees;
    Vixen::SVO::RecipeRegistry::RecipeEntry small, large, drawn;
    small.bytecode = {Instr(Sphere, {0.0f, 0.0f, 0.0f, 1.0f})};
    large.bytecode = {Instr(Sphere, {0.0f, 0.0f, 0.0f, 2.0f})};
    constexpr uint32_t kFirst = Vixen::Editor::kFirstPackRecipeNumber;
    ASSERT_EQ(callees.Register(kFirst, small), Vixen::SVO::RecipeRegistry::RegisterResult::Ok);
    ASSERT_EQ(callees.Register(kFirst + 1u, large), Vixen::SVO::RecipeRegistry::RegisterResult::Ok);
    const auto number = [](const std::string& name, uint32_t& id) { id = kFirst + (name == "core:large" ? 1u : 0u); return true; };
    DocumentDiagnostic diagnostic;
    ASSERT_TRUE(model.FlattenToRecipeEntry(drawn, model.CaptureBakeSnapshot(), number, false, diagnostic)) << diagnostic.message;
    ASSERT_TRUE(Vixen::Editor::WriteOutRecipeCalls(drawn, callees, diagnostic)) << diagnostic.message;
    std::vector<float> radii;
    for (const auto& instruction : drawn.bytecode)
        if (instruction.opCode == static_cast<uint8_t>(Sphere)) radii.push_back(instruction.data[3]);
    EXPECT_EQ(radii, (std::vector<float>{1.0f, 2.0f}));
}

// A program holds a number as a float, which has a gap after every whole number above 2^24.
TEST(EditorRecipeCalls, ANumberThatAProgramCannotHoldIsRefused) {
    EditorDocumentModel model;
    MakeCaller(model, {"core:large"});
    for (const uint32_t id : {(1u << 24) + 1u, 0xC0000001u, 0xFFFFFFFFu}) {
        Vixen::SVO::RecipeRegistry::RecipeEntry entry;
        DocumentDiagnostic diagnostic;
        const auto number = [id](const std::string&, uint32_t& out) { out = id; return true; };
        EXPECT_FALSE(model.FlattenToRecipeEntry(entry, model.CaptureBakeSnapshot(), number, false, diagnostic)) << id;
        EXPECT_NE(diagnostic.message.find("core:large"), std::string::npos) << diagnostic.message;
    }
}

TEST(EditorRecipeCalls, ACalledRecipeThatReadsAVectorParameterIsRefused) {
    using enum Vixen::SVO::Recipe::SdfOpCode;
    for (const auto op : {ReadParamFloat3, ReadParamU32, ReadParamQ16}) {
        DocumentDiagnostic diagnostic;
        Vixen::SVO::RecipeRegistry::RecipeEntry entry;
        entry.bytecode = {Instr(op, {0.0f})};
        entry.parameterValues = {1.0f, 2.0f, 3.0f};
        EXPECT_FALSE(Vixen::Editor::WriteOutParameterReads(entry, diagnostic));
        EXPECT_NE(diagnostic.message.find("only hold single values"), std::string::npos) << diagnostic.message;
    }
}

TEST(EditorRecipeCalls, CallsAndCopiesInOneRecipeAreRefused) {
    using enum Vixen::SVO::Recipe::SdfOpCode;
    using Entry = Vixen::SVO::RecipeRegistry::RecipeEntry;
    Entry plain, withCopies;
    plain.bytecode = {Instr(Sphere, {0.0f, 0.0f, 0.0f, 1.0f})};
    withCopies = plain;
    withCopies.planProgram = plain.bytecode;
    Vixen::SVO::RecipeRegistry callees;
    ASSERT_EQ(callees.Register(10u, plain), Vixen::SVO::RecipeRegistry::RegisterResult::Ok);
    ASSERT_EQ(callees.Register(11u, withCopies), Vixen::SVO::RecipeRegistry::RegisterResult::Ok);

    Entry callsOneWithCopies, copiesNextToACall, copiesOfACall;
    callsOneWithCopies.bytecode = {Instr(InvokeRecipe, {11.0f})};
    copiesNextToACall = withCopies;
    copiesNextToACall.bytecode = {Instr(InvokeRecipe, {10.0f})};
    copiesOfACall = withCopies;
    copiesOfACall.planProgram = {Instr(InvokeRecipe, {10.0f})};
    for (Entry entry : {callsOneWithCopies, copiesNextToACall, copiesOfACall}) {
        const auto before = entry.bytecode;
        DocumentDiagnostic diagnostic;
        EXPECT_FALSE(Vixen::Editor::WriteOutRecipeCalls(entry, callees, diagnostic));
        EXPECT_NE(diagnostic.message.find("places copies of a layer"), std::string::npos) << diagnostic.message;
        ExpectSameProgram(entry.bytecode, before);
    }
    DocumentDiagnostic diagnostic;
    EXPECT_TRUE(Vixen::Editor::WriteOutRecipeCalls(withCopies, callees, diagnostic)) << diagnostic.message;
}

namespace {
// The operations of a program by name, with the number of each material.
std::string Operations(const std::vector<Vixen::SVO::Recipe::SdfInstruction>& program) {
    std::string text;
    for (const auto& instruction : program) {
        const auto op = static_cast<Vixen::SVO::Recipe::SdfOpCode>(instruction.opCode);
        if (!text.empty()) text += ' ';
        text += Vixen::SVO::Recipe::SdfOpCodeName(op);
        if (op == Vixen::SVO::Recipe::SdfOpCode::MaterialRef)
            text += ":" + std::to_string(static_cast<int>(instruction.data[0]));
    }
    return text;
}

bool ResolveTestMaterial(const std::string& id, uint32_t& material) {
    material = id == "test:default" ? 8u : 5u;
    return true;
}

void MakeBodyWithNose(EditorDocumentModel& model, DocumentDiagnostic& diagnostic) {
    using Vixen::SVO::Recipe::SdfOpCode;
    ASSERT_TRUE(model.Load(VXD_GOLDEN_PATH, diagnostic)) << diagnostic.message;
    while (model.LayerCount() != 0u)
        ASSERT_TRUE(model.DeleteLayer(model.LayerCount() - 1u, nullptr, diagnostic)) << diagnostic.message;
    ASSERT_TRUE(model.SetDocumentDefaultMaterial("test:default", diagnostic)) << diagnostic.message;
    AddBarePrimitive(model, SdfOpCode::Sphere, "body", diagnostic);
    AddBarePrimitive(model, SdfOpCode::Box, "nose", diagnostic);
}

std::string ExportedOperations(const EditorDocumentModel& model, DocumentDiagnostic& diagnostic) {
    std::vector<uint8_t> exported;
    EXPECT_TRUE(model.Flatten(exported, ResolveTestMaterial, diagnostic)) << diagnostic.message;
    Yeroket::Sdf::Generated::RecipeContainerView view{};
    EXPECT_TRUE(Yeroket::Sdf::Generated::ReadRecipeContainer(exported.data(), exported.size(), view));
    return Operations({view.instructions, view.instructions + view.header.instructionCount});
}
}  // namespace

TEST(EditorDocumentDefaultMaterial, TheExportHoldsItWhenNothingHasAMaterial) {
    EditorDocumentModel model;
    DocumentDiagnostic diagnostic;
    ASSERT_NO_FATAL_FAILURE(MakeBodyWithNose(model, diagnostic));
    EXPECT_EQ(ExportedOperations(model, diagnostic), "Sphere Box Union MaterialRef:8 Attach");
    ASSERT_TRUE(model.SetDocumentDefaultMaterial({}, diagnostic)) << diagnostic.message;
    EXPECT_EQ(ExportedOperations(model, diagnostic), "Sphere Box Union");
}

// Owner answer of 2026-11-15: a layer without a material shows the material of its neighbour, not the default.
TEST(EditorDocumentDefaultMaterial, TheExportLeavesItOutWhenALayerHasAMaterial) {
    EditorDocumentModel model;
    DocumentDiagnostic diagnostic;
    ASSERT_NO_FATAL_FAILURE(MakeBodyWithNose(model, diagnostic));
    ASSERT_TRUE(model.SetLayerMaterial(model.LayerId(0u), "test:body", diagnostic)) << diagnostic.message;
    EXPECT_EQ(ExportedOperations(model, diagnostic), "Sphere MaterialRef:5 Attach Box Union");
}

TEST(EditorDocumentDefaultMaterial, IsWrittenIntoAProgramWithoutAnyMaterial) {
    using enum Vixen::SVO::Recipe::SdfOpCode;
    const auto written = [](std::vector<Vixen::SVO::Recipe::SdfInstruction> program,
                            std::vector<Vixen::SVO::Recipe::SdfInstruction> copies = {}, uint32_t material = 8u) {
        Vixen::SVO::RecipeRegistry::RecipeEntry entry;
        entry.bytecode = std::move(program);
        entry.planProgram = std::move(copies);
        entry.defaultMaterialId = material;
        Vixen::Editor::WriteDefaultMaterial(entry);
        return Operations(entry.bytecode);
    };
    const auto ball = Instr(Sphere, {0.0f, 0.0f, 0.0f, 1.0f});
    const auto five = Instr(MaterialRef, {5.0f}), attach = Instr(Attach, {}), value = Instr(PushParam, {1.0f});
    EXPECT_EQ(written({ball}), "Sphere MaterialRef:8 Attach");
    EXPECT_EQ(written({ball}, {}, 0u), "Sphere");
    EXPECT_EQ(written({ball, five, attach, ball, Instr(Subtract, {})}), "Sphere MaterialRef:5 Attach Sphere Subtract");
    EXPECT_EQ(written({ball}, {ball}), "Sphere MaterialRef:8 Attach");
    EXPECT_EQ(written({ball}, {ball, five, attach}), "Sphere") << "the copies have a material";
    // A material takes the glow away that was attached before it.
    EXPECT_EQ(written({ball, ball, value, value, Instr(MathAdd, {}), Instr(AttachEmission, {}), Instr(Union, {})}),
              "Sphere Sphere MaterialRef:8 Attach PushParam PushParam MathAdd AttachEmission Union");
}

TEST(EditorDocumentDefaultMaterial, ACalledRecipeBringsItsOwn) {
    using enum Vixen::SVO::Recipe::SdfOpCode;
    using Entry = Vixen::SVO::RecipeRegistry::RecipeEntry;
    const auto ball = Instr(Sphere, {0.0f, 0.0f, 0.0f, 1.0f}), call = Instr(InvokeRecipe, {10.0f});
    Entry part;
    part.bytecode = {Instr(Box, {0.0f, 0.0f, 0.0f, 1.0f, 1.0f, 1.0f})};
    part.defaultMaterialId = 8u;
    Vixen::Editor::WriteDefaultMaterial(part);
    Vixen::SVO::RecipeRegistry callees;
    ASSERT_EQ(callees.Register(10u, part), Vixen::SVO::RecipeRegistry::RegisterResult::Ok);
    const auto drawn = [&](std::vector<Vixen::SVO::Recipe::SdfInstruction> program) {
        Entry caller;
        caller.bytecode = std::move(program);
        caller.defaultMaterialId = 5u;
        DocumentDiagnostic diagnostic;
        EXPECT_TRUE(Vixen::Editor::WriteOutRecipeCalls(caller, callees, diagnostic)) << diagnostic.message;
        Vixen::Editor::WriteDefaultMaterial(caller);
        return Operations(caller.bytecode);
    };
    const auto five = Instr(MaterialRef, {5.0f}), attach = Instr(Attach, {});
    EXPECT_EQ(drawn({ball, five, attach, call, Instr(Subtract, {})}),
              "Sphere MaterialRef:5 Attach Box MaterialRef:8 Attach Subtract") << "the cut face has the material of the part";
    EXPECT_EQ(drawn({ball, call, Instr(Union, {})}), "Sphere Box MaterialRef:8 Attach Union")
        << "a layer without a material shows its neighbour's";
}
