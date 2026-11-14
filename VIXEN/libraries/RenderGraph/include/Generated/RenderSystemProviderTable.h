#pragma once

// R877 L3 consumer contract.  The kernel owns the binding-plan vocabulary and
// the generated faces; VIXEN owns only the resource rows that satisfy that
// vocabulary.  Keep this table declarative: no shader instruction inspection
// or runtime string lookup is allowed here.

#include "Generated/RenderSystemChannelTypes.h"
#include "Generated/RenderSystems.g.h"

#include <array>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

namespace yeroket::render {

enum class RenderSystemProviderKind : uint8_t {
    StorageBuffer,
    StorageImage,
    PushConstants,
};

// These are the published plan keys, not consumer-created descriptor names.
// Several generated channels share one SSBO (HitRecords or RecipeTables), so a
// row may intentionally name the same VIXEN resource as another row.
struct RenderSystemProviderRow {
    const char* key;
    const char* vixenResource;
    uint32_t binding;
    RenderSystemProviderKind kind;
};

struct RenderSystemProviderValidation {
    bool valid = false;
    std::string message;

    explicit operator bool() const noexcept { return valid; }
};

class RenderSystemProviderTable {
public:
    static constexpr std::array<RenderSystemProviderRow, 7> kRows = {{
        // Generated hit-payload fields (color/normal/roughness/metallic/
        // emission) are packed in this one published binding.
        {"HitRecords", "hit_record_buffer", 1u, RenderSystemProviderKind::StorageBuffer},
        {"RecipeTables", "body_octree_scene.instance_buffer", 3u, RenderSystemProviderKind::StorageBuffer},
        {"Camera", "lighting_config", 0u, RenderSystemProviderKind::StorageBuffer},
        {"CelProfile", "lighting_config", 4u, RenderSystemProviderKind::StorageBuffer},
        {"LightSet", "lighting_config", 5u, RenderSystemProviderKind::StorageBuffer},
        {"Radiance", "scene_radiance", 2u, RenderSystemProviderKind::StorageImage},
        {"SystemIndexExtent", "render_system_dispatch_push", UINT32_MAX, RenderSystemProviderKind::PushConstants},
    }};

    static constexpr std::span<const RenderSystemProviderRow> Rows() noexcept {
        return kRows;
    }

    static const RenderSystemProviderRow* Find(std::string_view key) noexcept {
        for (const auto& row : kRows) {
            if (key == row.key) return &row;
        }
        return nullptr;
    }

    // Validate the exact plan emitted by the pinned kernel.  The row table is
    // checked in both directions: a plan binding without a provider and a
    // provider binding absent from the plan are both located R796 failures.
    static RenderSystemProviderValidation ValidatePlan(
        std::string_view fingerprint,
        std::span<const uint32_t> planBindings) {
        if (fingerprint != kRenderBindingPlanFingerprint) {
            return {false, "[R796] render-system binding-plan fingerprint mismatch: expected " +
                std::string(kRenderBindingPlanFingerprint) + ", got " + std::string(fingerprint)};
        }

        std::array<bool, 64> plan{};
        for (const uint32_t binding : planBindings) {
            if (binding >= plan.size()) {
                return {false, "[R796] render-system plan binding is outside the provider table range: " +
                    std::to_string(binding)};
            }
            plan[binding] = true;
        }

        for (const auto& row : kRows) {
            if (row.kind == RenderSystemProviderKind::PushConstants) continue;
            if (!plan[row.binding]) {
                return {false, "[R796] render-system provider has no generated plan key for " +
                    std::string(row.key) + " at binding " + std::to_string(row.binding)};
            }
        }

        for (uint32_t binding = 0; binding < plan.size(); ++binding) {
            if (!plan[binding]) continue;
            bool covered = false;
            for (const auto& row : kRows) {
                if (row.kind != RenderSystemProviderKind::PushConstants && row.binding == binding) {
                    covered = true;
                    break;
                }
            }
            if (!covered) {
                return {false, "[R796] generated render-system plan binding " +
                    std::to_string(binding) + " has no VIXEN provider row"};
            }
        }
        return {true, {}};
    }

    static RenderSystemProviderValidation ValidateJsonPlan(const std::filesystem::path& path) {
        std::ifstream input(path);
        if (!input) {
            return {false, "[R796] render-system binding-plan metadata is unavailable: " + path.string()};
        }

        nlohmann::json plan;
        try {
            input >> plan;
        } catch (const std::exception& error) {
            return {false, "[R796] render-system binding-plan metadata is not valid JSON: " +
                std::string(error.what())};
        }

        const std::string fingerprint = plan.value("bindingPlan", std::string{});
        std::vector<uint32_t> bindings;
        for (const auto& system : plan.value("systems", nlohmann::json::array())) {
            for (const auto& argument : system.value("arguments", nlohmann::json::array())) {
                if (!argument.contains("binding") || argument["binding"].is_null()) continue;
                bindings.push_back(argument.at("binding").get<uint32_t>());
            }
        }
        return ValidatePlan(fingerprint, bindings);
    }

    // Native parity face.  The generated C++ dispatch entries and writer are
    // the only output path; this function merely selects by the catalogue index
    // that the published render-system vocabulary assigns.
    struct HitPayload {
        Color color{};
        Normal normal{};
        Roughness roughness{};
        Metallic metallic{};
        Emission emission{};
        uint32_t materialId = 0;
    };

    static void DispatchNative(
        std::span<float> output,
        std::size_t pixel,
        RenderSystemId system,
        const HitPayload& hit,
        std::span<const Material> recipeTables,
        const Camera& camera,
        const CelProfile& celProfile,
        const LightSet& lights) noexcept {
        switch (system) {
            case RenderSystemId::CORE_SHADE_CEL:
                CORE_SHADE_CEL_DISPATCH_ENTRY(output, pixel, hit, recipeTables, celProfile, lights);
                return;
            case RenderSystemId::CORE_SHADE_LAMBERT_GGX:
                CORE_SHADE_LAMBERT_GGX_DISPATCH_ENTRY(output, pixel, hit, recipeTables, camera, lights);
                return;
            case RenderSystemId::CORE_SHADE_UNLIT:
                CORE_SHADE_UNLIT_DISPATCH_ENTRY(output, pixel, hit, recipeTables);
                return;
            case RenderSystemId::Count:
                return;
        }
    }
};

} // namespace yeroket::render
