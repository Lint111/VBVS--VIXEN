# On a translated device (WSL's Dozen) the launcher of a GPU test program starts one GPU case only, the smoke case.
# Cases of the same program that need no GPU must still run, and must run guarded: the witness layer stops a test
# with VIXEN_TEST_CLASS=cpu at its first Vulkan call.
cmake_minimum_required(VERSION 3.28)

get_filename_component(_cmake_dir "${CMAKE_CURRENT_LIST_DIR}/.." ABSOLUTE)
if(NOT DEFINED VIXEN_LAUNCHER_TEST_ROOT)
    message(FATAL_ERROR "VIXEN_LAUNCHER_TEST_ROOT must name a scratch directory")
endif()
file(REMOVE_RECURSE "${VIXEN_LAUNCHER_TEST_ROOT}")
file(MAKE_DIRECTORY "${VIXEN_LAUNCHER_TEST_ROOT}/ran")
file(WRITE "${VIXEN_LAUNCHER_TEST_ROOT}/case.cmake"
    "file(WRITE \"${VIXEN_LAUNCHER_TEST_ROOT}/ran/\${CASE}\" \"\$ENV{VIXEN_TEST_CLASS}\")\n")
file(WRITE "${VIXEN_LAUNCHER_TEST_ROOT}/manifest.tsv" "Measured.Cpu\tcpu\tmeasured\tfingerprint\tno GPU action\n")

# The load file of three programs that link Vulkan: one names its GPU cases (GPU_TESTS), one is GPU as a whole, and
# one is GPU as a whole with a case that was measured to need no GPU.
set(_load "")
foreach(_program IN ITEMS
        "mixed|OFF|^Mixed\\.Gpu|Mixed.Cpu;Mixed.GpuSmoke;Mixed.GpuOther|Mixed.GpuSmoke"
        "whole|ON||Whole.Smoke;Whole.Other|Whole.Smoke"
        "measured|ON||Measured.Smoke;Measured.Cpu|Measured.Smoke")
    string(REPLACE ";" "," _program "${_program}")
    string(REPLACE "|" ";" _fields "${_program}")
    list(GET _fields 0 _target)
    list(GET _fields 1 _declared)
    list(GET _fields 2 _pattern)
    list(GET _fields 3 _cases)
    list(GET _fields 4 _smoke)
    string(REPLACE "," ";" _cases "${_cases}")
    foreach(_case IN LISTS _cases)
        string(APPEND _load
            "add_test(${_case} \"${CMAKE_COMMAND}\" -P \"${_cmake_dir}/VixenGpuTestLauncher.cmake\" -- \"${CMAKE_COMMAND}\" \"-DCASE=${_case}\" -P \"${VIXEN_LAUNCHER_TEST_ROOT}/case.cmake\")\n"
            "set_tests_properties(${_case} PROPERTIES SKIP_RETURN_CODE 77)\n")
    endforeach()
    string(APPEND _load
        "set(_vixen_policy_gpu_smoke_tests ${_smoke})\n"
        "set(VIXEN_CLASS_TARGET ${_target})\nset(VIXEN_CLASS_SUITE Suite)\nset(VIXEN_CLASS_LINK gpu)\n"
        "set(VIXEN_CLASS_FINGERPRINT fingerprint)\nset(VIXEN_CLASS_TESTS \"${_cases}\")\n"
        "set(VIXEN_CLASS_MANIFEST [==[${VIXEN_LAUNCHER_TEST_ROOT}/manifest.tsv]==])\n"
        "set(VIXEN_CLASS_DECLARED_GPU ${_declared})\nset(VIXEN_CLASS_DECLARED_GPU_PATTERNS [==[${_pattern}]==])\n"
        "include([==[${_cmake_dir}/VixenTestClassApply.cmake]==])\n")
endforeach()
file(WRITE "${VIXEN_LAUNCHER_TEST_ROOT}/CTestTestfile.cmake" "${_load}")

execute_process(
    COMMAND "${CMAKE_COMMAND}" -E env --unset=VIXEN_GPU_TEST_SMOKE --unset=VIXEN_TEST_CLASS
            VIXEN_TEST_DEVICE_CLASS=translated
            "${CMAKE_CTEST_COMMAND}" --test-dir "${VIXEN_LAUNCHER_TEST_ROOT}" -V
    RESULT_VARIABLE _status OUTPUT_VARIABLE _output ERROR_VARIABLE _output)

# What each case saw as its class, or "skipped" when the launcher did not start it.
set(_failures "")
foreach(_expected IN ITEMS
        "Mixed.Cpu|cpu" "Mixed.GpuSmoke|gpu" "Mixed.GpuOther|skipped"
        "Whole.Smoke|gpu" "Whole.Other|skipped"
        "Measured.Smoke|gpu" "Measured.Cpu|cpu")
    string(REPLACE "|" ";" _fields "${_expected}")
    list(GET _fields 0 _case)
    list(GET _fields 1 _class)
    set(_actual skipped)
    if(EXISTS "${VIXEN_LAUNCHER_TEST_ROOT}/ran/${_case}")
        file(READ "${VIXEN_LAUNCHER_TEST_ROOT}/ran/${_case}" _actual)
    endif()
    if(NOT _actual STREQUAL _class)
        string(APPEND _failures "\n  ${_case}: ${_actual}, expected ${_class}")
    endif()
endforeach()
if(_failures OR NOT _status EQUAL 0)
    message(FATAL_ERROR "wrong cases started on a translated device (ctest exit ${_status}):${_failures}\n${_output}")
endif()

# The class label selects the Windows suites; the guard must not move a case between them.
execute_process(COMMAND "${CMAKE_CTEST_COMMAND}" --test-dir "${VIXEN_LAUNCHER_TEST_ROOT}" -N -L "^gpu$"
    OUTPUT_VARIABLE _gpu_list)
if(NOT _gpu_list MATCHES "Mixed\\.Cpu" OR _gpu_list MATCHES "Measured\\.Cpu")
    message(FATAL_ERROR "the class labels changed:\n${_gpu_list}")
endif()
message(STATUS "Cases that need no GPU run on a translated device; only the smoke case of a program uses the GPU")
