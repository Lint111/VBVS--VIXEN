if(NOT BUILD_TESTS)
    return()
endif()

if(TARGET VixenApp AND TARGET GTest::gtest_main)
    # Registers one direct look-dev capture executable test whose capture paths follow
    # VIXEN_CAPTURE_ROOT at run time (T-6564); ENVIRONMENT still bakes the build-tree default.
    # R859 pins capture witnesses to the authored off profile so profile selection is part of
    # the record while the effective settings remain equal to the compiled defaults.
    # Cache directories (VIXEN_CACHE_DIR, VIXEN_SHARED_CACHE_DIR) are not captures and stay in the
    # build tree: a queued native job's capture root is a \\wsl.localhost path, where every SPIR-V
    # and ~300 MB pipeline-cache read/write crossed the 9P share (14 shader builds took 3.5 min
    # instead of under a second) and the atomic rename failed, so those caches never warmed
    # (opus-gputest1).
    function(_vixen_lookdev_add_exe_test name)
        set(_has_render_settings OFF)
        foreach(_arg IN LISTS ARGN)
            if(_arg STREQUAL "--render-settings" OR _arg MATCHES "^--render-settings=")
                set(_has_render_settings ON)
            endif()
        endforeach()
        set(_default_render_settings_args)
        if(NOT _has_render_settings)
            list(APPEND _default_render_settings_args
                "--render-settings=${CMAKE_CURRENT_LIST_DIR}/render-settings/off.json")
        endif()
        vixen_capture_command(_command
            REBASE VIXEN_LOOKDEV_CAPTURE_DIR VIXEN_PERF_CSV
            COMMAND "$<TARGET_FILE:vixen_lookdev_capture>" ${ARGN} ${_default_render_settings_args})
        add_test(NAME "${name}" COMMAND ${_command})
    endfunction()

    add_executable(vixen_lookdev_capture
        ${CMAKE_CURRENT_LIST_DIR}/test_lookdev_capture.cpp)
    vixen_whole_archive_link_vixen_app(vixen_lookdev_capture PRIVATE)
    target_link_libraries(vixen_lookdev_capture PRIVATE GTest::gtest_main Text stb VoxelDocument)
    target_compile_definitions(vixen_lookdev_capture PRIVATE
        TEXT_LATO_FONT_PATH="${VIXEN_ROOT}/libraries/RenderGraph/assets/ui/LatoLatin-Regular.ttf"
        TEXT_NOTO_ARABIC_FONT_PATH="${VIXEN_ROOT}/libraries/Text/tests/data/NotoSansArabic-VF.ttf"
        TEXT_GLYPH_BAKE_MANIFEST="${VIXEN_GLYPH_BAKE_MANIFEST}"
        RECIPE_TOOL_PATH="${VIXEN_RECIPE_TOOL}")
    add_dependencies(vixen_lookdev_capture vixen_glyph_bake vixen_recipe_tool)
    set_target_properties(vixen_lookdev_capture PROPERTIES FOLDER "Tests/Application")
    set(_lookdev_test_environment
        ${VIXEN_CTEST_GPU_ENVIRONMENT}
        "VIXEN_HDR_EXPOSURE=1"
        "VIXEN_HUD_SUPPRESS=1")
    set(_lookdev_test_environment_modification
        "VIXEN_TEST_CELSHADE_LAMBERT_GGX=unset:;VIXEN_DDGI_CORNELL_BAKED_DEMO=unset:;VIXEN_DDGI_CORNELL_VIRTUAL_DEMO=unset:;VIXEN_DDGI_CORNELL_HYBRID_DEMO=unset:;VIXEN_DDGI_CORNELL_MIXED_DEMO=unset:")
    # One state per test is the default registration: a state is two fresh processes (about 10 minutes
    # on Dozen), so the four-state run exceeds any single timeout there. Each state keeps the 1200 s
    # bound on its own, and a stalled state costs the queue one state, not four.
    set(_lookdev_states midday late-afternoon overcast night-service)
    set(_lookdev_state_tests)
    foreach(_state IN LISTS _lookdev_states)
        set(_test Application.LookdevCapture.State.${_state})
        add_test(NAME ${_test}
            COMMAND ${CMAKE_COMMAND}
                "-DLOOKDEV_CAPTURE_EXE=$<TARGET_FILE:vixen_lookdev_capture>"
                "-DVIXEN_CAPTURE_DEFAULT_ROOT=${VIXEN_CAPTURE_DEFAULT_ROOT}"
                "-DLOOKDEV_CAPTURE_DIR=${VIXEN_CAPTURE_DEFAULT_ROOT}/lookdev"
                "-DLOOKDEV_CAPTURE_SETTINGS=${CMAKE_CURRENT_LIST_DIR}/render-settings/off.json"
                "-DLOOKDEV_CAPTURE_STATES=${_state}"
                "-DVIXEN_NATIVE_BENCHMARK=${UNDERSET_NATIVE_BENCHMARK}"
                -DLOOKDEV_CAPTURE_BUDGET_S=900
                -P "${CMAKE_CURRENT_LIST_DIR}/run_lookdev_capture.cmake")
        set_tests_properties(${_test}
            PROPERTIES
                LABELS "Application"
                TIMEOUT 1200
                ENVIRONMENT "${_lookdev_test_environment}"
                ENVIRONMENT_MODIFICATION "${_lookdev_test_environment_modification}")
        # The four-state aggregate below writes the same <root>/lookdev/<state> directories: under a
        # concurrent suite (R884) the two must not run at the same time.
        set_property(TEST ${_test} APPEND PROPERTY RESOURCE_LOCK "lookdev-capture-dir-${_state}")
        list(APPEND _lookdev_state_tests ${_test})
    endforeach()
    vixen_lock_gpu_tests(TESTS ${_lookdev_state_tests})

    # R676.2: the look-review set is the presentation frame (jittered samples resolved by the
    # anti-aliasing module, `taa` by default), not the canonical one-sample frame above. Same
    # states, angles and first/repeat byte-identity witness; its own output directory.
    set(_lookdev_presentation_tests)
    foreach(_state IN LISTS _lookdev_states)
        set(_test Application.LookdevCapture.Presentation.${_state})
        add_test(NAME ${_test}
            COMMAND ${CMAKE_COMMAND}
                "-DLOOKDEV_CAPTURE_EXE=$<TARGET_FILE:vixen_lookdev_capture>"
                "-DVIXEN_CAPTURE_DEFAULT_ROOT=${VIXEN_CAPTURE_DEFAULT_ROOT}"
                "-DLOOKDEV_CAPTURE_DIR=${VIXEN_CAPTURE_DEFAULT_ROOT}/lookdev-presentation"
                "-DLOOKDEV_CAPTURE_STATES=${_state}"
                "-DVIXEN_NATIVE_BENCHMARK=${UNDERSET_NATIVE_BENCHMARK}"
                -DLOOKDEV_CAPTURE_BUDGET_S=900
                -P "${CMAKE_CURRENT_LIST_DIR}/run_lookdev_capture.cmake")
        set_tests_properties(${_test}
            PROPERTIES
                LABELS "Application"
                TIMEOUT 1200
                ENVIRONMENT "${_lookdev_test_environment};VIXEN_LOOKDEV_CAPTURE_SAMPLING=presentation"
                ENVIRONMENT_MODIFICATION "${_lookdev_test_environment_modification}")
        list(APPEND _lookdev_presentation_tests ${_test})
    endforeach()
    vixen_lock_gpu_tests(TESTS ${_lookdev_presentation_tests})

    # T-2621: single-pass artifact mode. One fresh process per state (no repeat render, no pixel
    # comparison), about half the wall time of the State.* tests, for before/after sheets and timing
    # distributions. Label `native` keeps these out of the default suites, so the repeat-pixel witness
    # above still gates; select with `ctest -L native -R LookdevCapture.SinglePass`.
    set(_lookdev_single_pass_tests)
    foreach(_state IN LISTS _lookdev_states)
        set(_test Application.LookdevCapture.SinglePass.${_state})
        add_test(NAME ${_test}
            COMMAND ${CMAKE_COMMAND}
                "-DLOOKDEV_CAPTURE_EXE=$<TARGET_FILE:vixen_lookdev_capture>"
                "-DLOOKDEV_CAPTURE_DIR=${CMAKE_BINARY_DIR}/runtime-captures/lookdev-single-pass"
                "-DLOOKDEV_CAPTURE_STATES=${_state}"
                "-DVIXEN_NATIVE_BENCHMARK=${UNDERSET_NATIVE_BENCHMARK}"
                -DLOOKDEV_CAPTURE_REPEAT=OFF
                -DLOOKDEV_CAPTURE_BUDGET_S=900
                -P "${CMAKE_CURRENT_LIST_DIR}/run_lookdev_capture.cmake")
        set_tests_properties(${_test}
            PROPERTIES
                LABELS "native"
                TIMEOUT 1200
                ENVIRONMENT "${_lookdev_test_environment}"
                ENVIRONMENT_MODIFICATION "${_lookdev_test_environment_modification}")
        list(APPEND _lookdev_single_pass_tests ${_test})
    endforeach()
    vixen_lock_gpu_tests(TESTS ${_lookdev_single_pass_tests})

    # The four-state aggregate keeps its name for the capture tooling that selects it. It carries only
    # the `native` label, which the split runner excludes by default (`ctest -L native` selects it).
    list(LENGTH _lookdev_states _lookdev_state_count)
    math(EXPR _lookdev_aggregate_timeout "${_lookdev_state_count} * 1200")
    add_test(NAME Application.LookdevCapture.RendersFourStatesAtFourAnglesDeterministically
        COMMAND ${CMAKE_COMMAND}
            "-DLOOKDEV_CAPTURE_EXE=$<TARGET_FILE:vixen_lookdev_capture>"
            "-DVIXEN_CAPTURE_DEFAULT_ROOT=${VIXEN_CAPTURE_DEFAULT_ROOT}"
                "-DLOOKDEV_CAPTURE_DIR=${VIXEN_CAPTURE_DEFAULT_ROOT}/lookdev"
            "-DLOOKDEV_CAPTURE_SETTINGS=${CMAKE_CURRENT_LIST_DIR}/render-settings/off.json"
            "-DVIXEN_NATIVE_BENCHMARK=${UNDERSET_NATIVE_BENCHMARK}"
            -DLOOKDEV_CAPTURE_BUDGET_S=900
            -P "${CMAKE_CURRENT_LIST_DIR}/run_lookdev_capture.cmake")
    set_tests_properties(Application.LookdevCapture.RendersFourStatesAtFourAnglesDeterministically
        PROPERTIES
            LABELS "native"
            TIMEOUT ${_lookdev_aggregate_timeout}
            ENVIRONMENT "${_lookdev_test_environment}"
            ENVIRONMENT_MODIFICATION "${_lookdev_test_environment_modification}")
    set(_lookdev_aggregate_locks)
    foreach(_state IN LISTS _lookdev_states)
        list(APPEND _lookdev_aggregate_locks "lookdev-capture-dir-${_state}")
    endforeach()
    set_property(TEST Application.LookdevCapture.RendersFourStatesAtFourAnglesDeterministically
        APPEND PROPERTY RESOURCE_LOCK ${_lookdev_aggregate_locks})
    vixen_lock_gpu_tests(TESTS Application.LookdevCapture.RendersFourStatesAtFourAnglesDeterministically)
    message(STATUS "[Application Tests] Added: vixen_lookdev_capture (${_lookdev_state_count} per-state tests of 4 angles, repeat-pixel witness; aggregate under label native)")

    # T-4918: the frame measurement behind the stored-SDF "visible geometry" assertion, on synthetic pixels:
    # no device, no GPU lock.
    add_test(NAME Application.LookdevCapture.GeometryEdgeMeasure
        COMMAND "$<TARGET_FILE:vixen_lookdev_capture>" "--gtest_filter=LookdevCaptureGeometryEdges.*")
    set_tests_properties(Application.LookdevCapture.GeometryEdgeMeasure PROPERTIES LABELS "Application" TIMEOUT 120)

    # Exercise file-free startup. The other capture fixtures explicitly select off.
    vixen_capture_command(_walk_command REBASE VIXEN_LOOKDEV_CAPTURE_DIR
        COMMAND "$<TARGET_FILE:vixen_lookdev_capture>" "--gtest_filter=LookdevCapture.DefaultSessionLaunchesWalks")
    add_test(NAME Application.LookdevCapture.DefaultSessionLaunchesWalks COMMAND ${_walk_command})
    set_tests_properties(Application.LookdevCapture.DefaultSessionLaunchesWalks PROPERTIES
        LABELS "Application"
        ENVIRONMENT "${_lookdev_test_environment};VIXEN_LOOKDEV_READBACK=1;VIXEN_LOOKDEV_CAPTURE_STATE=midday;VIXEN_LOOKDEV_CAPTURE_ANGLE=0;VIXEN_WINDOW_WIDTH=640;VIXEN_WINDOW_HEIGHT=360;VIXEN_LOOKDEV_CAPTURE_DIR=${VIXEN_CAPTURE_DEFAULT_ROOT}/default-walks"
        ENVIRONMENT_MODIFICATION "${_lookdev_test_environment_modification}")
    vixen_lock_gpu_tests(TESTS Application.LookdevCapture.DefaultSessionLaunchesWalks)

    vixen_capture_command(_growth_command REBASE VIXEN_LOOKDEV_CAPTURE_DIR
        COMMAND "$<TARGET_FILE:vixen_lookdev_capture>" "--gtest_filter=LookdevCapture.LightCacheFollowsGrowthAfterGraphConstruction")
    add_test(NAME Application.LookdevCapture.LightCacheGrowth COMMAND ${_growth_command})
    set_tests_properties(Application.LookdevCapture.LightCacheGrowth PROPERTIES
        LABELS "Application"
        ENVIRONMENT "${_lookdev_test_environment};VIXEN_LOOKDEV_READBACK=1;VIXEN_LOOKDEV_CAPTURE_STATE=midday;VIXEN_LOOKDEV_CAPTURE_ANGLE=0;VIXEN_WINDOW_WIDTH=320;VIXEN_WINDOW_HEIGHT=180;VIXEN_LOOKDEV_CAPTURE_DIR=${VIXEN_CAPTURE_DEFAULT_ROOT}/cache-growth"
        ENVIRONMENT_MODIFICATION "${_lookdev_test_environment_modification}")
    vixen_lock_gpu_tests(TESTS Application.LookdevCapture.LightCacheGrowth)

    vixen_capture_command(_edit_shell_command REBASE VIXEN_LOOKDEV_CAPTURE_DIR
        COMMAND "$<TARGET_FILE:vixen_lookdev_capture>" "--gtest_filter=LookdevCapture.EditedAndAddedRecipesPublishCurrentShells")
    add_test(NAME Application.LookdevCapture.EditedAndAddedRecipesPublishCurrentShells COMMAND ${_edit_shell_command})
    set_tests_properties(Application.LookdevCapture.EditedAndAddedRecipesPublishCurrentShells PROPERTIES
        LABELS "Application"
        ENVIRONMENT "${_lookdev_test_environment};VIXEN_LOOKDEV_READBACK=1;VIXEN_LOOKDEV_CAPTURE_STATE=midday;VIXEN_LOOKDEV_CAPTURE_ANGLE=0;VIXEN_WINDOW_WIDTH=320;VIXEN_WINDOW_HEIGHT=180;VIXEN_LOOKDEV_CAPTURE_DIR=${VIXEN_CAPTURE_DEFAULT_ROOT}/edited-shells"
        ENVIRONMENT_MODIFICATION "${_lookdev_test_environment_modification}")
    vixen_lock_gpu_tests(TESTS Application.LookdevCapture.EditedAndAddedRecipesPublishCurrentShells)

    _vixen_lookdev_add_exe_test(Application.LookdevCapture.SecondarySurfaces
        "--gtest_filter=LookdevCapture.SecondarySurfacesReturnDirectAndCachedLight"
        "--render-settings=${CMAKE_CURRENT_LIST_DIR}/render-settings/secondary-surfaces.json")
    set_tests_properties(Application.LookdevCapture.SecondarySurfaces PROPERTIES
        LABELS "Application"
        ENVIRONMENT "${_lookdev_test_environment};VIXEN_LOOKDEV_READBACK=1;VIXEN_LOOKDEV_CAPTURE_STATE=midday;VIXEN_LOOKDEV_CAPTURE_ANGLE=0;VIXEN_WINDOW_WIDTH=320;VIXEN_WINDOW_HEIGHT=180;VIXEN_LOOKDEV_CAPTURE_DIR=${VIXEN_CAPTURE_DEFAULT_ROOT}/secondary-surfaces"
        ENVIRONMENT_MODIFICATION "${_lookdev_test_environment_modification}")
    vixen_lock_gpu_tests(TESTS Application.LookdevCapture.SecondarySurfaces)

    _vixen_lookdev_add_exe_test(Application.LookdevCapture.CelShadowHue
        "--gtest_filter=LookdevCapture.TransportPreservesCelShadowHue"
        "--render-settings=${CMAKE_CURRENT_LIST_DIR}/render-settings/cel-shadow-hue.json")
    set_tests_properties(Application.LookdevCapture.CelShadowHue PROPERTIES
        LABELS "Application"
        ENVIRONMENT "${_lookdev_test_environment};VIXEN_HDR_EXPOSURE_FIXED=1;VIXEN_LOOKDEV_READBACK=1;VIXEN_LOOKDEV_CAPTURE_STATE=midday;VIXEN_LOOKDEV_CAPTURE_ANGLE=0;VIXEN_WINDOW_WIDTH=640;VIXEN_WINDOW_HEIGHT=360;VIXEN_LOOKDEV_CAPTURE_DIR=${VIXEN_CAPTURE_DEFAULT_ROOT}/cel-shadow-hue"
        ENVIRONMENT_MODIFICATION "${_lookdev_test_environment_modification}")
    vixen_lock_gpu_tests(TESTS Application.LookdevCapture.CelShadowHue)
    foreach(_depth_case IN ITEMS native reduced-odd fixed-exposure)
        set(_depth_scale 1.0)
        set(_depth_fixed_exposure 0)
        if(_depth_case STREQUAL "reduced-odd")
            set(_depth_scale 0.5)
        endif()
        if(_depth_case STREQUAL "fixed-exposure")
            set(_depth_fixed_exposure 1)
        endif()
        set(_depth_test "Application.ReconstructionInputs.Depth.${_depth_case}")
        set(_depth_dir "${VIXEN_CAPTURE_DEFAULT_ROOT}/reconstruction/${_depth_case}")
        _vixen_lookdev_add_exe_test("${_depth_test}"
            "--gtest_filter=LookdevCapture.RendersFourStatesAtFourAnglesDeterministically"
            "--render-scale=${_depth_scale}" "--upscaler=none")
        set_tests_properties("${_depth_test}" PROPERTIES LABELS "Application" TIMEOUT 900
            ENVIRONMENT "${_lookdev_test_environment};VIXEN_RECONSTRUCTION_DEPTH=1;VIXEN_LOOKDEV_DEPTH_READBACK=1;VIXEN_LOOKDEV_READBACK=1;VIXEN_LOOKDEV_CAPTURE_STATE=midday;VIXEN_LOOKDEV_CAPTURE_ANGLE=0;VIXEN_LOOKDEV_CAPTURE_FRAMES=4;VIXEN_WINDOW_WIDTH=501;VIXEN_WINDOW_HEIGHT=333;VIXEN_LOOKDEV_CAPTURE_DIR=${_depth_dir};VIXEN_PERF_CSV=${_depth_dir}/perf.csv;VIXEN_HDR_EXPOSURE_FIXED=${_depth_fixed_exposure}"
            ENVIRONMENT_MODIFICATION "VIXEN_TEST_CELSHADE_LAMBERT_GGX=unset:;VIXEN_DDGI_CORNELL_BAKED_DEMO=unset:;VIXEN_DDGI_CORNELL_VIRTUAL_DEMO=unset:;VIXEN_DDGI_CORNELL_HYBRID_DEMO=unset:;VIXEN_DDGI_CORNELL_MIXED_DEMO=unset:")
        vixen_lock_gpu_tests(TESTS "${_depth_test}")
    endforeach()

    set(_temporal_test "Application.ReconstructionInputs.TemporalLifecycle")
    set(_temporal_dir "${VIXEN_CAPTURE_DEFAULT_ROOT}/reconstruction/temporal-lifecycle")
    _vixen_lookdev_add_exe_test("${_temporal_test}"
        "--gtest_filter=LookdevCapture.RendersFourStatesAtFourAnglesDeterministically"
        "--render-scale=0.5" "--upscaler=none")
    set_tests_properties("${_temporal_test}" PROPERTIES LABELS "Application" TIMEOUT 900
        ENVIRONMENT "${_lookdev_test_environment};VIXEN_RECONSTRUCTION_DEPTH=1;VIXEN_LOOKDEV_DEPTH_READBACK=1;VIXEN_LOOKDEV_READBACK=1;VIXEN_LOOKDEV_MOTION_PROBE=1;VIXEN_LOOKDEV_HISTORY_PROBE=1;VIXEN_LOOKDEV_CAPTURE_STATE=midday;VIXEN_LOOKDEV_CAPTURE_ANGLE=0;VIXEN_LOOKDEV_CAPTURE_FRAMES=4;VIXEN_WINDOW_WIDTH=501;VIXEN_WINDOW_HEIGHT=333;VIXEN_LOOKDEV_CAPTURE_DIR=${_temporal_dir};VIXEN_HDR_EXPOSURE_FIXED=1")
    vixen_lock_gpu_tests(TESTS "${_temporal_test}")

    # T-2883: one look-dev state under the Khronos validation layer. Fails when a
    # descriptor or dispatch uses a null ray-query TLAS (only reachable on a device
    # with RayQueryLighting; Dozen compiles the binding out).
    set(_validation_layer_path "${VIXEN_VULKAN_LAYER_PATH}")
    if(WIN32 AND NOT _validation_layer_path AND DEFINED ENV{VULKAN_SDK})
        set(_validation_layer_path "$ENV{VULKAN_SDK}/Bin")
    endif()
    if(_validation_layer_path)
        set(_validation_test "Application.LookdevCapture.NoNullAccelerationStructure")
        set(_validation_dir "${VIXEN_CAPTURE_DEFAULT_ROOT}/lookdev-validation")
        _vixen_lookdev_add_exe_test("${_validation_test}"
            "--gtest_filter=LookdevCapture.RendersFourStatesAtFourAnglesDeterministically"
            "--render-scale=1.0" "--upscaler=none")
        set_tests_properties("${_validation_test}" PROPERTIES LABELS "Application" TIMEOUT 900
            ENVIRONMENT "${_lookdev_test_environment};VK_LAYER_PATH=${_validation_layer_path};VK_INSTANCE_LAYERS=VK_LAYER_KHRONOS_validation;VIXEN_LOOKDEV_CAPTURE_STATE=midday;VIXEN_LOOKDEV_CAPTURE_ANGLE=0;VIXEN_LOOKDEV_CAPTURE_FRAMES=4;VIXEN_WINDOW_WIDTH=500;VIXEN_WINDOW_HEIGHT=500;VIXEN_LOOKDEV_CAPTURE_DIR=${_validation_dir};VIXEN_HDR_EXPOSURE_FIXED=1"
            FAIL_REGULAR_EXPRESSION "pAccelerationStructures-03580;acceleration structure descriptor .* is using acceleration structure VkAccelerationStructureKHR 0x0")
        vixen_lock_gpu_tests(TESTS "${_validation_test}")

        # Every ring image the march binds must already be in its descriptor's layout:
        # the first frame of each of the four images is where an undeclared binding fails.
        set(_layout_test "Application.LookdevCapture.StorageImageLayoutsMatchDescriptors")
        _vixen_lookdev_add_exe_test("${_layout_test}"
            "--gtest_filter=LookdevCapture.RendersFourStatesAtFourAnglesDeterministically"
            "--render-scale=1.0" "--upscaler=none")
        set_tests_properties("${_layout_test}" PROPERTIES LABELS "Application" TIMEOUT 900
            ENVIRONMENT "${_lookdev_test_environment};VK_LAYER_PATH=${_validation_layer_path};VK_INSTANCE_LAYERS=VK_LAYER_KHRONOS_validation;VIXEN_LOOKDEV_CAPTURE_STATE=midday;VIXEN_LOOKDEV_CAPTURE_ANGLE=0;VIXEN_LOOKDEV_CAPTURE_FRAMES=8;VIXEN_WINDOW_WIDTH=500;VIXEN_WINDOW_HEIGHT=500;VIXEN_LOOKDEV_CAPTURE_DIR=${_validation_dir}-layouts;VIXEN_HDR_EXPOSURE_FIXED=1"
            FAIL_REGULAR_EXPRESSION "None-09600")
        vixen_lock_gpu_tests(TESTS "${_layout_test}")
    endif()

    foreach(_jitter_scale IN ITEMS 1.0 0.5)
        set(_jitter_test "Application.ReconstructionInputs.Jitter.${_jitter_scale}")
        set(_jitter_dir "${VIXEN_CAPTURE_DEFAULT_ROOT}/reconstruction/jitter-${_jitter_scale}")
        _vixen_lookdev_add_exe_test("${_jitter_test}"
            "--gtest_filter=LookdevCapture.RendersFourStatesAtFourAnglesDeterministically"
            "--render-scale=${_jitter_scale}" "--upscaler=none")
        set_tests_properties("${_jitter_test}" PROPERTIES LABELS "Application" TIMEOUT 900
            ENVIRONMENT "${_lookdev_test_environment};VIXEN_RECONSTRUCTION_DEPTH=1;VIXEN_LOOKDEV_DEPTH_READBACK=1;VIXEN_LOOKDEV_READBACK=1;VIXEN_LOOKDEV_JITTER_PROBE=1;VIXEN_LOOKDEV_CAPTURE_STATE=midday;VIXEN_LOOKDEV_CAPTURE_ANGLE=0;VIXEN_LOOKDEV_CAPTURE_FRAMES=4;VIXEN_WINDOW_WIDTH=501;VIXEN_WINDOW_HEIGHT=333;VIXEN_LOOKDEV_CAPTURE_DIR=${_jitter_dir};VIXEN_HDR_EXPOSURE_FIXED=1")
        vixen_lock_gpu_tests(TESTS "${_jitter_test}")
    endforeach()

    # Native S2 parity jobs capture one state/angle/mode per CTest case. Keeping
    # each GPU capture as its own test lets the box queue admit it independently;
    # the lane compares each reference/system pair after both jobs finish.
    set(_exposure_parity_tests)
    foreach(_state IN ITEMS midday late-afternoon overcast night-service)
        foreach(_angle RANGE 0 3)
            foreach(_mode IN ITEMS reference system)
                set(_test "Application.ExposureTonemapParity.${_mode}.${_state}.angle${_angle}")
                set(_capture_dir "${VIXEN_CAPTURE_DEFAULT_ROOT}/exposure-parity/${_state}-angle-${_angle}/${_mode}")
                set(_mode_environment "")
                set(_mode_unset "")
                if(_mode STREQUAL "reference")
                    set(_mode_environment ";VIXEN_EXPOSURE_TONEMAP_REFERENCE=1")
                else()
                    # A host-level reference flag must not turn the system capture into a second reference.
                    set(_mode_unset ";VIXEN_EXPOSURE_TONEMAP_REFERENCE=unset:")
                endif()
                _vixen_lookdev_add_exe_test("${_test}"
                            "--gtest_filter=LookdevCapture.RendersFourStatesAtFourAnglesDeterministically")
                set_tests_properties("${_test}" PROPERTIES
                    LABELS "Application"
                    TIMEOUT 900
                    ENVIRONMENT
                        "${_lookdev_test_environment};VIXEN_LOOKDEV_CAPTURE_STATE=${_state};VIXEN_LOOKDEV_CAPTURE_ANGLE=${_angle};VIXEN_LOOKDEV_CAPTURE_FRAMES=1;VIXEN_LOOKDEV_CAPTURE_DIR=${_capture_dir}${_mode_environment}"
                    ENVIRONMENT_MODIFICATION
                        "VIXEN_TEST_CELSHADE_LAMBERT_GGX=unset:;VIXEN_DDGI_CORNELL_BAKED_DEMO=unset:;VIXEN_DDGI_CORNELL_VIRTUAL_DEMO=unset:;VIXEN_DDGI_CORNELL_HYBRID_DEMO=unset:;VIXEN_DDGI_CORNELL_MIXED_DEMO=unset:${_mode_unset}")
                list(APPEND _exposure_parity_tests "${_test}")
            endforeach()
        endforeach()
    endforeach()
    vixen_lock_gpu_tests(TESTS ${_exposure_parity_tests})
    message(STATUS "[Application Tests] Added: 32 one-frame native tone-map parity captures")

    # Saturation channel: one midday frame at saturation 1, 0 and 2 in one process (the tone-map stage), then the
    # system tone map and its reference shader are captured separately so the lane can compare the pair.
    foreach(_mode IN ITEMS system reference)
        set(_test "Application.LookdevCapture.SaturationChannel.${_mode}")
        set(_mode_environment "")
        set(_mode_unset "")
        if(_mode STREQUAL "reference")
            set(_mode_environment ";VIXEN_EXPOSURE_TONEMAP_REFERENCE=1")
        else()
            set(_mode_unset ";VIXEN_EXPOSURE_TONEMAP_REFERENCE=unset:")
        endif()
        _vixen_lookdev_add_exe_test("${_test}" "--gtest_filter=LookdevCapture.SaturationChannel")
        set_tests_properties("${_test}" PROPERTIES
            LABELS "Application"
            TIMEOUT 900
            ENVIRONMENT
                "${_lookdev_test_environment};VIXEN_LOOKDEV_CAPTURE_STATE=midday;VIXEN_LOOKDEV_CAPTURE_ANGLE=0;VIXEN_LOOKDEV_CAPTURE_FRAMES=4;VIXEN_LOOKDEV_CAPTURE_DIR=${VIXEN_CAPTURE_DEFAULT_ROOT}/saturation/${_mode}${_mode_environment}"
            ENVIRONMENT_MODIFICATION
                "VIXEN_TEST_CELSHADE_LAMBERT_GGX=unset:;VIXEN_DDGI_CORNELL_BAKED_DEMO=unset:;VIXEN_DDGI_CORNELL_VIRTUAL_DEMO=unset:;VIXEN_DDGI_CORNELL_HYBRID_DEMO=unset:;VIXEN_DDGI_CORNELL_MIXED_DEMO=unset:${_mode_unset}")
        vixen_lock_gpu_tests(TESTS "${_test}")
    endforeach()

    # Owner exposure acceptance scenes: a closed room beside the stage, seen from outside through
    # its doorway, from inside through its window, and on a walk in and back out. The adaptation
    # step is pinned to 0.1 s so 5 frames are 0.5 s of simulated time per walk capture.
    set(_exposure_room_tests)
    foreach(_room IN ITEMS door window walk)
        set(_frames 30)
        if(_room STREQUAL "walk")
            set(_frames 5)
        endif()
        set(_test "Application.LookdevCapture.ExposureRoom.${_room}")
        _vixen_lookdev_add_exe_test("${_test}"
                    "--gtest_filter=LookdevCapture.RendersExposureRoomAcceptance")
        set_tests_properties("${_test}" PROPERTIES
            LABELS "Application"
            TIMEOUT 1200
            ENVIRONMENT
                "${_lookdev_test_environment};VIXEN_LOOKDEV_EXPOSURE_ROOM=${_room};VIXEN_HDR_EXPOSURE_DT=0.1;VIXEN_LOOKDEV_CAPTURE_FRAMES=${_frames};VIXEN_WINDOW_WIDTH=480;VIXEN_WINDOW_HEIGHT=320;VIXEN_HDR_METER_DEBUG=200;VIXEN_LOOKDEV_CAPTURE_BUDGET_MS=900000;VIXEN_LOOKDEV_CAPTURE_DIR=${VIXEN_CAPTURE_DEFAULT_ROOT}/exposure-room/${_room}"
            ENVIRONMENT_MODIFICATION
                "VIXEN_TEST_CELSHADE_LAMBERT_GGX=unset:;VIXEN_DDGI_CORNELL_BAKED_DEMO=unset:;VIXEN_DDGI_CORNELL_VIRTUAL_DEMO=unset:;VIXEN_DDGI_CORNELL_HYBRID_DEMO=unset:;VIXEN_DDGI_CORNELL_MIXED_DEMO=unset:")
        list(APPEND _exposure_room_tests "${_test}")
    endforeach()
    vixen_lock_gpu_tests(TESTS ${_exposure_room_tests})

    set(_glyphsdf_capture_dir "${VIXEN_CAPTURE_DEFAULT_ROOT}/glyphsdf")
    set(_glyphsdf_capture_tests)
    foreach(_variant IN ITEMS latin-carved latin-embossed qps-rtl-carved qps-rtl-embossed)
        set(_test "Application.LookdevCapture.GlyphSdf.${_variant}")
        set(_capture_dir "${_glyphsdf_capture_dir}/${_variant}")
        _vixen_lookdev_add_exe_test("${_test}"
                    "--gtest_filter=LookdevCapture.RendersGlyphSdfLocalizedSign")
        set_tests_properties("${_test}" PROPERTIES
            LABELS "Application"
            TIMEOUT 1200
            ENVIRONMENT
                "${_lookdev_test_environment};VIXEN_WINDOW_WIDTH=1920;VIXEN_WINDOW_HEIGHT=1080;VIXEN_GLYPHSDF_SCENE=1;VIXEN_GLYPHSDF_VARIANT=${_variant};VIXEN_GLYPHSDF_TEXT_INVARIANT=1;VIXEN_LOOKDEV_CAPTURE_FRAMES=1;VIXEN_LOOKDEV_CAPTURE_BUDGET_MS=900000;VIXEN_LOOKDEV_CAPTURE_DIR=${_capture_dir};VIXEN_CACHE_DIR=${_capture_dir}/cache-r768-canonicalabi;VIXEN_SHARED_CACHE_DIR=${_capture_dir}/shared-cache-r768-canonicalabi"
            ENVIRONMENT_MODIFICATION
                "VIXEN_TEST_CELSHADE_LAMBERT_GGX=set:1;VIXEN_DDGI_CORNELL_BAKED_DEMO=unset:;VIXEN_DDGI_CORNELL_VIRTUAL_DEMO=unset:;VIXEN_DDGI_CORNELL_HYBRID_DEMO=unset:;VIXEN_DDGI_CORNELL_MIXED_DEMO=unset:;VIXEN_POLICY_STENCIL=unset:;VIXEN_POLICY_STENCIL_TILES=unset:;VIXEN_GLYPHSDF_COMPARE=unset:")
        list(APPEND _glyphsdf_capture_tests "${_test}")
    endforeach()
    # ColdBound below wipes the latin-carved directory (--fresh) and re-runs that capture in it: under a
    # concurrent suite (R884) the two must not overlap.
    set_property(TEST "Application.LookdevCapture.GlyphSdf.latin-carved"
        APPEND PROPERTY RESOURCE_LOCK "lookdev-glyphsdf-latin-carved-dir")

    # Both shaped layouts share one graph and frame so the same mixed-script
    # literal can be compared side by side without a second cold pipeline build.
    # Cold-start bound (T-4541): the fresh-cache latin-carved capture must produce its frame while the
    # sampled process-tree RSS stays under the cap. Measured cold peak is ~1.1 GiB (was 36-38 GB before
    # the bounded glyph loops), so 4 GiB leaves headroom but still fails a return of the unbounded shape.
    find_package(Python3 COMPONENTS Interpreter QUIET)
    if(Python3_Interpreter_FOUND)
        set(_glyphsdf_cold_dir "${_glyphsdf_capture_dir}/latin-carved")
        vixen_capture_command(_glyphsdf_cold_command
            COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_SOURCE_DIR}/../tools/measure-cold-pipeline.py"
                    --out "${_glyphsdf_cold_dir}/cold-bound" --cap 4G --timeout 1100
                    "--fresh=${_glyphsdf_cold_dir}" --payload-exe "$<TARGET_FILE:vixen_lookdev_capture>"
                    --expect-file "${_glyphsdf_cold_dir}/glyphsdf-latin-carved.png"
                    -- "${CMAKE_CTEST_COMMAND}" --test-dir "${CMAKE_BINARY_DIR}" -R "^Application.LookdevCapture.GlyphSdf.latin-carved$"
                    --output-log "${CMAKE_BINARY_DIR}/runtime-captures/glyphsdf/cold-bound-ctest.log")
        add_test(NAME "Application.LookdevCapture.GlyphSdf.latin-carved.ColdBound"
            COMMAND ${_glyphsdf_cold_command})
        set_tests_properties("Application.LookdevCapture.GlyphSdf.latin-carved.ColdBound" PROPERTIES
            LABELS "Application;GlyphSdfColdBound" TIMEOUT 1200
            RESOURCE_LOCK "lookdev-glyphsdf-latin-carved-dir")
        vixen_lock_gpu_tests(TESTS "Application.LookdevCapture.GlyphSdf.latin-carved.ColdBound")
    endif()

    set(_glyphsdf_rtl_pair_test "Application.LookdevCapture.GlyphSdf.RtlProof.Pair")
    set(_glyphsdf_rtl_pair_dir "${_glyphsdf_capture_dir}/rtl-proof-pair")
    _vixen_lookdev_add_exe_test("${_glyphsdf_rtl_pair_test}"
                "--gtest_filter=LookdevCapture.RendersGlyphSdfLocalizedSign")
    set_tests_properties("${_glyphsdf_rtl_pair_test}" PROPERTIES
        LABELS "Application;GlyphSdfProofPair"
        TIMEOUT 1800
        ENVIRONMENT
            "${_lookdev_test_environment};VIXEN_WINDOW_WIDTH=1920;VIXEN_WINDOW_HEIGHT=1080;VIXEN_GLYPHSDF_SCENE=1;VIXEN_GLYPHSDF_RTL_PROOF=1;VIXEN_GLYPHSDF_VARIANT=rtl-proof-pair;VIXEN_GLYPHSDF_TEXT_INVARIANT=1;VIXEN_LOOKDEV_CAPTURE_FRAMES=1;VIXEN_LOOKDEV_CAPTURE_BUDGET_MS=900000;VIXEN_LOOKDEV_CAPTURE_DIR=${_glyphsdf_rtl_pair_dir};VIXEN_CACHE_DIR=${_glyphsdf_rtl_pair_dir}/cache-r768-canonicalabi;VIXEN_SHARED_CACHE_DIR=${_glyphsdf_rtl_pair_dir}/shared-cache-r768-canonicalabi"
        ENVIRONMENT_MODIFICATION
            "VIXEN_TEST_CELSHADE_LAMBERT_GGX=set:1;VIXEN_DDGI_CORNELL_BAKED_DEMO=unset:;VIXEN_DDGI_CORNELL_VIRTUAL_DEMO=unset:;VIXEN_DDGI_CORNELL_HYBRID_DEMO=unset:;VIXEN_POLICY_STENCIL=unset:;VIXEN_POLICY_STENCIL_TILES=unset:;VIXEN_GLYPHSDF_COMPARE=unset:")
    list(APPEND _glyphsdf_capture_tests "${_glyphsdf_rtl_pair_test}")

    # Row 106 guard: the same scene, run past the four-frame timestamp ring so every pass's GPU time
    # is measured; the test fails when one submission exceeds a quarter of the native watchdog.
    set(_glyphsdf_rtl_guard_test "Application.LookdevCapture.GlyphSdf.RtlProof.SubmitGuard")
    set(_glyphsdf_rtl_guard_dir "${_glyphsdf_capture_dir}/rtl-proof-submit-guard")
    _vixen_lookdev_add_exe_test("${_glyphsdf_rtl_guard_test}"
                "--gtest_filter=LookdevCapture.RendersGlyphSdfLocalizedSign")
    set_tests_properties("${_glyphsdf_rtl_guard_test}" PROPERTIES
        LABELS "Application;GlyphSdfProofPair"
        TIMEOUT 1800
        ENVIRONMENT
            "${_lookdev_test_environment};VIXEN_WINDOW_WIDTH=1920;VIXEN_WINDOW_HEIGHT=1080;VIXEN_GLYPHSDF_SCENE=1;VIXEN_GLYPHSDF_RTL_PROOF=1;VIXEN_GLYPHSDF_VARIANT=rtl-proof-pair;VIXEN_GPU_SUBMIT_GUARD=1;VIXEN_LOOKDEV_CAPTURE_FRAMES=6;VIXEN_LOOKDEV_CAPTURE_BUDGET_MS=900000;VIXEN_LOOKDEV_CAPTURE_DIR=${_glyphsdf_rtl_guard_dir};VIXEN_CACHE_DIR=${_glyphsdf_rtl_guard_dir}/cache-r768-canonicalabi;VIXEN_SHARED_CACHE_DIR=${_glyphsdf_rtl_guard_dir}/shared-cache-r768-canonicalabi"
        ENVIRONMENT_MODIFICATION
            "VIXEN_TEST_CELSHADE_LAMBERT_GGX=set:1;VIXEN_DDGI_CORNELL_BAKED_DEMO=unset:;VIXEN_DDGI_CORNELL_VIRTUAL_DEMO=unset:;VIXEN_DDGI_CORNELL_HYBRID_DEMO=unset:;VIXEN_POLICY_STENCIL=unset:;VIXEN_POLICY_STENCIL_TILES=unset:;VIXEN_GLYPHSDF_COMPARE=unset:")
    # The guard asserts per-pass GPU milliseconds, a timing measurement: it must not share the
    # device with the other cases of a concurrent suite (R884 keeps measurements exclusive). Under
    # 14-wide sharing the same pass measured 574-735 ms against the 500 ms guard (opus-gputest1).
    set_tests_properties("${_glyphsdf_rtl_guard_test}" PROPERTIES RUN_SERIAL TRUE)
    list(APPEND _glyphsdf_capture_tests "${_glyphsdf_rtl_guard_test}")

    foreach(_resolution IN ITEMS 128 256)
        set(_glyphsdf_compare_test "Application.LookdevCapture.GlyphSdf.AnalyticVsVoxel${_resolution}")
        if(_resolution EQUAL 256)
            set(_glyphsdf_compare_test "Application.LookdevCapture.GlyphSdf.AnalyticVsVoxel")
        endif()
        set(_glyphsdf_compare_dir "${_glyphsdf_capture_dir}/analytic-vs-voxel-${_resolution}")
        _vixen_lookdev_add_exe_test("${_glyphsdf_compare_test}"
                    "--gtest_filter=LookdevCapture.RendersGlyphSdfAnalyticVsVoxel")
        set_tests_properties("${_glyphsdf_compare_test}" PROPERTIES
            LABELS "Application;GlyphSdfText${_resolution}Yaw0"
            TIMEOUT 1800
            ENVIRONMENT
                "${_lookdev_test_environment};VIXEN_WINDOW_WIDTH=1920;VIXEN_WINDOW_HEIGHT=1080;VIXEN_GLYPHSDF_SCENE=1;VIXEN_GLYPHSDF_COMPARE=1;VIXEN_GLYPHSDF_VARIANT=latin-carved;VIXEN_GLYPHSDF_BAKE_RESOLUTION=${_resolution};VIXEN_LOOKDEV_CAPTURE_FRAMES=1;VIXEN_LOOKDEV_CAPTURE_BUDGET_MS=900000;VIXEN_LOOKDEV_CAPTURE_DIR=${_glyphsdf_compare_dir};VIXEN_PERF_CSV=${_glyphsdf_compare_dir}/native-perf.csv"
            ENVIRONMENT_MODIFICATION
                "VIXEN_TEST_CELSHADE_LAMBERT_GGX=set:1;VIXEN_DDGI_CORNELL_BAKED_DEMO=unset:;VIXEN_DDGI_CORNELL_VIRTUAL_DEMO=unset:;VIXEN_DDGI_CORNELL_HYBRID_DEMO=unset:;VIXEN_DDGI_CORNELL_MIXED_DEMO=unset:;VIXEN_POLICY_STENCIL=unset:;VIXEN_POLICY_STENCIL_TILES=unset:;VIXEN_SHADOW_CONFIG_BIAS_EPSILON=unset:")
        list(APPEND _glyphsdf_capture_tests "${_glyphsdf_compare_test}")

        set(_glyphsdf_yaw_test "Application.LookdevCapture.GlyphSdf.AnalyticVsVoxel${_resolution}.Yaw30")
        set(_glyphsdf_yaw_dir "${_glyphsdf_capture_dir}/analytic-vs-voxel-${_resolution}-yaw30")
        _vixen_lookdev_add_exe_test("${_glyphsdf_yaw_test}"
                    "--gtest_filter=LookdevCapture.RendersGlyphSdfAnalyticVsVoxel")
        set_tests_properties("${_glyphsdf_yaw_test}" PROPERTIES
            LABELS "Application;GlyphSdfText${_resolution}Yaw30"
            TIMEOUT 1800
            ENVIRONMENT
                "${_lookdev_test_environment};VIXEN_WINDOW_WIDTH=1920;VIXEN_WINDOW_HEIGHT=1080;VIXEN_GLYPHSDF_SCENE=1;VIXEN_GLYPHSDF_COMPARE=1;VIXEN_GLYPHSDF_VARIANT=latin-carved;VIXEN_GLYPHSDF_BAKE_RESOLUTION=${_resolution};VIXEN_LOOKDEV_CAPTURE_ANGLE=0;VIXEN_GLYPHSDF_CAPTURE_YAW_DEGREES=30;VIXEN_LOOKDEV_CAPTURE_FRAMES=1;VIXEN_LOOKDEV_CAPTURE_BUDGET_MS=900000;VIXEN_LOOKDEV_CAPTURE_DIR=${_glyphsdf_yaw_dir};VIXEN_PERF_CSV=${_glyphsdf_yaw_dir}/native-perf.csv"
            ENVIRONMENT_MODIFICATION
                "VIXEN_TEST_CELSHADE_LAMBERT_GGX=set:1;VIXEN_DDGI_CORNELL_BAKED_DEMO=unset:;VIXEN_DDGI_CORNELL_VIRTUAL_DEMO=unset:;VIXEN_DDGI_CORNELL_HYBRID_DEMO=unset:;VIXEN_DDGI_CORNELL_MIXED_DEMO=unset:;VIXEN_POLICY_STENCIL=unset:;VIXEN_POLICY_STENCIL_TILES=unset:;VIXEN_SHADOW_CONFIG_BIAS_EPSILON=unset:")
        list(APPEND _glyphsdf_capture_tests "${_glyphsdf_yaw_test}")
    endforeach()

    set(_stored_sdf_brickmap_test "Application.LookdevCapture.StoredSdf.Brickmap")
    set(_stored_sdf_brickmap_dir "${_glyphsdf_capture_dir}/nontext-brickmap")
    _vixen_lookdev_add_exe_test("${_stored_sdf_brickmap_test}"
                "--gtest_filter=LookdevCapture.RendersFourStatesAtFourAnglesDeterministically")
    set_tests_properties("${_stored_sdf_brickmap_test}" PROPERTIES
        LABELS "Application;StoredSdfBrickmap"
        TIMEOUT 1800
        ENVIRONMENT
            "${_lookdev_test_environment};VIXEN_WINDOW_WIDTH=1920;VIXEN_WINDOW_HEIGHT=1080;VIXEN_BRICKMAP_SCENE=1;VIXEN_LOOKDEV_CAPTURE_STATE=midday;VIXEN_LOOKDEV_CAPTURE_ANGLE=0;VIXEN_LOOKDEV_CAPTURE_FRAMES=1;VIXEN_LOOKDEV_CAPTURE_BUDGET_MS=900000;VIXEN_LOOKDEV_CAPTURE_DIR=${_stored_sdf_brickmap_dir};VIXEN_PERF_CSV=${_stored_sdf_brickmap_dir}/native-perf.csv"
        ENVIRONMENT_MODIFICATION
            "VIXEN_TEST_CELSHADE_LAMBERT_GGX=set:1;VIXEN_DDGI_CORNELL_BAKED_DEMO=unset:;VIXEN_DDGI_CORNELL_VIRTUAL_DEMO=unset:;VIXEN_DDGI_CORNELL_HYBRID_DEMO=unset:;VIXEN_DDGI_CORNELL_MIXED_DEMO=unset:;VIXEN_POLICY_STENCIL=unset:;VIXEN_POLICY_STENCIL_TILES=unset:")

    foreach(_resolution IN ITEMS 128 256)
        foreach(_yaw IN ITEMS 0 30)
            set(_sdf_filter_nontext_test "Application.LookdevCapture.SdfFilter.NonText${_resolution}.Yaw${_yaw}")
            set(_sdf_filter_nontext_dir "${_glyphsdf_capture_dir}/sdf-filter-nontext-${_resolution}-yaw${_yaw}")
            _vixen_lookdev_add_exe_test("${_sdf_filter_nontext_test}"
                        "--gtest_filter=LookdevCapture.RendersSdfFilterNonText")
            set_tests_properties("${_sdf_filter_nontext_test}" PROPERTIES
                LABELS "Application;GlyphSdfNonText${_resolution}Yaw${_yaw}"
                TIMEOUT 1200
                ENVIRONMENT
                    "${_lookdev_test_environment};VIXEN_WINDOW_WIDTH=1920;VIXEN_WINDOW_HEIGHT=1080;VIXEN_SDF_FILTER_NON_TEXT=1;VIXEN_SDF_FILTER_NON_TEXT_RESOLUTION=${_resolution};VIXEN_GLYPHSDF_CAPTURE_YAW_DEGREES=${_yaw};VIXEN_LOOKDEV_CAPTURE_STATE=midday;VIXEN_LOOKDEV_CAPTURE_ANGLE=0;VIXEN_LOOKDEV_CAPTURE_FRAMES=1;VIXEN_LOOKDEV_CAPTURE_BUDGET_MS=900000;VIXEN_LOOKDEV_CAPTURE_DIR=${_sdf_filter_nontext_dir};VIXEN_PERF_CSV=${_sdf_filter_nontext_dir}/native-perf.csv"
                ENVIRONMENT_MODIFICATION
                    "VIXEN_TEST_CELSHADE_LAMBERT_GGX=set:1;VIXEN_DDGI_CORNELL_BAKED_DEMO=unset:;VIXEN_DDGI_CORNELL_VIRTUAL_DEMO=unset:;VIXEN_DDGI_CORNELL_HYBRID_DEMO=unset:;VIXEN_DDGI_CORNELL_MIXED_DEMO=unset:;VIXEN_GLYPHSDF_SCENE=unset:;VIXEN_GLYPHSDF_COMPARE=unset:;VIXEN_BRICKMAP_SCENE=unset:;VIXEN_POLICY_STENCIL=unset:;VIXEN_POLICY_STENCIL_TILES=unset:;VIXEN_SHADOW_CONFIG_BIAS_EPSILON=unset:")
            list(APPEND _glyphsdf_capture_tests "${_sdf_filter_nontext_test}")
        endforeach()
    endforeach()

    # Each isolation capture changes exactly one renderer/bake input from the
    # 128^3 non-text sphere baseline. The slow-trilinear variant preserves the
    # eight sampled values but bypasses the contiguous same-brick load path.
    set(_stored_sdf_isolation_tests)
    foreach(_diagnostic IN ITEMS ShadowOff ShadowBiasOneVoxel StoredNormals SlowTrilinear ExtraApron)
        set(_diagnostic_test "Application.LookdevCapture.StoredSdf.Isolation.${_diagnostic}")
        set(_diagnostic_settings_args)
        set(_diagnostic_dir "${_glyphsdf_capture_dir}/isolation-${_diagnostic}")
        if(_diagnostic STREQUAL "ShadowOff")
            set(_diagnostic_override "")
            set(_diagnostic_settings_args "--render-settings=${CMAKE_CURRENT_LIST_DIR}/render-settings/shadow-off.json")
        elseif(_diagnostic STREQUAL "ShadowBiasOneVoxel")
            set(_diagnostic_override "VIXEN_SHADOW_CONFIG_BIAS_EPSILON=set:0.15")
        elseif(_diagnostic STREQUAL "StoredNormals")
            set(_diagnostic_override "VIXEN_SHELL_NORMALS=set:1")
        elseif(_diagnostic STREQUAL "SlowTrilinear")
            set(_diagnostic_override "VIXEN_SDF_FORCE_SLOW_TRILINEAR=set:1")
        else()
            set(_diagnostic_override "VIXEN_SDF_FILTER_NON_TEXT_EXTRA_APRON=set:1")
        endif()
        _vixen_lookdev_add_exe_test("${_diagnostic_test}"
                    "--gtest_filter=LookdevCapture.RendersSdfFilterNonText" ${_diagnostic_settings_args})
        set_tests_properties("${_diagnostic_test}" PROPERTIES
            LABELS "Application;StoredSdfIsolation${_diagnostic}"
            TIMEOUT 1800
            ENVIRONMENT
                "${_lookdev_test_environment};VIXEN_WINDOW_WIDTH=1920;VIXEN_WINDOW_HEIGHT=1080;VIXEN_SDF_FILTER_NON_TEXT=1;VIXEN_SDF_FILTER_NON_TEXT_RESOLUTION=128;VIXEN_GLYPHSDF_CAPTURE_YAW_DEGREES=0;VIXEN_LOOKDEV_CAPTURE_STATE=midday;VIXEN_LOOKDEV_CAPTURE_ANGLE=0;VIXEN_LOOKDEV_CAPTURE_FRAMES=1;VIXEN_LOOKDEV_CAPTURE_BUDGET_MS=900000;VIXEN_LOOKDEV_CAPTURE_DIR=${_diagnostic_dir};VIXEN_PERF_CSV=${_diagnostic_dir}/native-perf.csv"
            ENVIRONMENT_MODIFICATION
                "VIXEN_TEST_CELSHADE_LAMBERT_GGX=set:1;VIXEN_DDGI_CORNELL_BAKED_DEMO=unset:;VIXEN_DDGI_CORNELL_VIRTUAL_DEMO=unset:;VIXEN_DDGI_CORNELL_HYBRID_DEMO=unset:;VIXEN_POLICY_STENCIL=unset:;VIXEN_POLICY_STENCIL_TILES=unset:;VIXEN_GLYPHSDF_SCENE=unset:;VIXEN_GLYPHSDF_COMPARE=unset:;VIXEN_BRICKMAP_SCENE=unset:;VIXEN_SDF_FILTER_NON_TEXT_EXTRA_APRON=unset:;VIXEN_SDF_FORCE_SLOW_TRILINEAR=unset:;VIXEN_SHELL_NORMALS=unset:;VIXEN_SHADOW_CONFIG_BIAS_EPSILON=unset:;${_diagnostic_override}")
        list(APPEND _stored_sdf_isolation_tests "${_diagnostic_test}")
    endforeach()
    vixen_lock_gpu_tests(TESTS ${_glyphsdf_capture_tests} ${_stored_sdf_isolation_tests})
    message(STATUS "[Application Tests] Added: glyph and non-text SDF comparisons at 128^3/256^3 from 0/30 degree yaws")

    # R860 RL0 witness 2 (R892.27): the frames either side of the LOD fixture's band switch (same
    # camera, the threshold moved across the pose's q) must differ by at most 8 levels. Tolerance 0
    # is the exact preset (no switch). The fixture's switch is invisible at 1/8 px only: at 1/4, 1/2
    # and 1 px the dropped bump's crease shading pops (opus-rl0 report, owner question), so those
    # tolerances are evidence runs, not registered gates.
    set(_lod_switch_tests)
    foreach(_tolerance IN ITEMS 0 0.125)
        string(REPLACE "." "p" _tolerance_name "${_tolerance}")
        set(_lod_switch_test "Application.LookdevCapture.LodSwitch.T${_tolerance_name}")
        set(_lod_switch_dir "${VIXEN_CAPTURE_DEFAULT_ROOT}/lod-switch/t${_tolerance_name}")
        _vixen_lookdev_add_exe_test("${_lod_switch_test}"
                    "--gtest_filter=LookdevCapture.LodBandSwitchIsInvisible")
        set_tests_properties("${_lod_switch_test}" PROPERTIES
            LABELS "Application;LodSwitch"
            TIMEOUT 1200
            ENVIRONMENT
                "${_lookdev_test_environment};VIXEN_LOOKDEV_LOD_SWITCH=1;VIXEN_SHELL_TOLERANCE_PX=${_tolerance};VIXEN_LOD_BAND_STATS=1;VIXEN_LOOKDEV_CAPTURE_STATE=midday;VIXEN_LOOKDEV_CAPTURE_FRAMES=4;VIXEN_LOOKDEV_CAPTURE_BUDGET_MS=900000;VIXEN_LOOKDEV_CAPTURE_DIR=${_lod_switch_dir}"
            ENVIRONMENT_MODIFICATION
                "VIXEN_TEST_CELSHADE_LAMBERT_GGX=set:1;VIXEN_DDGI_CORNELL_BAKED_DEMO=unset:;VIXEN_DDGI_CORNELL_VIRTUAL_DEMO=unset:;VIXEN_DDGI_CORNELL_HYBRID_DEMO=unset:;VIXEN_GLYPHSDF_SCENE=unset:;VIXEN_GLYPHSDF_COMPARE=unset:;VIXEN_BRICKMAP_SCENE=unset:;VIXEN_SDF_FILTER_NON_TEXT=unset:;VIXEN_LOOKDEV_EXPOSURE_ROOM=unset:;VIXEN_POLICY_STENCIL=unset:;VIXEN_POLICY_STENCIL_TILES=unset:")
        list(APPEND _lod_switch_tests "${_lod_switch_test}")
    endforeach()
    vixen_lock_gpu_tests(TESTS ${_lod_switch_tests})

    # opus-rl0 STOP 2 (i): CPU replay of the swapped-in load-scenario hull (no GPU work).
    _vixen_lookdev_add_exe_test("Application.RecipeSwapReplay" "--gtest_filter=RecipeSwapReplay.*")
    set_tests_properties("Application.RecipeSwapReplay" PROPERTIES
        LABELS "Application;RecipeSwapReplay"
        TIMEOUT 600
        ENVIRONMENT "VIXEN_LOOKDEV_CAPTURE_DIR=${VIXEN_CAPTURE_DEFAULT_ROOT}/recipe-swap-replay")

    # Scheduling cost and selection family of every look-dev capture. COST is the serial wall time in
    # seconds measured on Dozen (cl-glmdepth1 ctest -L gpu, 2026-11-07); it is a relative weight, not a
    # timing claim. The GPU shard planner (tools/shard-ctest-tests.py) packs longest-first by it, so the
    # multi-minute captures land on different shards. The family labels let a lane select the captures a
    # change can affect (ctest -L lookdev-glyphsdf); the generated lookdev-affected-by.tsv (target lookdev_affected_manifest) maps
    # source paths to families from what each family's capture processes actually opened.
    set(_lookdev_family_rules
        "^Application\\.LookdevCapture\\.(State|SinglePass)\\.@lookdev-states"
        "^Application\\.LookdevCapture\\.RendersFourStates@lookdev-states"
        "^Application\\.LookdevCapture\\.Presentation\\.@lookdev-presentation"
        "^Application\\.(LookdevCapture\\.SaturationChannel|ExposureTonemapParity)\\.@lookdev-tonemap"
        "^Application\\.LookdevCapture\\.ExposureRoom\\.@lookdev-exposure"
        "^Application\\.LookdevCapture\\.GlyphSdf\\.@lookdev-glyphsdf"
        "^Application\\.LookdevCapture\\.(StoredSdf|SdfFilter)\\.@lookdev-sdf-bake"
        "^Application\\.LookdevCapture\\.LodSwitch\\.@lookdev-lod-switch"
        "^Application\\.(ReconstructionInputs\\.|LookdevCapture\\.(NoNullAcceleration|StorageImageLayouts))@lookdev-reconstruction")
    set(_lookdev_costs
        "Application.LookdevCapture.Presentation.night-service=526"
        "Application.LookdevCapture.Presentation.late-afternoon=444"
        "Application.LookdevCapture.Presentation.overcast=434"
        "Application.LookdevCapture.Presentation.midday=434"
        "Application.LookdevCapture.RendersFourStatesAtFourAnglesDeterministically=522"
        "Application.LookdevCapture.GlyphSdf.RtlProof.Pair=220"
        "Application.LookdevCapture.GlyphSdf.RtlProof.SubmitGuard=220"
        "Application.LookdevCapture.ExposureRoom.walk=181"
        "Application.LookdevCapture.GlyphSdf.AnalyticVsVoxel.Yaw30=171"
        "Application.LookdevCapture.GlyphSdf.AnalyticVsVoxel=158"
        "Application.LookdevCapture.State.night-service=141"
        "Application.LookdevCapture.State.overcast=124"
        "Application.LookdevCapture.State.late-afternoon=118"
        "Application.LookdevCapture.State.midday=117"
        "Application.LookdevCapture.GlyphSdf.qps-rtl-embossed=112"
        "Application.LookdevCapture.GlyphSdf.qps-rtl-carved=111"
        "Application.LookdevCapture.GlyphSdf.latin-embossed=109"
        "Application.LookdevCapture.GlyphSdf.latin-carved=101"
        "Application.LookdevCapture.GlyphSdf.AnalyticVsVoxel128=84"
        "Application.LookdevCapture.GlyphSdf.AnalyticVsVoxel128.Yaw30=80"
        "Application.LookdevCapture.GlyphSdf.latin-carved.ColdBound=76"
        "Application.LookdevCapture.SinglePass.night-service=74"
        "Application.LookdevCapture.StoredSdf.Brickmap=68"
        "Application.LookdevCapture.SdfFilter.NonText256.Yaw30=63"
        "Application.LookdevCapture.SinglePass.midday=61"
        "Application.LookdevCapture.SdfFilter.NonText128.Yaw30=61"
        "Application.LookdevCapture.SdfFilter.NonText256.Yaw0=61"
        "Application.LookdevCapture.SinglePass.late-afternoon=59"
        "Application.LookdevCapture.SinglePass.overcast=59"
        "Application.LookdevCapture.SdfFilter.NonText128.Yaw0=58"
        "Application.LookdevCapture.StoredSdf.Isolation.StoredNormals=55"
        "Application.LookdevCapture.StoredSdf.Isolation.ShadowBiasOneVoxel=52"
        "Application.LookdevCapture.StoredSdf.Isolation.ShadowOff=50"
        "Application.LookdevCapture.ExposureRoom.door=48"
        "Application.LookdevCapture.ExposureRoom.window=47")
    foreach(_entry IN LISTS _lookdev_costs)
        string(REGEX REPLACE "=.*$" "" _name "${_entry}")
        string(REGEX REPLACE "^.*=" "" _seconds "${_entry}")
        if(TEST "${_name}")
            set_tests_properties("${_name}" PROPERTIES COST ${_seconds})
        endif()
    endforeach()
    get_property(_lookdev_registered DIRECTORY PROPERTY TESTS)
    foreach(_test IN LISTS _lookdev_registered)
        foreach(_rule IN LISTS _lookdev_family_rules)
            string(REGEX REPLACE "@[^@]*$" "" _pattern "${_rule}")
            string(REGEX REPLACE "^.*@" "" _family "${_rule}")
            if(_test MATCHES "${_pattern}")
                set_property(TEST "${_test}" APPEND PROPERTY LABELS "${_family}")
            endif()
        endforeach()
    endforeach()

    # R812.15: the affected-test manifest is derived, not declared. Each family's input closure is recorded
    # from its own capture processes (open_recorder preloaded, tools/closure) and mapped through the build
    # graph to source files; closure_manifest merges the closures into ${CMAKE_BINARY_DIR}/generated/lookdev-affected-by.tsv.
    # Order and parallelism come from the OUTPUT/DEPENDS edges. Each lookdev_closure_<family> target drives
    # GPU captures: build it as its own queued GPU job (cmake --build <dir> --target lookdev_closure_<family>).
    # The recorder is an ELF LD_PRELOAD library and uses dlfcn/popen, so this closure path is
    # intentionally Linux-only until a native Windows recorder exists.  Do not expose its
    # POSIX-only sources to MSVC; the look-dev captures themselves remain available natively.
    if(NOT WIN32)
        add_library(vixen_open_recorder SHARED ${VIXEN_ROOT}/tools/closure/open_recorder.cpp)
        target_link_libraries(vixen_open_recorder PRIVATE ${CMAKE_DL_LIBS})
        add_executable(closure_manifest ${VIXEN_ROOT}/tools/closure/closure_manifest.cpp)
        add_executable(test_closure_manifest ${VIXEN_ROOT}/tools/closure/test_closure_manifest.cpp)
        target_link_libraries(test_closure_manifest PRIVATE GTest::gtest_main)
        add_test(NAME Application.LookdevClosure.Manifest COMMAND test_closure_manifest)
        set_tests_properties(Application.LookdevClosure.Manifest PROPERTIES LABELS "Application" TIMEOUT 60)
        set(_closure_dir "${CMAKE_BINARY_DIR}/lookdev-closure")
        set(_closure_families)
        set(_closure_stamps)
        set(_closure_arguments)
        foreach(_rule IN LISTS _lookdev_family_rules)
            string(REGEX REPLACE "^.*@" "" _family "${_rule}")
            if(_family IN_LIST _closure_families)
                continue()
            endif()
            list(APPEND _closure_families "${_family}")
            set(_stamp "${_closure_dir}/${_family}.stamp")
            add_custom_command(OUTPUT "${_stamp}"
                COMMAND ${CMAKE_COMMAND} -DCLOSURE_FAMILY=${_family}
                    "-DCLOSURE_RECORDER=$<TARGET_FILE:vixen_open_recorder>"
                    -DCLOSURE_OUT=${_closure_dir}/${_family} -DCLOSURE_BUILD_DIR=${CMAKE_BINARY_DIR}
                    -DCLOSURE_STAMP=${_stamp} -P ${CMAKE_CURRENT_LIST_DIR}/record_lookdev_closure.cmake
                DEPENDS vixen_lookdev_capture vixen_open_recorder ${CMAKE_CURRENT_LIST_DIR}/record_lookdev_closure.cmake
                COMMENT "Recording the ${_family} capture closure"
                VERBATIM)
            add_custom_target(lookdev_closure_${_family} DEPENDS "${_stamp}")
            list(APPEND _closure_stamps "${_stamp}")
            list(APPEND _closure_arguments "${_family}=${_closure_dir}/${_family}")
        endforeach()
        set(_closure_manifest "${CMAKE_BINARY_DIR}/generated/lookdev-affected-by.tsv")
        add_custom_command(OUTPUT "${_closure_manifest}"
            COMMAND closure_manifest merge --repo "${VIXEN_ROOT}/.." --build "${CMAKE_BINARY_DIR}"
                --exe application/main/vixen_lookdev_capture --out "${_closure_manifest}"
                --detail "${_closure_dir}/closure-detail.tsv" ${_closure_arguments}
            DEPENDS closure_manifest ${_closure_stamps}
            COMMENT "Merging the look-dev capture closures into lookdev-affected-by.tsv"
            VERBATIM)
        add_custom_target(lookdev_affected_manifest DEPENDS "${_closure_manifest}")
    endif()

    # T-4922: a host-level shadow diagnostic override (VIXEN_SHADOW_CONFIG_*) would reach both the before and
    # after captures of every case and mask a renderer change. Every capture case clears them explicitly; the
    # isolation cases name them in their own modification list (unset, then their one override) and are skipped.
    get_property(_lookdev_all_tests DIRECTORY PROPERTY TESTS)
    foreach(_test IN LISTS _lookdev_all_tests)
        if(NOT _test MATCHES "^Application\\.(LookdevCapture|ReconstructionInputs|ExposureTonemapParity)\\.")
            continue()
        endif()
        get_test_property("${_test}" ENVIRONMENT_MODIFICATION _test_environment_modification)
        if("${_test_environment_modification}" MATCHES "VIXEN_SHADOW_CONFIG_BIAS_EPSILON")
            continue()
        endif()
        set_property(TEST "${_test}" APPEND PROPERTY ENVIRONMENT_MODIFICATION
            "VIXEN_SHADOW_CONFIG_BIAS_EPSILON=unset:")
    endforeach()
endif()
