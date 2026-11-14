#pragma once

#include <glm/glm.hpp>

// Native carrier layouts for the generated render-system C++ face. The kernel
// owns the declaration and the generated writer/dispatch; this header is the
// consumer-side representation needed by the current C++ compilation boundary.
namespace yeroket::render {

struct Camera { glm::vec3 direction{}; };
struct Color { glm::vec3 value{}; };
struct Normal { glm::vec3 value{}; };
struct Roughness { float value{}; };
struct Metallic { float value{}; };
struct Emission { float value{}; };
struct Material { float value{}; };
struct CelProfile {
    float ambient{};
    float shadowThreshold{};
    float litThreshold{};
    float shadowValue{};
    float litValue{};
};
struct LightSet {
    glm::vec3 direction{};
    glm::vec3 radiance{};
    float ambient{};
};
struct ShadedRadiance { glm::vec3 value{}; };

} // namespace yeroket::render
