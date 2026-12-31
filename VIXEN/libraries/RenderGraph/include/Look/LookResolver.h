// Copyright (C) 2025 Lior Yanai (eLiorg). Licensed under the MIT License.
#pragma once

// The CPU look resolver (R673). Every look value reaching LightingConfigNode comes from here: ordered layers
// (scene < volumes < flow < dev overrides, priority within a layer), each a partial look whose channels are
// unset or a value, blended per channel in that channel's own space.

#include "Generated/RenderSystems.g.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <optional>
#include <vector>

namespace Vixen::RenderGraph {

enum class LookLayer : uint8_t { Scene = 0, Volume = 1, Flow = 2, DevOverride = 3 };

// The CPU light set is one discrete channel. The generated GPU facet reserves
// one leading ambient row and leaves the full authored Lights capacity intact.
struct LookLightSet {
    std::array<yeroket::render::Light, yeroket::render::RENDER_LIGHTS_CAPACITY> lights{};
    uint32_t lightCount = 0;

    static LookLightSet From(const std::vector<yeroket::render::Light>& lights, float ambientIntensity,
                             const std::vector<float>& celSpillPurposeScales = {}) {
        LookLightSet set;
        auto& ambient = set.lights[0];
        ambient.kind = 2u;
        ambient.intensity = ambientIntensity;
        ambient.spill_purpose = 1.0f;
        ambient.color = {1.0f, 1.0f, 1.0f};
        const uint32_t authoredCount = static_cast<uint32_t>(std::min<std::size_t>(
            lights.size(), yeroket::render::RENDER_LIGHTS_AUTHORED_CAPACITY));
        for (uint32_t i = 0; i < authoredCount; ++i) {
            set.lights[i + 1u] = lights[i];
            set.lights[i + 1u].spill_purpose = i < celSpillPurposeScales.size()
                ? celSpillPurposeScales[i] : 1.0f;
        }
        set.lightCount = authoredCount + 1u;
        return set;
    }
};

inline yeroket::render::Light MakeDirectionalLight(float x, float y, float z,
    float r, float g, float b, float spillPurpose = 1.0f) {
    yeroket::render::Light light{};
    light.kind = 0u;
    light.intensity = 1.0f;
    light.spill_purpose = spillPurpose;
    light.local.M02 = x;
    light.local.M12 = y;
    light.local.M22 = z;
    light.color = {r, g, b};
    return light;
}

inline yeroket::render::Light MakePointLight(float x, float y, float z,
    float r, float g, float b, float range, float spillPurpose = 1.0f) {
    yeroket::render::Light light{};
    light.kind = 1u;
    light.intensity = 1.0f;
    light.range = range;
    light.spill_purpose = spillPurpose;
    light.local.Tx = x;
    light.local.Ty = y;
    light.local.Tz = z;
    light.color = {r, g, b};
    return light;
}

// The range of a light that has none and falls off with the square of the distance. Negative, so that a range that somebody
// forgot to set (0) keeps the light dark.
inline constexpr float kInverseSquareRange = -1.0f;

// A light of physical strength, such as a star's: r, g, b are its radiant intensity (per steradian).
inline yeroket::render::Light MakeInverseSquarePointLight(float x, float y, float z,
    float r, float g, float b, float spillPurpose = 1.0f) {
    return MakePointLight(x, y, z, r, g, b, kInverseSquareRange, spillPurpose);
}

// The fully resolved look. Defaults are the node's own, so an empty resolver reproduces the pre-resolver upload.
struct ResolvedLook {
    // Exposure window (EV100 values and the key blend in log2 / EV space; the rest linearly).
    float exposureKeyValue = 0.18f;
    float exposureMinEV100 = -8.0f;
    float exposureMaxEV100 = 12.0f;
    float exposureLowPercent = 50.0f;
    float exposureHighPercent = 95.0f;
    float exposureSpeedUp = 3.0f;
    float exposureSpeedDown = 1.0f;
    float exposureCompensationEV = 0.0f;
    float saturation = 1.0f;
    uint32_t presentationMode = 0;
    float celShadowThreshold = 0.16f;
    float celLitThreshold = 0.86f;
    float celRampSoftness = 0.08f;
    float dimBandFloor = 0.0f;
    uint32_t skyMode = 0;
    std::array<float, 3> skyColor{0.02f, 0.02f, 0.06f};
    float skyGradientSlope = 0.4f;
    std::array<float, 3> hazeColor{}, hazeCenter{};
    float hazeDensity = 0.0f;
    float hazeRadius = 0.0f;
    std::optional<LookLightSet> lights;   // unset: the node's default light
};

// One layer's partial look: a channel is unset or carries a value.
struct PartialLook {
    std::optional<float> exposureKeyValue, exposureMinEV100, exposureMaxEV100, exposureLowPercent,
        exposureHighPercent, exposureSpeedUp, exposureSpeedDown, exposureCompensationEV, saturation,
        celShadowThreshold, celLitThreshold, celRampSoftness, dimBandFloor, skyGradientSlope;
    std::optional<uint32_t> presentationMode, skyMode;
    std::optional<std::array<float, 3>> skyColor, hazeColor, hazeCenter;
    std::optional<float> hazeDensity, hazeRadius;
    std::optional<LookLightSet> lights;
};

struct LookContribution {
    LookLayer layer = LookLayer::Scene;
    int priority = 0;       // higher wins within a layer
    float weight = 1.0f;    // [0, 1]; 1 overrides, 0 leaves the lower result untouched
    // Relative mode adds weight * value to the lower result (in the channel's blend space) instead of
    // overriding it. Continuous channels only; off unless a concrete case asks for it.
    bool relative = false;
    PartialLook look;
};

class LookResolver {
public:
    using Handle = uint32_t;

    // A Handle stays valid until Remove; Set replaces the contribution it names.
    Handle Add(LookContribution contribution) {
        const Handle handle = nextHandle_++;
        entries_.push_back({handle, std::move(contribution)});
        return handle;
    }
    bool Set(Handle handle, LookContribution contribution) {
        for (Entry& entry : entries_) {
            if (entry.handle == handle) { entry.contribution = std::move(contribution); return true; }
        }
        return false;
    }
    bool Remove(Handle handle) {
        const auto it = std::find_if(entries_.begin(), entries_.end(),
                                     [handle](const Entry& e) { return e.handle == handle; });
        if (it == entries_.end()) return false;
        entries_.erase(it);
        return true;
    }
    // Replaces the single contribution a layer's owner keeps under a stable slot (scene look, dev overrides).
    void SetSlot(LookLayer layer, uint32_t slot, LookContribution contribution) {
        const Handle handle = SlotHandle(layer, slot);
        contribution.layer = layer;
        if (!Set(handle, contribution)) {
            entries_.push_back({handle, std::move(contribution)});
        }
    }
    size_t Size() const { return entries_.size(); }

    ResolvedLook Resolve() const {
        std::vector<const Entry*> ordered;
        ordered.reserve(entries_.size());
        for (const Entry& entry : entries_) ordered.push_back(&entry);
        std::stable_sort(ordered.begin(), ordered.end(), [](const Entry* a, const Entry* b) {
            if (a->contribution.layer != b->contribution.layer) return a->contribution.layer < b->contribution.layer;
            return a->contribution.priority < b->contribution.priority;
        });

        ResolvedLook out;
        for (const Entry* entry : ordered) Apply(out, entry->contribution);

        // The meter snaps to its target at speed 0: a Fixed window (zero width) is the only case that asks for it.
        if (out.exposureMaxEV100 <= out.exposureMinEV100) {
            out.exposureMaxEV100 = out.exposureMinEV100;
            out.exposureSpeedUp = 0.0f;
            out.exposureSpeedDown = 0.0f;
        }
        return out;
    }

private:
    struct Entry {
        Handle handle;
        LookContribution contribution;
    };

    static Handle SlotHandle(LookLayer layer, uint32_t slot) {
        return 0x80000000u | (static_cast<uint32_t>(layer) << 24) | (slot & 0x00ffffffu);
    }

    static float Clamp01(float w) { return std::isfinite(w) ? std::clamp(w, 0.0f, 1.0f) : 0.0f; }

    // Linear-space channel: lerp(lower, value, w) (relative: lower + w * value).
    static void Linear(float& dst, const std::optional<float>& v, float w, bool relative) {
        if (!v) return;
        dst = relative ? dst + w * *v : (w >= 1.0f ? *v : dst + (*v - dst) * w);
    }
    // EV/log2 channel: a linear blend of EV values is a log2 blend of exposure multipliers.
    static void Ev(float& dst, const std::optional<float>& v, float w, bool relative) { Linear(dst, v, w, relative); }
    // Log-space channel for a positive linear quantity (the key value): blend log2, return to linear.
    static void LogKey(float& dst, const std::optional<float>& v, float w, bool relative) {
        if (!v) return;
        if (!relative && w >= 1.0f) { dst = *v; return; }
        const float lower = std::log2(std::max(dst, 1.0e-6f));
        const float value = std::log2(std::max(*v, 1.0e-6f));
        dst = std::exp2(relative ? lower + w * value : lower + (value - lower) * w);
    }
    // Discrete channels never interpolate: the contribution takes over once it carries at least half weight.
    template <typename T>
    static void Discrete(T& dst, const std::optional<T>& v, float w) {
        if (v && w >= 0.5f) dst = *v;
    }

    static void Apply(ResolvedLook& out, const LookContribution& c) {
        const float w = Clamp01(c.weight);
        if (w <= 0.0f) return;
        const PartialLook& p = c.look;
        const bool rel = c.relative;
        LogKey(out.exposureKeyValue, p.exposureKeyValue, w, rel);
        Ev(out.exposureMinEV100, p.exposureMinEV100, w, rel);
        Ev(out.exposureMaxEV100, p.exposureMaxEV100, w, rel);
        Linear(out.exposureLowPercent, p.exposureLowPercent, w, rel);
        Linear(out.exposureHighPercent, p.exposureHighPercent, w, rel);
        Linear(out.exposureSpeedUp, p.exposureSpeedUp, w, rel);
        Linear(out.exposureSpeedDown, p.exposureSpeedDown, w, rel);
        Ev(out.exposureCompensationEV, p.exposureCompensationEV, w, rel);
        Linear(out.saturation, p.saturation, w, rel);
        Discrete(out.presentationMode, p.presentationMode, w);
        Linear(out.celShadowThreshold, p.celShadowThreshold, w, rel);
        Linear(out.celLitThreshold, p.celLitThreshold, w, rel);
        Linear(out.celRampSoftness, p.celRampSoftness, w, rel);
        Linear(out.dimBandFloor, p.dimBandFloor, w, rel);
        Linear(out.skyGradientSlope, p.skyGradientSlope, w, rel);
        Linear(out.hazeDensity, p.hazeDensity, w, rel);
        Linear(out.hazeRadius, p.hazeRadius, w, rel);
        auto blendVector = [&](auto& result, const auto& value) {
            if (value) {
                for (size_t i = 0; i < result.size(); ++i) Linear(result[i], (*value)[i], w, rel);
            }
        };
        blendVector(out.skyColor, p.skyColor);
        blendVector(out.hazeColor, p.hazeColor);
        blendVector(out.hazeCenter, p.hazeCenter);
        Discrete(out.skyMode, p.skyMode, w);
        if (p.lights && w >= 0.5f) out.lights = p.lights;
    }

    std::vector<Entry> entries_;
    Handle nextHandle_ = 1;
};

}  // namespace Vixen::RenderGraph
