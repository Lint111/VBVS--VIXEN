#pragma once
// The kit's icons: line drawings, because the kit's font holds Latin text only and the UI renderer loads no image files.
#include <RmlUi/Core/Mesh.h>

#include <string>
#include <string_view>
#include <vector>

namespace Vixen::RenderGraph::UiKit {

/// The names <ut-icon name="..."> can draw.
const std::vector<std::string>& IconNames();
/// The icon in a square of `size` pixels, with soft edges. Empty for an unknown name.
Rml::Mesh IconMesh(std::string_view name, float size, Rml::ColourbPremultiplied color);

}  // namespace Vixen::RenderGraph::UiKit
