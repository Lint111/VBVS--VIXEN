#pragma once
#include "Data/Core/ResourceConfig.h"
#include "Data/CameraData.h"

namespace Vixen::RenderGraph {

// Compile-time slot counts
namespace RaySizeCoefNodeCounts {
    static constexpr size_t INPUTS  = 2;  // HEIGHT, CAMERA
    static constexpr size_t OUTPUTS = 1;  // RAY_SIZE_COEF
    static constexpr SlotArrayMode ARRAY_MODE = SlotArrayMode::Single;
}

/**
 * @brief Derives the LOD ray-cone spread constant (raySizeCoef) from the live target height and lens.
 *
 * raySizeCoef = 2*tan((fovYRadians / height) / 2) — matches SVOLOD.h::LODParameters::fromCamera.
 * HEIGHT is read every Compile (a Dependency input, so this node is a transitive
 * dependent of whatever publishes the height — RenderTargetNode::HEIGHT_OUT — and rides the
 * standard resize->recompile cascade with no per-frame extent checks). The lens angle is read
 * every Execute, because a host camera can zoom without a recompile. Fixes Widescreen-Perf-Fix
 * rank 6: the previous ConstantNode-based wiring computed raySizeCoef ONCE at graph-build time
 * from the initial window height and never updated it, silently under-detailing large windows.
 *
 * Inputs: 2
 *   - HEIGHT (uint32_t, Dependency) — live render-target height in pixels
 *   - CAMERA (CameraData, Execute) — the camera whose vertical FOV the rays are cast with
 * Outputs: 1
 *   - RAY_SIZE_COEF (float) — LOD cone-spread constant for the BodyInstanceRayMarch push constant
 */
CONSTEXPR_NODE_CONFIG(RaySizeCoefNodeConfig,
                      RaySizeCoefNodeCounts::INPUTS,
                      RaySizeCoefNodeCounts::OUTPUTS,
                      RaySizeCoefNodeCounts::ARRAY_MODE) {

    // ----- Input slots -----
    INPUT_SLOT(HEIGHT, uint32_t, 0,
        SlotNullability::Required,
        SlotRole::Dependency,
        SlotMutability::ReadOnly,
        SlotScope::NodeLevel);

    INPUT_SLOT(CAMERA, const CameraData&, 1,
        SlotNullability::Required,
        SlotRole::Execute,
        SlotMutability::ReadOnly,
        SlotScope::NodeLevel);

    // ----- Output slots -----
    OUTPUT_SLOT(RAY_SIZE_COEF, float, 0,
        SlotNullability::Required,
        SlotMutability::WriteOnly);

    RaySizeCoefNodeConfig() {
        HandleDescriptor heightDesc{"uint32_t"};
        INIT_INPUT_DESC(HEIGHT, "height", ResourceLifetime::Transient, heightDesc);

        HandleDescriptor cameraDesc{"CameraData"};
        INIT_INPUT_DESC(CAMERA, "camera", ResourceLifetime::Persistent, cameraDesc);

        HandleDescriptor coefDesc{"float"};
        INIT_OUTPUT_DESC(RAY_SIZE_COEF, "ray_size_coef", ResourceLifetime::Transient, coefDesc);
    }

    static_assert(HEIGHT_Slot::index == 0, "HEIGHT must be at index 0");
    static_assert(!HEIGHT_Slot::nullable, "HEIGHT must not be nullable");
    static_assert(std::is_same_v<HEIGHT_Slot::Type, uint32_t>, "HEIGHT must be uint32_t");

    static_assert(CAMERA_Slot::index == 1, "CAMERA must be at index 1");

    static_assert(RAY_SIZE_COEF_Slot::index == 0, "RAY_SIZE_COEF must be at index 0");
    static_assert(std::is_same_v<RAY_SIZE_COEF_Slot::Type, float>, "RAY_SIZE_COEF must be float");

    VALIDATE_NODE_CONFIG(RaySizeCoefNodeConfig, RaySizeCoefNodeCounts);
};

} // namespace Vixen::RenderGraph
