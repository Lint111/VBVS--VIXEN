# ============================================================================
# VIXEN Main Application — driver library (VixenApp) + executable (VIXEN)
# ============================================================================
# The render driver (VulkanApplicationBase + VulkanGraphApplication + the graph build) is built as a
# LIBRARY (VixenApp) so more than one consumer can drive it: the VIXEN executable (main.cpp) and
# external render hosts (e.g. the UNDERTOW vixen/app host that boots the sim, then runs this loop).
# main.cpp is only the exe entry point.

cmake_minimum_required(VERSION 3.15...4.2 FATAL_ERROR)

# All headers (for IDE project generation)
file(GLOB_RECURSE HPP_FILES ${CMAKE_CURRENT_SOURCE_DIR}/include/*.*)

# Generated shader / SDI output directories (referenced by the driver's compile).
set(APP_SHADER_OUTPUT_DIR "${CMAKE_BINARY_DIR}/application/main/generated/shaders")
set(APP_SDI_OUTPUT_DIR "${CMAKE_BINARY_DIR}/application/main/generated/sdi")
# The directory is an include directory of CashSystem, RenderGraph and the targets below, and the
# applications fill it at run time. It must exist before the first compile: the compiler cache
# hashes whether each include directory exists, so a directory that appears after the first test
# run gives a fresh tree and a used tree different keys for every unit that names it.
file(MAKE_DIRECTORY "${APP_SDI_OUTPUT_DIR}")

# FSR3 is an optional provider. The shader compiler is intentionally not tracked in
# the SDK checkout, so a fresh machine defaults to the provider being absent.
set(_vixen_fsr3_shader_compiler
    "${VIXEN_ROOT}/third_party/fidelityfx-sdk-1.1.4/sdk/tools/binary_store/FidelityFX_SC.exe")
if(EXISTS "${_vixen_fsr3_shader_compiler}")
    set(_vixen_fsr3_default ON)
else()
    set(_vixen_fsr3_default OFF)
endif()
option(VIXEN_WITH_FSR3 "Build and offer the FidelityFX FSR3 upscaler" ${_vixen_fsr3_default})
if(VIXEN_WITH_FSR3 AND NOT EXISTS "${_vixen_fsr3_shader_compiler}")
    set(VIXEN_WITH_FSR3 OFF CACHE BOOL "Build and offer the FidelityFX FSR3 upscaler" FORCE)
    set(_vixen_fsr3_reason "shader compiler missing; requested provider disabled")
elseif(VIXEN_WITH_FSR3)
    set(_vixen_fsr3_reason "shader compiler found")
else()
    if(EXISTS "${_vixen_fsr3_shader_compiler}")
        set(_vixen_fsr3_reason "disabled by VIXEN_WITH_FSR3=OFF")
    else()
        set(_vixen_fsr3_reason "shader compiler missing; optional provider defaults off")
    endif()
endif()
if(VIXEN_WITH_FSR3)
    set(_vixen_fsr3_configured 1)
    set(_vixen_fsr3_status ON)
    include("${CMAKE_CURRENT_SOURCE_DIR}/cmake/FidelityFXFsr3.cmake")
else()
    set(_vixen_fsr3_configured 0)
    set(_vixen_fsr3_status OFF)
endif()
message(STATUS "[FSR3] ${_vixen_fsr3_status}: ${_vixen_fsr3_reason}")
target_compile_definitions(VulkanResources PUBLIC
    VIXEN_CONFIGURED_FSR3_UPSCALER=${_vixen_fsr3_configured})

set(VIXEN_APP_SOURCES
    ${CMAKE_CURRENT_SOURCE_DIR}/source/BodyInstanceScene.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/source/VulkanApplicationBase.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/source/VulkanGraphApplication.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/source/VulkanGraphApplicationLifecycle.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/source/VulkanGraphApplicationTeardown.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/source/VulkanGraphApplicationCapture.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/source/VulkanGraphApplicationRecipes.cpp
    # M4: per-subgraph construction TUs (extracted from VulkanGraphApplication.cpp so a
    # node-config edit recompiles only the subgraph that wires it, not the lifecycle code).
    ${CMAKE_CURRENT_SOURCE_DIR}/source/graph/BuildRenderGraph.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/source/graph/BuildRecipeSvoGraph.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/source/graph/BuildRenderGraphDiagnostics.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/source/graph/BuildPresentationGraph.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/source/graph/BuildLightingShadowGraph.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/source/graph/UpscalerModules.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/source/graph/ReconstructionHistory.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/source/graph/BuildUIGraph.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/source/graph/BuildInstancingDemoGraph.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/source/graph/BuildAutoSyncDemoGraph.cpp  # auto-sync P4 M4
    ${CMAKE_CURRENT_SOURCE_DIR}/source/graph/BuildFanInDemoGraph.cpp     # auto-sync P5b M2 fan-in
    ${CMAKE_CURRENT_SOURCE_DIR}/source/graph/HudView.cpp                # View Contract Inc-2: native IView consumer
    ${CMAKE_CURRENT_SOURCE_DIR}/source/graph/HudViewBridge.cpp          # View Contract Inc-2: gaia-free seam for HudView.h (robin_hood ABI isolation)
    ${CMAKE_CURRENT_SOURCE_DIR}/source/graph/BuildingInspectorView.cpp   # step-6 M-ui: relational building-inspector IView consumer
    ${CMAKE_CURRENT_SOURCE_DIR}/source/graph/BuildingInspectorBridge.cpp # step-6 M-ui: gaia-free seam for BuildingInspectorView.h (robin_hood ABI isolation)
    ${CMAKE_CURRENT_SOURCE_DIR}/source/StbImageWriteImpl.cpp            # View Contract Inc-2 Task 5: PNG-capture harness's stb_image_write TU
    ${CMAKE_CURRENT_SOURCE_DIR}/source/PerfCsvWriter.cpp                # Lazy-Procedural-Delta-Baseline Inc1 M4 Task 6b: perf-CSV writer
    ${CMAKE_CURRENT_SOURCE_DIR}/source/FrameCapture.cpp                 # M4b: headless GPU-frame snapshot (CaptureFrameToPng); moved in-tree from the deleted Profiler library, was its only real (non-benchmark) consumer
)
if(VIXEN_WITH_FSR3)
    list(APPEND VIXEN_APP_SOURCES
        ${CMAKE_CURRENT_SOURCE_DIR}/source/graph/Fsr3Upscaler.cpp)
endif()

# ----------------------------------------------------------------------------
# VixenApp: the engine's render driver, as a reusable static library.
# ----------------------------------------------------------------------------
add_library(VixenApp STATIC ${VIXEN_APP_SOURCES} ${HPP_FILES})
target_compile_definitions(VixenApp PRIVATE VIXEN_WITH_FSR3=${_vixen_fsr3_configured})
# BuildRenderGraph.cpp is ~11k lines of graph construction that runs once at startup. At -O3,
# GCC spends 85% of its ~145 s compile optimising it, and every edit to it or to a header it
# includes waits on that. Source options follow the config flags, so this -O1 wins. GCC refuses
# the target's -O3 precompiled header at -O1 (-Winvalid-pch), so the file skips it.
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    set_source_files_properties(${CMAKE_CURRENT_SOURCE_DIR}/source/graph/BuildRenderGraph.cpp
        PROPERTIES COMPILE_OPTIONS "$<$<NOT:$<CONFIG:Debug>>:-O1>"
                   SKIP_PRECOMPILE_HEADERS ON)
endif()

# The shared bake-artifact store is keyed on the code that drives the bake: BuildRenderGraph.cpp
# (the SVO side is fingerprinted by SVO itself). See cmake/VixenSourceFingerprint.cmake.
include("${VIXEN_ROOT}/cmake/VixenSourceFingerprint.cmake")
vixen_source_fingerprint(BuildRenderGraphFingerprint
    HEADER "${CMAKE_CURRENT_BINARY_DIR}/generated/BuildRenderGraphFingerprint.h"
    CONSTANT Vixen::kBuildRenderGraphFingerprint
    FILES "${CMAKE_CURRENT_SOURCE_DIR}/source/graph/BuildRenderGraph.cpp"
          "${CMAKE_CURRENT_SOURCE_DIR}/source/graph/BuildRecipeSvoGraph.cpp")
# BakeArtifactCache.h (SVO) includes the SVO fingerprint header, so order it before this target too.
add_dependencies(VixenApp BuildRenderGraphFingerprint SvoGeneratorFingerprint)
target_include_directories(VixenApp PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/generated")

# ----------------------------------------------------------------------------
# M3: generate the node-usage manifest by scanning the graph-builder TUs and registered module
# groups compiled into VixenApp above for AddNode<T>(...) call sites (Graph-Derived-Node-Linkage-
# Spec-2026-07 §2.2). Module interiors must be included so their registered node types are linked.
# ----------------------------------------------------------------------------
# Scan every registered app source: adding a module to VIXEN_APP_SOURCES is the only step (T-2859).
vixen_generate_node_manifest(
    ${CMAKE_BINARY_DIR}/generated/node_manifest.cmake
    SOURCES
        ${VIXEN_APP_SOURCES}
        # The generated-system runner adds its own nodes (allocations, the sampled-view sampler).
        ${VIXEN_ROOT}/libraries/RenderGraph/include/Nodes/GeneratedSystemStage.h
)

# Application include dir is PUBLIC so consumers get VulkanGraphApplication.h, Headers.h, etc.
target_include_directories(VixenApp PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
# SDI / generated-header search paths used while compiling the driver (first found wins).
# Semantic-wiring S1: BuiltAssets/GeneratedIncludes (the frozen 2025 artifact set)
# retired — committed SDI now lives ONLY in generated/sdi/merged (drift-gated).
target_include_directories(VixenApp PRIVATE
    ${VIXEN_ROOT}/generated/sdi
    ${CMAKE_BINARY_DIR}/application/main/generated/sdi
    ${APP_SDI_OUTPUT_DIR}
)

# Engine libraries are PUBLIC so consumers (VIXEN exe, render hosts) link them transitively.
# NOTE: RenderGraph's node linkage (RenderGraphNodes, whole-archived, all ~54 node types) is
# intentionally NOT linked here. Inc-1 M4 (Graph-Derived-Node-Linkage-Spec-2026-07 §2.3) scopes
# VixenApp to only the node OBJECT libraries its own graph builders (the Build*.cpp sources
# scanned into node_manifest.cmake above) actually use — see vixen_link_used_nodes() call below.
# RenderGraphCore (the non-node graph engine) is still needed unconditionally.
target_link_libraries(VixenApp PUBLIC
    RenderGraphCore
    CashSystem
    VulkanResources
    Logger
    stb   # FrameCapture.cpp: stb_image_write.h / stb_image_resize2.h (headless PNG snapshot)
    ${VULKAN_LIB_LIST}
    glm::glm
)
if(VIXEN_WITH_FSR3)
    target_link_libraries(VixenApp PUBLIC FidelityFXFsr3VK)
endif()

# Inc-1 M4: scoped node linkage — VixenApp links only the RenderGraphNode_<Name> OBJECT
# libraries named in the manifest generated above, not the full unscoped RenderGraph facade.
vixen_link_used_nodes(VixenApp MANIFEST_FILE ${CMAKE_BINARY_DIR}/generated/node_manifest.cmake)

if(BUILD_TESTS)
    target_compile_definitions(VixenApp PRIVATE VIXEN_CAPTURE_TEST_HOOKS=1)
endif()

# View Contract Inc-2 Task 5: stb_image_write.h (Debug/RenderTargetReadback.h's PNG writer, called
# from VulkanGraphApplication::CaptureHudFrameToPng) -- not transitively provided by RenderGraph.
# Mirrors application/editor/CMakeLists.txt's identical guard.
if(TARGET stb)
    target_link_libraries(VixenApp PRIVATE stb)
endif()

# VULKAN_LIB_LIST carries the glslang/SPIRV-Tools static libs BY NAME (e.g. -lSPIRV-Tools), and is
# PUBLIC above so it propagates to consumers — but their search directory is set at the engine root
# via directory-scoped link_directories(), which does NOT propagate to an external consumer (a render
# host in a sibling directory then can't resolve -lSPIRV-Tools). Expose it as a PUBLIC link directory
# on the target so any consumer of VixenApp inherits the -L. (The VIXEN exe, a subdirectory, already
# inherits the directory-scoped one; this is harmless there and load-bearing for external hosts.)
if(DEFINED VULKAN_PATH)
    if(CMAKE_SYSTEM_NAME MATCHES "Windows")
        target_link_directories(VixenApp PUBLIC ${VULKAN_PATH}/Bin ${VULKAN_PATH}/Lib)
    else()
        target_link_directories(VixenApp PUBLIC ${VULKAN_PATH}/lib)
    endif()
endif()

target_compile_definitions(VixenApp PRIVATE
    VIXEN_SHADER_SOURCE_DIR="${VIXEN_SHADER_SOURCE_DIR}"
    VIXEN_SHADER_OUTPUT_DIR="${APP_SHADER_OUTPUT_DIR}"
    VIXEN_SDI_OUTPUT_DIR="${APP_SDI_OUTPUT_DIR}"
    # Inc0 M5: BodyInstanceRayMarch.comp's #include "recipe/SdfCoreKernels.g.glsl" resolves
    # under libraries/SVO/shaders (a DIFFERENT tree than VIXEN_SHADER_SOURCE_DIR above, which
    # points at the top-level shaders/ directory) — its own absolute compile-time define,
    # same convention. Use VIXEN_ROOT (NOT CMAKE_SOURCE_DIR) per the engine-root rule in the
    # top-level CMakeLists.txt: under the undertow vixen/ super-build CMAKE_SOURCE_DIR is the
    # super-build root (.../vixen), so CMAKE_SOURCE_DIR resolved to a non-existent path and the
    # render host failed shader preprocessing on the recipe/ include; VIXEN_ROOT is the engine
    # tree in both standalone and nested builds.
    VIXEN_SVO_SHADER_SOURCE_DIR="${VIXEN_ROOT}/libraries/SVO/shaders"
)

# WSL2 GPU Vulkan: pass the provisioned Mesa Dozen ICD path (set by cmake/ProvisionWslVulkan.cmake at
# top-level configure, which runs before this subdirectory). Empty/undefined off WSL, in which case
# VulkanGraphApplication's SelectWslGpuIcd() helper compiles to a no-op.
if(VIXEN_WSL_DZN_ICD)
    target_compile_definitions(VixenApp PRIVATE VIXEN_WSL_DZN_ICD="${VIXEN_WSL_DZN_ICD}")
endif()

set_property(TARGET VixenApp PROPERTY CXX_STANDARD 23)
set_property(TARGET VixenApp PROPERTY CXX_STANDARD_REQUIRED ON)
set_property(TARGET VixenApp PROPERTY C_STANDARD 23)
set_property(TARGET VixenApp PROPERTY C_STANDARD_REQUIRED ON)
set_target_properties(VixenApp PROPERTIES FOLDER "Application")

if(MSVC)
    # BuildRenderGraph.cpp exceeds MSVC's default object section limit on native Release builds.
    target_compile_options(VixenApp PRIVATE /FS /bigobj)
endif()

if(USE_PRECOMPILED_HEADERS)
    # Keep the application PCH owned by this domain. Core/Headers.h is a broad
    # library header and must not be the application's public compilation seam.
    target_precompile_headers(VixenApp PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/VixenAppPch.h")
    message(STATUS "VixenApp: Precompiled headers enabled (using VixenAppPch.h)")
endif()

if(WIN32)
    source_group("include" REGULAR_EXPRESSION "include/*")
    source_group("source" REGULAR_EXPRESSION "source/*")
endif()

# ----------------------------------------------------------------------------
# VIXEN: the executable entry point; links the shared driver.
# ----------------------------------------------------------------------------
add_executable(VIXEN ${CMAKE_CURRENT_SOURCE_DIR}/source/main.cpp)
# Inc-1 M4: must whole-archive VixenApp, not link it plainly, or the scoped node OBJECT libs
# merged into VixenApp.lib get dropped at this link step -- see cmake/VixenNodeLinkage.cmake.
vixen_whole_archive_link_vixen_app(VIXEN PRIVATE)

set_property(TARGET VIXEN PROPERTY RUNTIME_OUTPUT_DIRECTORY ${VIXEN_BINARIES_DIR})
set_property(TARGET VIXEN PROPERTY RUNTIME_OUTPUT_DIRECTORY_DEBUG ${VIXEN_BINARIES_DIR})
set_property(TARGET VIXEN PROPERTY RUNTIME_OUTPUT_DIRECTORY_RELEASE ${VIXEN_BINARIES_DIR})
set_property(TARGET VIXEN PROPERTY RUNTIME_OUTPUT_DIRECTORY_MINSIZEREL ${VIXEN_BINARIES_DIR})
set_property(TARGET VIXEN PROPERTY RUNTIME_OUTPUT_DIRECTORY_RELWITHDEBINFO ${VIXEN_BINARIES_DIR})
set_property(TARGET VIXEN PROPERTY CXX_STANDARD 23)
set_property(TARGET VIXEN PROPERTY CXX_STANDARD_REQUIRED ON)
set_target_properties(VIXEN PROPERTIES FOLDER "Application")

if(MSVC)
    target_compile_options(VIXEN PRIVATE /FS)
endif()

message(STATUS "VIXEN: Shaders compile at runtime from ${VIXEN_SHADER_SOURCE_DIR}")
message(STATUS "VIXEN: Generated shader files output to ${APP_SHADER_OUTPUT_DIR}")
message(STATUS "VIXEN: SDI headers output to ${APP_SDI_OUTPUT_DIR}")

# ============================================================================
# Runtime DLL dependencies + assets (staged next to the executable)
# ============================================================================

# Mirror the fresh executable into VIXEN_ROOT/binaries/ (source-tree, gitignored) so
# hand-rolled capture .bat scripts that run the relative path "binaries\VIXEN.exe" from
# VIXEN_ROOT never silently read a stale copy left over from an earlier build. This
# directory is NOT CMAKE_BINARY_DIR/binaries (the real build output, $<TARGET_FILE_DIR:VIXEN>)
# and CMake never touched it before this command -- a real, confirmed staleness gap (Inc3
# M8 Task 21, 2026-07-11): the two paths could silently diverge with no build-system link
# between them, and no existing .bat script copied the fresh build forward on its own.
add_custom_command(TARGET VIXEN POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E make_directory
        ${VIXEN_ROOT}/binaries
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        $<TARGET_FILE:VIXEN>
        ${VIXEN_ROOT}/binaries/
    COMMENT "Mirroring VIXEN.exe into VIXEN_ROOT/binaries/ for relative-path capture scripts"
)
set_property(TARGET VIXEN PROPERTY VIXEN_RUNTIME_DLL_DESTINATIONS "${VIXEN_ROOT}/binaries")

# Copy the UI assets next to the executable so the RmlUi demo is self-contained
# (the app loads them via the relative path "assets/ui/..."). Uses the shared
# vixen_stage_assets helper (cmake/VixenAssets.cmake) so consumers stage assets the same
# way without hand-writing a POST_BUILD copy [FR-10]. Path is rooted at VIXEN_ROOT (not
# CMAKE_SOURCE_DIR) so it resolves when the engine is add_subdirectory'd into a super-build.
vixen_stage_assets(VIXEN ${VIXEN_ROOT}/libraries/RenderGraph/assets DEST assets)

# ----------------------------------------------------------------------------
# test_fail_scenario_sweep: boots the real VixenApp graph under gtest. Configured HERE (not from
# libraries/RenderGraph/tests/) because it links VixenApp, which only exists once this file has
# run — see FailScenarios/test_fail_scenario_sweep.cmake for why.
# ----------------------------------------------------------------------------
include(${VIXEN_ROOT}/libraries/RenderGraph/tests/FailScenarios/test_fail_scenario_sweep.cmake)
include(${CMAKE_CURRENT_LIST_DIR}/tests/test_app_run_tick.cmake)
include(${CMAKE_CURRENT_LIST_DIR}/tests/test_perf_csv_tick_gap.cmake)
include(${CMAKE_CURRENT_LIST_DIR}/tests/test_hud_view.cmake)
include(${CMAKE_CURRENT_LIST_DIR}/tests/test_view_blob_equiv.cmake)
include(${CMAKE_CURRENT_LIST_DIR}/tests/test_headless_ui_graph.cmake)
include(${CMAKE_CURRENT_LIST_DIR}/tests/test_headless_cornell_graph.cmake)
include(${CMAKE_CURRENT_LIST_DIR}/tests/test_headless_starfield_graph.cmake)
include(${CMAKE_CURRENT_LIST_DIR}/tests/test_lookdev_capture.cmake)
include(${CMAKE_CURRENT_LIST_DIR}/tests/test_load_scenario.cmake)
include(${CMAKE_CURRENT_LIST_DIR}/tests/test_recipe_edit_bench.cmake)
include(${CMAKE_CURRENT_LIST_DIR}/tests/test_recipe_preview_fence.cmake)
include(${CMAKE_CURRENT_LIST_DIR}/tests/test_planet_capture.cmake)
include(${CMAKE_CURRENT_LIST_DIR}/tests/test_cel_shading_graph.cmake)
include(${CMAKE_CURRENT_LIST_DIR}/tests/test_traversal_capture.cmake)
include(${CMAKE_CURRENT_LIST_DIR}/tests/test_upscaler_selection.cmake)
include(${CMAKE_CURRENT_LIST_DIR}/tests/test_aa_selection.cmake)
if(VIXEN_WITH_FSR3)
    include(${CMAKE_CURRENT_LIST_DIR}/tests/test_fsr3_record_status.cmake)
endif()
vixen_schedule_runtime_dlls_for_current_directory()
include(${CMAKE_CURRENT_LIST_DIR}/tests/test_run_data_paths.cmake)
