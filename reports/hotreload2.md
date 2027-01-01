# Recipe hot reload · hotreload2

placement: VIXEN owns publication of generic renderer registries. The editor session test uses its existing pack watcher, AppFlow channel and offscreen device. The nesting guard and the edit scheduler share the registry's list of invocation, march variant and composition block references.

## Behavior

A draft is available to validate other drafts. The renderer keeps reading its published registry while analysis, compilation and reader activation are pending. A failed edit retains a per-id diagnostic through RecipeEditError. A successful unrelated publication cannot erase it. Editing the failed row or a transitive dependency schedules it again. The existing explicit retry of the last failed request is still available. A blocked caller keeps its published program until it can be analysed against the repaired dependency. A rejected new row has no published entry.

When a coalesced build fails without identifying the culprit, the frame owner schedules separate worker builds in dependency order. This can take additional compilations after failure. Successful batches retain a single swap. No timing or profiling runs were made.

## Baseline and checks

The assigned branch started at 7941bf441 and fast-forwarded to origin/wave/authoring-convergence at 16c0b234ead614cb23b72cef1ab2b35266858e47. The pre-witness merge was already up to date. There was no CodeGraph index. cmd.exe was absent from PATH. The workstation had Windows interop, but its Windows shared dependency store was absent. This C++ lane used the WSL Release preset and the hotreload1 target baseline. No Undertow wizard inputs changed.

Job identifiers below are suffix prefixes in `/home/liory/scripts/codex-runs/codex-hotreload2-0101.jobs/20270101T104750Z-709959-*.log`. All builds and tests used lane-job.sh and the live box queue with agent hotreload2.

| Job | Evidence |
|---|---|
| 76660056 | Unchanged configure exited 1 in Text. `env VIXEN_FETCHCONTENT_CACHE="$PWD/.tmp/fetch" cmake -S VIXEN --preset vixen-wsl -DBUILD_TESTS=ON -DFETCHCONTENT_FULLY_DISCONNECTED=ON` derived the wrong provider root for a flat worktree. |
| 735580c5 | Recovery A set `UNDERTOW_ROOT=/home/liory/projects/undertow` for configure and builds. Both generated text shader files existed. Shared dependency sources and tracked pin 8e0c03a85 were used. No clones observed. B needed no regeneration and C excluded no failed gate. |
| 3757d63d, fb366242 | Fresh VixenApp, vixen_editor, vixen_editor_session, preview fence, recipe codegen, GLSL and procedural render built. 21 passed, 9 Dozen skips. |
| 36630c06, 53650263 | Extracted original pending behavior. Both RecipeEdits cases failed at B publication, with three attempts of A. The CPU tests simulate analysis and compilation outcomes at the publication boundary. |
| cf13c474, 920a4d42 | First fix plus registry and nested invocation checks. 49 passed, 9 skipped. |
| d58e14a1, 94a29ba7, 8b6d626a | The offscreen session passed at 500×500, 1024×640 and with the top-down fixture. The inspector and status changed, but the viewport was black. The camera diagnostic confirmed a 364×612 viewport. |
| bfc714c4 | Rebuilt after adding scene readback, avoiding repeated copies for ordinary batches and handling whole-request failures. |
| e0b936c7 | Already running on laptop when work moved to ws. Session passed with HDR exposure off and Lambert+GGX selected. The five pre-composite PNGs were all black and identical (SHA-256 prefix 220c6e47). |
| c3f9c7d7, f4db0b8d, 48806ebb | On ws the same offline configure failed at glm, exit 1. The shared store contained only SharedSources.cmake. Transferred the baseline's 18 cached source trees and the provider with rsync to the ws worktree. Configure passed with `UNDERSET_SOURCE_STORE="$PWD/.tmp/hotreload2/sources"`. No origin push or primary checkout edits. |
| ea06d3f8, 90438eb5 | ws built the six affected test executables, VixenApp, editor and session. 49 passed including all three RecipeEdits checks and the procedural render smoke. Nine other procedural GPU cases skipped under Dozen. |
| 144ebbbf, 11372463 | The windowed fixture built but exited 1 during Prepare. It had skipped the editor entry point's Vulkan extension initialization, so vkCreateSwapchainKHR was missing. |
| 8020006b | Rebuilt both editor entry points with shared Vulkan initialization on ws. |
| c7f76798 | Windowed session passed on ws. The cube and held cube had identical silhouettes. The wide box retained its silhouette through the malformed save. The independent edit produced the tall box. |
| 8018e8c7 | Rebuilt the editor, session and scoped tests after invalidating superseded drafts before the next poll. The final ws merge of origin/wave/authoring-convergence was already up to date at base 16c0b234e. |
| c6441a9a | Final targeted CTest on ws. 49 passed, 9 skipped, 0 failed across six executables. |
| 4bc8ba4c | Final windowed editor session on ws passed, including a superseded repair of the rejected renderer id. |

## Running editor evidence

One 1280×720 hidden X11 window on ws ran the native C++ EditorApplication under WSL Vulkan/Dozen. The test edited the open pack's first.vxdt while the frame loop ran, held the swap, released it, then saved a malformed layer name. After forcing a compile rejection for a separate renderer id, it repaired the document with new dimensions. The unrelated id still had an error and no live entry. Finally it corrected that id, superseded the in-flight sphere and checked the live radius and analysed bounds.

| Editor frame | Visible result | Foreground pixels | Mask changes from previous |
|---|---|---:|---:|
| [Before](hotreload2/before.png) | Original cube | 100501 | — |
| [Held](hotreload2/held.png) | Inspector has new dimensions, cube still drawn | 100501 | 0 |
| [Published](hotreload2/changed.png) | Wide box | 123172 | 66435 |
| [Broken save](hotreload2/broken.png) | RecipeText error, wide box retained | 123172 | 0 |
| [Independent edit](hotreload2/independent.png) | Tall box while the separate id remains rejected | 119103 | 120761 |

The foreground mask uses red > 165 in x=345…959, y=0…690 to separate this light object from its blue background. Both the scene and swapchain yielded the same counts. Dithering varies, so these are silhouette comparisons. The five linked swapchain frames include the status and inspector.

To reproduce, run `./vixen_editor_session --gtest_filter=EditorSession.RecipeEditsSurviveAnUnrelatedRejection` from build/wsl/binaries through the GPU queue with the generated editor CTest Vulkan and loader environment, DISPLAY=:0, VIXEN_HIDDEN_WINDOW=1, VIXEN_EDITOR_OFFSCREEN_CAPTURE=0, VIXEN_WINDOW_WIDTH=1280, VIXEN_WINDOW_HEIGHT=720 and VIXEN_RECIPE_EDIT_PICTURES pointing to an existing output directory. The direct session is disabled in Dozen's default CTest selection.

Headless limits include physical keyboard and mouse interaction, a visible desktop and native Windows driver behavior. The session used file saves and AppFlow. The editor routes open documents through one preview slot, so the second rejection used the renderer API and the existing forced compile failure hook. The malformed file was real. The test did not induce a driver compiler crash or prove uninterrupted output on every frame. The cause of the black laptop offscreen scene remains unclassified.

## LANDABLE NOW

- 89e8c342a isolates edits and adds the CPU and editor checks.
- a2bbf2a52 and 3e9c0324d enable windowed sessions with shared Vulkan setup.
- d8d482a46 invalidates superseded snapshots and verifies the latest repair. The final tests and pictures cover all four commits together.

## CONSOLIDATION ISSUES (non-facade deltas this lane needed)

- proposed: Resolve the Undertow text provider from flat .codex-worktrees lanes
- proposed: Provide a queued Dozen editor-session smoke selection
- proposed: Populate the ws native source store before offline VIXEN builds
- proposed: Share editor Vulkan setup and expose a windowed session option
- proposed: Detect empty editor scene readbacks before accepting GPU captures
