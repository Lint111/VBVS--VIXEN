# ============================================================================
# vixen_editor — Inc1 VoxelDocument authoring app (load -> render -> toggle -> save)
# ============================================================================
# Links the shared VixenApp driver library (built by application/main/CMakeLists.txt) so it
# reuses the whole engine graph/lifecycle unmodified; only EditorApplication (a
# VulkanGraphApplication subclass) and its own UI document are new.

cmake_minimum_required(VERSION 3.15...4.2 FATAL_ERROR)

add_executable(vixen_editor
    ${CMAKE_CURRENT_SOURCE_DIR}/source/main.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/source/EditorApplication.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/source/AppFlowChannel.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/source/AppFlowReadback.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/source/EditorLayersViewBridge.cpp
)

target_include_directories(vixen_editor PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)

# Inc-1 M4: must whole-archive VixenApp, not link it plainly, or the scoped node OBJECT libs
# merged into VixenApp.lib get dropped at this link step -- see cmake/VixenNodeLinkage.cmake.
# Side effect of whole-archiving: vixen_editor's own StbImageWriteImpl.cpp (a second
# STB_IMAGE_WRITE_IMPLEMENTATION TU) used to coexist with VixenApp's copy only because plain
# (non-whole-archive) linking meant archive-member-selection never actually pulled VixenApp's
# copy in (vixen_editor's own copy already satisfied every reference). Whole-archiving forces
# BOTH copies in -> LNK2005 duplicate symbols. Fixed by deleting vixen_editor's redundant copy
# above (VixenApp already provides EXACTLY one implementation of stb_image_write.h, and
# whole-archiving now guarantees it's actually linked in, unconditionally).
vixen_whole_archive_link_vixen_app(vixen_editor PRIVATE)
# Inc-B (View-Model-Binding-Inc-B-Plan-2026-07.md): the editor now owns a live GaiaVoxelWorld
# (EditorApplication::gaiaWorld_) for the Gaia-backed layer-mask provider + reconcile -- previously
# vixen_editor only pulled gaia.h TRANSITIVELY via SVO's octree headers (VixenApp), never linked
# the library that actually instantiates a World.
target_link_libraries(vixen_editor PRIVATE AppFlow GaiaVoxelWorld::GaiaVoxelWorld VoxelDocument)
if(WIN32)
    target_link_libraries(vixen_editor PRIVATE ws2_32)
endif()

# Default document path (no argv[1]) resolves relative to the source-tree BuiltAssets dir, not
# the exe's CWD -- so `vixen_editor` works from any working directory.
target_compile_definitions(vixen_editor PRIVATE
    VIXEN_EDITOR_DEFAULT_DOCUMENT="${VIXEN_RECIPE_DOCUMENT_DIR}/sample_tri_layer.vxd"
    VIXEN_EDITOR_APPFLOW_PATH="${VIXEN_ROOT}/libraries/AppFlow/assets/AppFlow.appflow")

set_property(TARGET vixen_editor PROPERTY RUNTIME_OUTPUT_DIRECTORY ${VIXEN_BINARIES_DIR})
set_property(TARGET vixen_editor PROPERTY RUNTIME_OUTPUT_DIRECTORY_DEBUG ${VIXEN_BINARIES_DIR})
set_property(TARGET vixen_editor PROPERTY RUNTIME_OUTPUT_DIRECTORY_RELEASE ${VIXEN_BINARIES_DIR})
set_property(TARGET vixen_editor PROPERTY RUNTIME_OUTPUT_DIRECTORY_MINSIZEREL ${VIXEN_BINARIES_DIR})
set_property(TARGET vixen_editor PROPERTY RUNTIME_OUTPUT_DIRECTORY_RELWITHDEBINFO ${VIXEN_BINARIES_DIR})
set_property(TARGET vixen_editor PROPERTY CXX_STANDARD 23)
set_property(TARGET vixen_editor PROPERTY CXX_STANDARD_REQUIRED ON)
set_target_properties(vixen_editor PROPERTIES FOLDER "Application")

if(MSVC)
    target_compile_options(vixen_editor PRIVATE /FS /bigobj)
endif()

# Stage the shared RmlUi UI assets (fonts + the editor panel documents, editor.rcss and dock.rml live beside hud.rml/demo.rml
# in libraries/RenderGraph/assets/ui) next to the executable, same helper + same source dir as
# application/main so VIXEN_UI_ASSET_SOURCE_DIR's compiled-in fallback and the staged copy agree.
vixen_stage_assets(vixen_editor ${VIXEN_ROOT}/libraries/RenderGraph/assets DEST assets)
add_dependencies(vixen_editor vixen_recipe_tool vixen_recipe_documents)

# An in-process editor test: the sources and link line of vixen_editor without main.cpp, plus one gtest driver.
function(vixen_add_editor_session_test target driver)
    add_executable(${target}
        ${CMAKE_CURRENT_SOURCE_DIR}/tests/${driver}
        ${CMAKE_CURRENT_SOURCE_DIR}/source/EditorApplication.cpp
        ${CMAKE_CURRENT_SOURCE_DIR}/source/AppFlowChannel.cpp
        ${CMAKE_CURRENT_SOURCE_DIR}/source/AppFlowReadback.cpp
        ${CMAKE_CURRENT_SOURCE_DIR}/source/EditorLayersViewBridge.cpp
    )
    target_include_directories(${target} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
    vixen_whole_archive_link_vixen_app(${target} PRIVATE)
    target_link_libraries(${target} PRIVATE AppFlow GaiaVoxelWorld::GaiaVoxelWorld VoxelDocument GTest::gtest_main)
    if(WIN32)
        target_link_libraries(${target} PRIVATE ws2_32)
    endif()
    target_compile_definitions(${target} PRIVATE
        VIXEN_EDITOR_SAMPLE_TEXT="${VIXEN_ROOT}/BuiltAssets/documents/sample_tri_layer.vxdt"
        VIXEN_EDITOR_DEFAULT_DOCUMENT="${VIXEN_RECIPE_DOCUMENT_DIR}/sample_tri_layer.vxd"
        VIXEN_EDITOR_APPFLOW_PATH="${VIXEN_ROOT}/libraries/AppFlow/assets/AppFlow.appflow")
    foreach(_cfg "" _DEBUG _RELEASE _MINSIZEREL _RELWITHDEBINFO)
        set_property(TARGET ${target} PROPERTY RUNTIME_OUTPUT_DIRECTORY${_cfg} ${VIXEN_BINARIES_DIR})
    endforeach()
    set_property(TARGET ${target} PROPERTY CXX_STANDARD 23)
    set_property(TARGET ${target} PROPERTY CXX_STANDARD_REQUIRED ON)
    set_target_properties(${target} PROPERTIES FOLDER "Tests/Application")
    if(MSVC)
        target_compile_options(${target} PRIVATE /FS /bigobj)
    endif()
    vixen_stage_assets(${target} ${VIXEN_ROOT}/libraries/RenderGraph/assets DEST assets)
    add_dependencies(${target} vixen_recipe_tool vixen_recipe_documents)
endfunction()

if(BUILD_TESTS AND TARGET GTest::gtest_main)
    # One CTest entry per case: a session owns the process's device and ends with its teardown.
    vixen_add_editor_session_test(vixen_editor_session test_editor_session.cpp)
    # The cases come from the source, so a new one cannot be left out.
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS tests/test_editor_session.cpp)
    file(STRINGS tests/test_editor_session.cpp VIXEN_EDITOR_SESSION_CASES REGEX "^TEST_F\\(EditorSession, ")
    list(TRANSFORM VIXEN_EDITOR_SESSION_CASES REPLACE "^TEST_F\\(EditorSession, ([A-Za-z0-9_]+)\\).*" "\\1")
    foreach(_case IN LISTS VIXEN_EDITOR_SESSION_CASES)
        add_test(NAME EditorSession.${_case}
            COMMAND vixen_editor_session --gtest_filter=EditorSession.${_case})
        vixen_set_suite_properties(RenderGraph GPU TESTS EditorSession.${_case})
        set_tests_properties(EditorSession.${_case} PROPERTIES
            WORKING_DIRECTORY "$<TARGET_FILE_DIR:vixen_editor_session>" TIMEOUT 600)
    endforeach()

    # P1-a (B8): edit-every-frame benchmark. Benchmark builds only (R889); never registered with CTest.
    if(UNDERSET_NATIVE_BENCHMARK)
        vixen_add_editor_session_test(vixen_editor_edit_every_frame test_editor_edit_every_frame.cpp)
    endif()
endif()

# GPU fixtures share one Dozen device with up to four queued shards; a producer measured at 32 s idle
# took 148-180 s under load (T-6127). Timeouts only bound hangs, so scale every producer's idle-tuned
# limit by this factor instead of tuning each number: -DVIXEN_GPU_FIXTURE_TIMEOUT_FACTOR=1 restores them.
set(VIXEN_GPU_FIXTURE_TIMEOUT_FACTOR 3 CACHE STRING "Multiplier on GPU capture-producer CTest timeouts")
function(vixen_gpu_fixture_timeout out_var idle_seconds)
    math(EXPR _scaled "${idle_seconds} * ${VIXEN_GPU_FIXTURE_TIMEOUT_FACTOR}")
    set(${out_var} ${_scaled} PARENT_SCOPE)
endfunction()

# Linux producers delete their own generated PNGs first and require every expected frame afterwards,
# so a failed run can never leave the previous run's bytes looking like a fresh witness (T-4355).
# Args: <capture_dir var in the bash snippet> <glob> <frames...>
function(vixen_fresh_capture_shell out_var glob_pattern)
    set(_frames ${ARGN})
    list(JOIN _frames " " _frame_list)
    set(${out_var}_CLEAN "rm -f \"\${capture_dir}\"/${glob_pattern}*.png" PARENT_SCOPE)
    set(${out_var}_CHECK "for frame in ${_frame_list}; do test -s \"\${capture_dir}/${glob_pattern}\${frame}.png\" || { echo \"stale or missing capture ${glob_pattern}\${frame}.png in \${capture_dir}: the producer exited without writing it; see its log\" >&2; exit 1; }; done" PARENT_SCOPE)
endfunction()

# A producer needs frames only up to its last capture: the capture is written while that frame is
# rendered, so every later frame is GPU time (about 2.5 s each at 1920x1080 on Dozen) that changes no
# PNG. One frame past the last capture lets the capture flush and the app exit through its normal path.
# Args: <out var> <capture frames...>
function(vixen_exit_after_last_capture out_var)
    set(_last 0)
    foreach(_frame IN LISTS ARGN)
        if(_frame GREATER _last)
            set(_last ${_frame})
        endif()
    endforeach()
    math(EXPR _exit_after "${_last} + 1")
    set(${out_var} ${_exit_after} PARENT_SCOPE)
endfunction()

# Longest-first start order. CTest starts tests by descending COST, using recorded timings once a
# build tree has run before and this value on a fresh tree. Without it a fresh tree started the
# 140 s text producer last (measured), so the suite wall was the rest of the suite plus 140 s.
set(VIXEN_TEXT_SHADER_PRODUCER_COST 140)
set(VIXEN_HUD_PRODUCER_COST 31)
set(VIXEN_EDITOR_PRODUCER_COST 27)

# CTest fixtures produce the live editor and main-app captures before their file-assertion cases.
# The build-tree directories are the non-queue fallback; Linux command wrappers switch each GPU
# process to VIXEN_CAPTURE_ROOT (else UT_QUEUE_CAPTURE_ROOT) at run time so documents, logs, and captures stay together.
# The shared application test environment supplies Dozen and its loader paths.
if(BUILD_TESTS AND TARGET VIXEN)
    # The producer drives the editor through its AppFlow channel (tools/editor_capture_producer.py);
    # the edit timeline lives there, not in an environment script (R468.4).
    find_package(Python3 COMPONENTS Interpreter REQUIRED)
    set(VIXEN_EDITOR_CAPTURE_ROOT "${VIXEN_CAPTURE_DEFAULT_ROOT}")
    set(VIXEN_EDITOR_CAPTURE_DIR "${VIXEN_EDITOR_CAPTURE_ROOT}/editor")
    file(MAKE_DIRECTORY "${VIXEN_EDITOR_CAPTURE_DIR}")
    # SaveDocument writes beside its input. Give the capture producer its own copy, so its
    # save/reopen script leaves nothing beside the document that other targets open.
    set(VIXEN_EDITOR_TEST_DOCUMENT "${VIXEN_EDITOR_CAPTURE_DIR}/sample_tri_layer.vxd")
    vixen_recipe_document(VIXEN_EDITOR_SAMPLE_DOCUMENT sample_tri_layer)
    set(VIXEN_EDITOR_TARGET_FILE
        "${VIXEN_BINARIES_DIR}/vixen_editor${CMAKE_EXECUTABLE_SUFFIX}")
    set(_editor_capture_cmake_script "${CMAKE_CURRENT_BINARY_DIR}/run_editor_capture.cmake")
    configure_file("${CMAKE_CURRENT_SOURCE_DIR}/run_editor_capture.cmake.in"
        "${_editor_capture_cmake_script}" @ONLY)

    vixen_fresh_capture_shell(VIXEN_EDITOR_FRESH editor_capture_ 5 25 45 75 105)
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
        add_test(NAME vixen_editor_capture_producer
            COMMAND bash -c
                "set -eu
                capture_root=\"\${VIXEN_CAPTURE_ROOT:-\${UT_QUEUE_CAPTURE_ROOT:-${VIXEN_EDITOR_CAPTURE_ROOT}}}\"
                capture_dir=\"\${capture_root}/editor\"
                document=\"\${capture_dir}/sample_tri_layer.vxd\"
                mkdir -p \"\${capture_dir}\"
                rm -f \"\${capture_dir}\"/editor_capture_*.png  # stale PNGs must not satisfy the consumers (T-2982)
                cp -- \"${VIXEN_RECIPE_DOCUMENT_DIR}/sample_tri_layer.vxd\" \"\${document}\"
                rm -f \"\${capture_dir}\"/*.png
                export VIXEN_EDITOR_CAPTURE_DIR=\"\${capture_dir}\"
                ${VIXEN_EDITOR_FRESH_CLEAN}
                \"${Python3_EXECUTABLE}\" \"${VIXEN_ROOT}/tools/editor_capture_producer.py\" --editor \"$<TARGET_FILE:vixen_editor>\" --document \"\${document}\" --capture-dir \"\${capture_dir}\"
                compgen -G \"\${capture_dir}/*.png\" > /dev/null || { echo \"vixen_editor wrote no PNG under \${capture_dir} in this run; see \${capture_dir}/run_editor_script.log\" >&2; exit 1; }
                ${VIXEN_EDITOR_FRESH_CHECK}")
    else()
        add_test(NAME vixen_editor_capture_producer
            COMMAND "${CMAKE_COMMAND}" -P "${_editor_capture_cmake_script}")
    endif()
    vixen_gpu_fixture_timeout(_editor_timeout 360)
    set_tests_properties(vixen_editor_capture_producer PROPERTIES
        FIXTURES_SETUP VixenEditorCapture
        COST ${VIXEN_EDITOR_PRODUCER_COST}
        WORKING_DIRECTORY "$<TARGET_FILE_DIR:vixen_editor>"
        TIMEOUT ${_editor_timeout})
    vixen_set_suite_properties(RenderGraph GPU TESTS vixen_editor_capture_producer
        TEST_ENVIRONMENT
            # R426 makes bi-modal cel the body-shading default; keep the legacy test override off.
            "VIXEN_TEST_CELSHADE_LAMBERT_GGX=0"
            "VIXEN_EDITOR_CAPTURE_DIR=${VIXEN_EDITOR_CAPTURE_DIR}"
            "VIXEN_EDITOR_OFFSCREEN_CAPTURE=1"
            "VIXEN_EDITOR_TEST_CAMERA=top-down"
            # Undo/redo must restore the frame byte for byte, so eye adaptation is made instant
            # here (the maximum 0.5 s step x 100/s leaves e^-50 of the gap): exposure is then a
            # function of the frame, not of its history.
            "VIXEN_HDR_EXPOSURE_DT=0.5"
            "VIXEN_HDR_EXPOSURE_SPEED_UP=100"
            "VIXEN_HDR_EXPOSURE_SPEED_DOWN=100")

    if(VIXEN_FAIL_SCENARIOS)
        set(VIXEN_DEVICE_LOSS_LOG "${VIXEN_CAPTURE_DEFAULT_ROOT}/device_loss_recovery.log")
        if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
            add_test(NAME vixen_device_loss_recovery
                COMMAND bash -c
                    "mkdir -p \"$(dirname \"${VIXEN_DEVICE_LOSS_LOG}\")\" && \"$<TARGET_FILE:VIXEN>\" > \"${VIXEN_DEVICE_LOSS_LOG}\" 2>&1 && grep -q 'RECOVERY COMPLETE' \"${VIXEN_DEVICE_LOSS_LOG}\"")
        else()
            add_test(NAME vixen_device_loss_recovery
                COMMAND "${CMAKE_COMMAND}" "-DAPP_EXE=$<TARGET_FILE:VIXEN>" "-DLOG=${VIXEN_DEVICE_LOSS_LOG}"
                    "-DWORKDIR=$<TARGET_FILE_DIR:VIXEN>" -P "${CMAKE_CURRENT_SOURCE_DIR}/run_device_loss_recovery.cmake")
        endif()
        vixen_gpu_fixture_timeout(_device_loss_timeout 180)
        set_tests_properties(vixen_device_loss_recovery PROPERTIES
            WORKING_DIRECTORY "$<TARGET_FILE_DIR:VIXEN>"
            TIMEOUT ${_device_loss_timeout})
        vixen_set_suite_properties(RenderGraph GPU TESTS vixen_device_loss_recovery
            TEST_ENVIRONMENT
                "VIXEN_SIMULATE_DEVICE_LOSS=40"
                "VIXEN_HUD_OFFSCREEN_CAPTURE=1"
                "VIXEN_TEST_CELSHADE_LAMBERT_GGX=1"
                "VIXEN_EXIT_AFTER_FRAMES=85")
    endif()
endif()

# Keep the HUD fixture available to the native Windows capture lane as well as Dozen. Look-dev
# scene captures intentionally suppress the HUD, so text parity has its own independently queued
# producer and label on every platform.
if(BUILD_TESTS AND TARGET VIXEN)
    set(VIXEN_HUD_CAPTURE_DIR "${VIXEN_CAPTURE_DEFAULT_ROOT}/hud")
    file(MAKE_DIRECTORY "${VIXEN_HUD_CAPTURE_DIR}")
    set(VIXEN_HUD_CAPTURE_FRAMES 5 45 75)
    string(JOIN "," VIXEN_HUD_CAPTURE_FRAMES_ENV ${VIXEN_HUD_CAPTURE_FRAMES})
    vixen_exit_after_last_capture(VIXEN_HUD_EXIT_AFTER_FRAMES ${VIXEN_HUD_CAPTURE_FRAMES})
    vixen_fresh_capture_shell(VIXEN_HUD_FRESH hud_capture_ ${VIXEN_HUD_CAPTURE_FRAMES})
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
        add_test(NAME vixen_hud_capture_producer
            COMMAND bash -c
                "set -eu
                capture_root=\"\${VIXEN_CAPTURE_ROOT:-\${UT_QUEUE_CAPTURE_ROOT:-${VIXEN_CAPTURE_DEFAULT_ROOT}}}\"
                capture_dir=\"\${capture_root}/hud\"
                mkdir -p \"\${capture_dir}\"
                rm -f \"\${capture_dir}\"/hud_capture_*.png  # stale PNGs must not satisfy the consumers (T-2982)
                export VIXEN_HUD_CAPTURE_DIR=\"\${capture_dir}\"
                ${VIXEN_HUD_FRESH_CLEAN}
                \"$<TARGET_FILE:VIXEN>\"
                compgen -G \"\${capture_dir}/hud_capture_*.png\" > /dev/null || { echo \"VIXEN wrote no hud_capture_*.png under \${capture_dir} in this run\" >&2; exit 1; }
                ${VIXEN_HUD_FRESH_CHECK}")
    else()
        add_test(NAME vixen_hud_capture_producer COMMAND $<TARGET_FILE:VIXEN>)
    endif()
    vixen_gpu_fixture_timeout(_hud_timeout 180)
    set_tests_properties(vixen_hud_capture_producer PROPERTIES
        FIXTURES_SETUP VixenHudCapture
        COST ${VIXEN_HUD_PRODUCER_COST}
        WORKING_DIRECTORY "$<TARGET_FILE_DIR:VIXEN>"
        TIMEOUT ${_hud_timeout})
    vixen_set_suite_properties(RenderGraph GPU TESTS vixen_hud_capture_producer
        TEST_ENVIRONMENT
            "VIXEN_HUD_SCRIPT=A@30,B@60"
            "VIXEN_HUD_CAPTURE_FRAMES=${VIXEN_HUD_CAPTURE_FRAMES_ENV}"
            "VIXEN_HUD_CAPTURE_DIR=${VIXEN_HUD_CAPTURE_DIR}"
            "VIXEN_HUD_OFFSCREEN_CAPTURE=1"
            "VIXEN_EXIT_AFTER_FRAMES=${VIXEN_HUD_EXIT_AFTER_FRAMES}")
    set_property(TEST vixen_hud_capture_producer APPEND PROPERTY LABELS VIXEN_HUD_CAPTURE)

    # Separate opt-in producer for the generated MSDF text shader. Its own directory and label keep
    # the baseline HUD producer byte-stable while native and Dozen runs capture animation at frames
    # 5 and 45.
    set(VIXEN_TEXT_SHADER_CAPTURE_DIR "${VIXEN_CAPTURE_DEFAULT_ROOT}/textshader")
    file(MAKE_DIRECTORY "${VIXEN_TEXT_SHADER_CAPTURE_DIR}")
    set(VIXEN_TEXT_CAPTURE_FRAMES 5 45)
    string(JOIN "," VIXEN_TEXT_CAPTURE_FRAMES_ENV ${VIXEN_TEXT_CAPTURE_FRAMES})
    vixen_exit_after_last_capture(VIXEN_TEXT_EXIT_AFTER_FRAMES ${VIXEN_TEXT_CAPTURE_FRAMES})
    vixen_fresh_capture_shell(VIXEN_TEXT_FRESH hud_capture_ ${VIXEN_TEXT_CAPTURE_FRAMES})
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
        add_test(NAME vixen_text_shader_capture_producer
            COMMAND bash -c
                "set -eu
                capture_root=\"\${VIXEN_CAPTURE_ROOT:-\${UT_QUEUE_CAPTURE_ROOT:-${VIXEN_CAPTURE_DEFAULT_ROOT}}}\"
                capture_dir=\"\${capture_root}/textshader\"
                mkdir -p \"\${capture_dir}\"
                rm -f \"\${capture_dir}\"/hud_capture_*.png  # stale PNGs must not satisfy the consumers (T-2982)
                export VIXEN_HUD_CAPTURE_DIR=\"\${capture_dir}\"
                ${VIXEN_TEXT_FRESH_CLEAN}
                \"$<TARGET_FILE:VIXEN>\"
                compgen -G \"\${capture_dir}/hud_capture_*.png\" > /dev/null || { echo \"VIXEN wrote no hud_capture_*.png under \${capture_dir} in this run\" >&2; exit 1; }
                ${VIXEN_TEXT_FRESH_CHECK}")
    else()
        add_test(NAME vixen_text_shader_capture_producer COMMAND $<TARGET_FILE:VIXEN>)
    endif()
    vixen_gpu_fixture_timeout(_text_timeout 300)
    set_tests_properties(vixen_text_shader_capture_producer PROPERTIES
        FIXTURES_SETUP VixenTextShaderCapture
        COST ${VIXEN_TEXT_SHADER_PRODUCER_COST}
        WORKING_DIRECTORY "$<TARGET_FILE_DIR:VIXEN>"
        # The translated D3D12 path submits ~700 primary-dispatch chunks per 1920x1080
        # frame; the 55-frame text animation therefore needs a little more than 180s on
        # the headless WSL GPU while retaining the production capture resolution/schedule.
        TIMEOUT ${_text_timeout})
    vixen_set_suite_properties(RenderGraph GPU TESTS vixen_text_shader_capture_producer
        TEST_ENVIRONMENT
            "VIXEN_TEXT_SHADER_CAPTURE=1"
            "VIXEN_HUD_CAPTURE_FRAMES=${VIXEN_TEXT_CAPTURE_FRAMES_ENV}"
            "VIXEN_HUD_CAPTURE_DIR=${VIXEN_TEXT_SHADER_CAPTURE_DIR}"
            "VIXEN_HUD_OFFSCREEN_CAPTURE=1"
            "VIXEN_WINDOW_WIDTH=1920"
            "VIXEN_WINDOW_HEIGHT=1080"
            "VIXEN_TEST_CELSHADE_LAMBERT_GGX=1"
            "VIXEN_EXIT_AFTER_FRAMES=${VIXEN_TEXT_EXIT_AFTER_FRAMES}")
    set_property(TEST vixen_text_shader_capture_producer APPEND PROPERTY LABELS VIXEN_TEXT_SHADER_CAPTURE)
endif()

# The native windowed witness is WSLg-specific. Keep its display contract in
# CTest so callers can run the test with DISPLAY unset, while ordinary capture
# fixtures above remain offscreen and display-independent.
if(BUILD_TESTS AND CMAKE_SYSTEM_NAME STREQUAL "Linux" AND TARGET VIXEN AND TARGET vixen_editor
        AND EXISTS "/proc/sys/kernel/osrelease")
    file(READ "/proc/sys/kernel/osrelease" _vixen_kernel_release)
    if(_vixen_kernel_release MATCHES "[Mm]icrosoft" AND EXISTS "/tmp/.X11-unix/X0")
        set(VIXEN_NATIVE_CAPTURE_DIR "${VIXEN_CAPTURE_DEFAULT_ROOT}/native")
        # The helper lives in the repository-root tools/, outside VIXEN/. A VIXEN-only source archive
        # (e.g. a baseline snapshot) lacks it; say so at configure time instead of failing at launch (T-2904).
        set(VIXEN_WINDOWED_CAPTURE_HELPER "${VIXEN_ROOT}/../tools/run-vixen-windowed-captures.sh")
        if(NOT EXISTS "${VIXEN_WINDOWED_CAPTURE_HELPER}")
            message(WARNING "vixen_wsl_capture_witness will fail: ${VIXEN_WINDOWED_CAPTURE_HELPER} is missing. "
                "This tree does not contain the repository-root tools/ directory (a VIXEN-only archive?). "
                "Archive the repository root, or restore tools/ from the same commit, before running the witness.")
        endif()
        # The runner's own rules, with stand-in programs: no window and no GPU.
        add_test(NAME vixen_windowed_captures_tests
            COMMAND "${VIXEN_DOTNET}" test "${VIXEN_ROOT}/../tools/windowed-captures.tests/WindowedCaptures.Tests.csproj"
                -c Release --nologo)
        set_tests_properties(vixen_windowed_captures_tests PROPERTIES
            TIMEOUT 600
            LABELS "WSL"
            ENVIRONMENT "VIXEN_DOTNET=${VIXEN_DOTNET}")
        add_test(NAME vixen_wsl_capture_witness
            COMMAND bash "${VIXEN_WINDOWED_CAPTURE_HELPER}"
                "$<TARGET_FILE_DIR:VIXEN>" "$<TARGET_FILE_NAME:VIXEN>"
                "$<TARGET_FILE_DIR:vixen_editor>" "$<TARGET_FILE_NAME:vixen_editor>"
                "${VIXEN_NATIVE_CAPTURE_DIR}")
        set_tests_properties(vixen_wsl_capture_witness PROPERTIES
            WORKING_DIRECTORY "$<TARGET_FILE_DIR:VIXEN>"
            TIMEOUT 600
            LABELS "VIXENCapture;WSL"
            ENVIRONMENT "DISPLAY=:0;VIXEN_DOTNET=${VIXEN_DOTNET};${VIXEN_CTEST_GPU_ENVIRONMENT}")
        vixen_lock_gpu_tests(TESTS vixen_wsl_capture_witness)
        # Both build tools/windowed-captures in place.
        set_property(TEST vixen_windowed_captures_tests vixen_wsl_capture_witness
            APPEND PROPERTY RESOURCE_LOCK vixen_windowed_captures_build)

        # The instancing demo renders straight to a window swapchain (no offscreen path), so its
        # producer shares this block's WSLg requirement. Capture root follows the same
        # UT_QUEUE_CAPTURE_ROOT contract as the HUD and editor producers.
        add_test(NAME vixen_instancing_demo_capture_producer
            COMMAND bash -c
                "set -eu
                capture_root=\"\${VIXEN_CAPTURE_ROOT:-\${UT_QUEUE_CAPTURE_ROOT:-${VIXEN_CAPTURE_DEFAULT_ROOT}}}\"
                capture_dir=\"\${capture_root}/instancing\"
                mkdir -p \"\${capture_dir}\"
                rm -f \"\${capture_dir}\"/hud_capture_*.png
                export VIXEN_HUD_CAPTURE_DIR=\"\${capture_dir}\"
                \"$<TARGET_FILE:VIXEN>\" > \"\${capture_dir}/instancing_demo.log\" 2>&1
                for frame in 5 45 75; do test -s \"\${capture_dir}/hud_capture_\${frame}.png\"; done")
        vixen_gpu_fixture_timeout(_instancing_timeout 180)
        set_tests_properties(vixen_instancing_demo_capture_producer PROPERTIES
            WORKING_DIRECTORY "$<TARGET_FILE_DIR:VIXEN>"
            TIMEOUT ${_instancing_timeout})
        vixen_set_suite_properties(RenderGraph GPU TESTS vixen_instancing_demo_capture_producer
            TEST_ENVIRONMENT
                "DISPLAY=:0"
                "VIXEN_INSTANCING_DEMO=1"
                "VIXEN_HUD_CAPTURE_FRAMES=5,45,75"
                "VIXEN_EXIT_AFTER_FRAMES=85")
        set_property(TEST vixen_instancing_demo_capture_producer APPEND PROPERTY LABELS VIXEN_INSTANCING_CAPTURE)
    endif()
endif()

if(BUILD_TESTS AND CMAKE_SYSTEM_NAME STREQUAL "Linux")
    # The latency tool against a stand-in editor: no window and no GPU.
    add_test(NAME vixen_editor_latency_tool_tests
        COMMAND "${VIXEN_DOTNET}" test "${VIXEN_ROOT}/../tools/editor-latency.tests/EditorLatency.Tests.csproj"
            -c Release --nologo)
    set_tests_properties(vixen_editor_latency_tool_tests PROPERTIES
        TIMEOUT 3600   # only a guard against a hang: 8 minutes were measured on a fully loaded machine
        ENVIRONMENT "VIXEN_DOTNET=${VIXEN_DOTNET}")
endif()

if(BUILD_TESTS AND CMAKE_SYSTEM_NAME STREQUAL "Linux" AND TARGET VIXEN AND TARGET vixen_editor)
    add_test(NAME vixen_editor_appflow_channel_gate
        COMMAND bash -c
            "set -eu
            capture_root=\"\${VIXEN_CAPTURE_ROOT:-\${UT_QUEUE_CAPTURE_ROOT:-${VIXEN_EDITOR_CAPTURE_ROOT}}}\"
            capture_dir=\"\${capture_root}/editor-appflow-channel\"
            document=\"\${capture_dir}/sample_tri_layer.vxd\"
            transcript=\"\${capture_dir}/appflow-channel-transcript.json\"
            mkdir -p \"\${capture_dir}\"
            cp -- \"${VIXEN_RECIPE_DOCUMENT_DIR}/sample_tri_layer.vxd\" \"\${document}\"
            export VIXEN_EDITOR_CAPTURE_DIR=\"\${capture_dir}\"
            exec \"${Python3_EXECUTABLE}\" \"${VIXEN_ROOT}/tools/appflow_channel_gate.py\" --editor \"$<TARGET_FILE:vixen_editor>\" --server \"${VIXEN_ROOT}/tools/appflow_mcp_server.py\" --document \"\${document}\" --transcript \"\${transcript}\"")
    set_tests_properties(vixen_editor_appflow_channel_gate PROPERTIES
        WORKING_DIRECTORY "$<TARGET_FILE_DIR:vixen_editor>"
        TIMEOUT 300)
    vixen_set_suite_properties(RenderGraph GPU TESTS vixen_editor_appflow_channel_gate
        TEST_ENVIRONMENT
            "VIXEN_TEST_CELSHADE_LAMBERT_GGX=0"
            "VIXEN_EDITOR_OFFSCREEN_CAPTURE=1")
    vixen_lock_gpu_tests(TESTS vixen_editor_appflow_channel_gate)
endif()

# Multi-process cache correctness gate. The test owns its process fan-out so CTest admits it as
# one GPU job; each child gets unique capture/document paths while all children share VIXEN_CACHE_DIR.
# It is registered under the `nightly` label only (R565 C5): it tests cache collisions, not a lane's
# change, and its cold pipeline compiles held 45-60% of every lane's GPU-queue time. The split runner
# excludes `nightly` by default; `ctest -L nightly` or `run-tests-split.sh --nightly` runs it.
if(BUILD_TESTS AND CMAKE_SYSTEM_NAME STREQUAL "Linux" AND TARGET VIXEN AND TARGET vixen_editor)
    find_package(Python3 COMPONENTS Interpreter REQUIRED)
    add_test(NAME vixen_multiinstance_cache_gate
        COMMAND ${Python3_EXECUTABLE} "${VIXEN_ROOT}/tools/multiinstance_cache_gate.py"
            --mode gate
            --app "$<TARGET_FILE:VIXEN>"
            --editor "$<TARGET_FILE:vixen_editor>"
            --document "${VIXEN_RECIPE_DOCUMENT_DIR}/sample_tri_layer.vxd"
            --work-dir "${VIXEN_CAPTURE_DEFAULT_ROOT}/multiinstance")
    set_tests_properties(vixen_multiinstance_cache_gate PROPERTIES TIMEOUT 1200)
    vixen_set_suite_properties(nightly GPU TESTS vixen_multiinstance_cache_gate)
endif()
vixen_schedule_runtime_dlls_for_current_directory()
