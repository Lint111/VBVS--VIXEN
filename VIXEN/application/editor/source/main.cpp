#include "EditorApplication.h"
#include "Settings/RenderSettings.h"
#include "VulkanGlobalNames.h"
#include "EditorVulkan.h"
#include <Logger.h>
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <string>

#ifndef VIXEN_EDITOR_DEFAULT_DOCUMENT
#error "VIXEN_EDITOR_DEFAULT_DOCUMENT must be defined by CMake"
#endif

int main(int argc, char** argv) {
    ConfigureEditorVulkan();
    VIXEN_LOGGER_APPLY_ENV_LEVEL(Vixen::Log::LogLevel::LOG_INFO);

    std::shared_ptr<Vixen::Log::Logger> mainLogger;
    VIXEN_LOGGER_CREATE(mainLogger, "editor_main", true);
    VIXEN_LOGGER_SET_TERMINAL(mainLogger, true);

    // Consume the same settings flag as the player before selecting the loose document.
    std::string settingsError;
    if (!Vixen::RenderGraph::ConsumeRenderSettingsArgument(argc, argv, /*strict=*/false, settingsError)) {
        VIXEN_LOG_ERROR(mainLogger, settingsError);
        return 2;
    }

    // R765: VIXEN_EDITOR_PACK=<pack root holding manifest.utdl> with VIXEN_EDITOR_PACK_SCHEMA=<the
    // generated pack schema, schemas.json> makes the editor browse that pack's render-recipe documents.
    // It opens the first one by id; the OpenRecipe action opens any other, and Save writes the open
    // document back into the pack. Without a pack the editor edits a loose document as before.
    const char* packRoot = std::getenv("VIXEN_EDITOR_PACK");
    const bool packMode = packRoot != nullptr && *packRoot != '\0';
    const std::string documentPath = (argc > 1) ? std::string(argv[1])
                                     : packMode ? std::string()
                                                : std::string(VIXEN_EDITOR_DEFAULT_DOCUMENT);

    auto app = std::make_unique<EditorApplication>(documentPath);

    // Editor-specific: must run before Initialize()/Prepare() (Run() only owns the lifecycle
    // from Initialize() onward).
    if (packMode) {
        const char* schemaPath = std::getenv("VIXEN_EDITOR_PACK_SCHEMA");
        if (schemaPath == nullptr || *schemaPath == '\0') {
            VIXEN_LOG_ERROR(mainLogger, "VIXEN_EDITOR_PACK requires VIXEN_EDITOR_PACK_SCHEMA (the pack's generated schemas.json)");
            return -1;
        }
        if (!app->ConfigurePack(packRoot, schemaPath)) {
            VIXEN_LOG_ERROR(mainLogger, "Failed to open pack: " + app->LastEditorError());
            return -1;
        }
    }
    if (!documentPath.empty()) {
        VIXEN_LOG_INFO(mainLogger, "vixen_editor: document = " + documentPath);
        if (!app->LoadDocument(documentPath)) {
            VIXEN_LOG_ERROR(mainLogger, "Failed to load document: " + app->LastEditorError());
            return -1;
        }
    } else {
        if (app->Pack().Recipes().empty()) {
            VIXEN_LOG_ERROR(mainLogger, "Pack " + app->Pack().PackRoot() + " lists no render-recipe documents");
            return -1;
        }
        const std::string& first = app->Pack().Recipes().front().id;
        VIXEN_LOG_INFO(mainLogger, "vixen_editor: pack recipe = " + first);
        if (!app->OpenPackRecipe(first)) {
            VIXEN_LOG_ERROR(mainLogger, "Failed to open pack recipe " + first + ": " + app->LastEditorError());
            return -1;
        }
    }

    // Inc-2b M3: VIXEN_EXIT_AFTER_FRAMES=<n> -- close cleanly after n frames, mirroring
    // application/main/source/main.cpp's identical knob (same env name, same semantics: a
    // frame-counted clean exit through the normal DeInitialize() path, not a window-close
    // event). Needed so an unattended scripted run (VIXEN/temp/run_editor_script.bat) can
    // self-terminate -- without this the editor's own main.cpp had no exit knob at all and a
    // scripted windowed gate would hang forever waiting for a window the harness never closes.
    uint64_t exitAfterFrames = 0;
    if (const char* env = std::getenv("VIXEN_EXIT_AFTER_FRAMES")) {
        exitAfterFrames = static_cast<uint64_t>(std::strtoull(env, nullptr, 10));
    }

    // Engine-owned loop: Initialize -> Prepare -> loop -> DeInitialize. No frame-timer for the
    // editor. All lifecycle + the try/catch boundary now live in Run().
    return app->Run({ .exitAfterFrames = exitAfterFrames });
}
