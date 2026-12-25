#pragma once
#include "Ui/PanelDock.h"  // PanelRect

#include <string>

namespace Rml { class Context; }

namespace Vixen::RenderGraph {

/// The border box (window pixels) of the element with `elementId` in any document of `context`.
/// False when no document shows such an element.
bool FindElementRect(Rml::Context& context, const std::string& elementId, PanelRect& out);

} // namespace Vixen::RenderGraph
