#include "Ui/UiIcon.h"

#include <cmath>
#include <map>

namespace Vixen::RenderGraph::UiKit {

namespace {

using Line = std::vector<Rml::Vector2f>;

constexpr float kGrid = 12.0f;        // the icons are drawn on a 12 x 12 grid
constexpr float kLineWidth = 1.5f;    // on that grid

Line Circle(float radius) {
    Line line;
    constexpr int kSides = 16;
    for (int i = 0; i <= kSides; ++i) {
        const float angle = 2.0f * 3.14159265f * static_cast<float>(i) / kSides;
        line.push_back({6.0f + radius * std::cos(angle), 6.0f + radius * std::sin(angle)});
    }
    return line;
}

const std::map<std::string, std::vector<Line>, std::less<>>& Icons() {
    static const std::map<std::string, std::vector<Line>, std::less<>> icons = {
        {"up", {{{2.5f, 8.0f}, {6.0f, 4.0f}, {9.5f, 8.0f}}}},
        {"down", {{{2.5f, 4.0f}, {6.0f, 8.0f}, {9.5f, 4.0f}}}},
        {"right", {{{4.0f, 2.5f}, {8.0f, 6.0f}, {4.0f, 9.5f}}}},
        {"add", {{{6.0f, 2.0f}, {6.0f, 10.0f}}, {{2.0f, 6.0f}, {10.0f, 6.0f}}}},
        {"duplicate", {{{2.0f, 2.0f}, {7.0f, 2.0f}, {7.0f, 7.0f}, {2.0f, 7.0f}, {2.0f, 2.0f}},
                       {{5.0f, 10.0f}, {10.0f, 10.0f}, {10.0f, 5.0f}}}},
        {"remove", {{{3.0f, 3.0f}, {9.0f, 9.0f}}, {{9.0f, 3.0f}, {3.0f, 9.0f}}}},
        {"solo", {Circle(4.5f), Circle(0.9f)}},                                                        // a target
        {"provide", {{{1.5f, 6.0f}, {10.0f, 6.0f}}, {{6.5f, 2.5f}, {10.0f, 6.0f}, {6.5f, 9.5f}}}},      // handed on
    };
    return icons;
}

// One straight stroke: a solid core with a one-pixel fade on both sides.
void AddStroke(Rml::Mesh& mesh, Rml::Vector2f from, Rml::Vector2f to, float width, Rml::ColourbPremultiplied color) {
    const Rml::Vector2f along = (to - from).Normalise();
    const Rml::Vector2f across(-along.y, along.x);
    const float half = width * 0.5f;
    from -= along * half;
    to += along * half;
    const float offsets[4] = {-half - 0.5f, -half + 0.5f, half - 0.5f, half + 0.5f};
    const int first = static_cast<int>(mesh.vertices.size());
    for (int side = 0; side < 4; ++side) {
        const Rml::ColourbPremultiplied edge = side == 0 || side == 3 ? Rml::ColourbPremultiplied(0, 0, 0, 0) : color;
        mesh.vertices.push_back({from + across * offsets[side], edge, {}});
        mesh.vertices.push_back({to + across * offsets[side], edge, {}});
    }
    for (int side = 0; side < 3; ++side) {
        const int v = first + side * 2;
        for (const int corner : {0, 1, 2, 2, 1, 3}) mesh.indices.push_back(v + corner);
    }
}

}  // namespace

const std::vector<std::string>& IconNames() {
    static const std::vector<std::string> names = [] {
        std::vector<std::string> out;
        for (const auto& [name, lines] : Icons()) out.push_back(name);
        return out;
    }();
    return names;
}

Rml::Mesh IconMesh(std::string_view name, float size, Rml::ColourbPremultiplied color) {
    Rml::Mesh mesh;
    const auto icon = Icons().find(name);
    if (icon == Icons().end()) return mesh;
    const float scale = size / kGrid;
    for (const Line& line : icon->second)
        for (size_t i = 1; i < line.size(); ++i)
            AddStroke(mesh, line[i - 1] * scale, line[i] * scale, kLineWidth * scale, color);
    return mesh;
}

}  // namespace Vixen::RenderGraph::UiKit
