#include "Ui/UiElementRect.h"

#include <RmlUi/Core/Context.h>
#include <RmlUi/Core/Element.h>
#include <RmlUi/Core/ElementDocument.h>

namespace Vixen::RenderGraph {

bool FindElementRect(Rml::Context& context, const std::string& elementId, PanelRect& out) {
    if (elementId.empty()) return false;
    for (int i = 0; i < context.GetNumDocuments(); ++i) {
        Rml::ElementDocument* doc = context.GetDocument(i);
        if (!doc) continue;
        Rml::Element* element = doc->GetElementById(elementId);
        if (!element || !element->IsVisible(true)) continue;  // a hidden document keeps its last box
        const Rml::Vector2f offset = element->GetAbsoluteOffset(Rml::BoxArea::Border);
        const Rml::Vector2f size = element->GetBox().GetSize(Rml::BoxArea::Border);
        if (size.x <= 0.0f || size.y <= 0.0f) continue;
        out = {offset.x, offset.y, size.x, size.y};
        return true;
    }
    return false;
}

} // namespace Vixen::RenderGraph
