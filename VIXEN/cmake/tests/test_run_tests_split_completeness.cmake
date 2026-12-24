# tools/run-tests-split.sh must fail and name a test that CTest listed but never reported, in each way it starts CTest:
# the cpu part, the one-job gpu part, and gpu shards with and without the queue.
if(NOT DEFINED VIXEN_SPLIT_TEST_ROOT)
    message(FATAL_ERROR "VIXEN_SPLIT_TEST_ROOT must be a scratch directory")
endif()
set(root "${VIXEN_SPLIT_TEST_ROOT}")
get_filename_component(split "${CMAKE_CURRENT_LIST_DIR}/../../../tools/run-tests-split.sh" ABSOLUTE)
file(REMOVE_RECURSE "${root}")

# Stands in for the box queue: runs what follows `--`.
file(WRITE "${root}/queue.sh" "while [ \"$1\" != -- ]; do shift; done\nshift\nexec \"$@\"\n")

# A tree with two cpu and four gpu tests. The CTest process that runs the tests (it writes results and does not only
# list) reads a tree without the test `lost`.
function(run name lost)
    set(tests "")
    foreach(test IN ITEMS cpu.one cpu.two gpu.one gpu.two gpu.three gpu.four)
        string(SUBSTRING "${test}" 0 3 class)
        string(APPEND tests "
if(NOT (runs AND \"${test}\" STREQUAL \"${lost}\"))
    add_test(${test} \"/bin/true\")
    set_tests_properties(${test} PROPERTIES LABELS \"${class};Suite\")
endif()")
    endforeach()
    file(WRITE "${root}/${name}/CTestTestfile.cmake" "
file(READ \"/proc/self/cmdline\" command_line HEX)
string(HEX \"--output-junit\" writes_results)
set(runs FALSE)
if(command_line MATCHES \"\${writes_results}\" AND NOT command_line MATCHES \"002d4e00\")
    set(runs TRUE)
endif()
${tests}
")
    execute_process(COMMAND "${CMAKE_COMMAND}" -E env "VIXEN_BOX_QUEUE_WRAPPER=${root}/queue.sh"
            bash "${split}" --build-dir "${root}/${name}" --agent split-completeness --label Suite ${ARGN}
        RESULT_VARIABLE result OUTPUT_VARIABLE text ERROR_VARIABLE text)
    file(GLOB_RECURSE logs "${root}/${name}/split-run/*.log")
    foreach(log IN LISTS logs)
        file(READ "${log}" log_text)
        string(APPEND text "\n== ${log}\n${log_text}")
    endforeach()
    if(lost STREQUAL "")
        if(NOT result EQUAL 0)
            message(FATAL_ERROR "${name}: expected a complete run to pass; exit ${result}, output:\n${text}")
        endif()
    elseif(result EQUAL 0 OR NOT text MATCHES "No result: ${lost}")
        message(FATAL_ERROR "${name}: expected the run to fail and name ${lost}; exit ${result}, output:\n${text}")
    endif()
endfunction()

run(complete "" --no-queue --gpu-jobs 2)
run(complete-queued "" --gpu-jobs 2)
run(cpu-part "cpu.two" --no-queue --gpu-jobs 1)
run(gpu-part "gpu.two" --no-queue --gpu-jobs 1)
run(gpu-shards "gpu.two" --no-queue --gpu-jobs 2)
run(gpu-shards-queued "gpu.two" --gpu-jobs 2)
message(STATUS "run-tests-split completeness: PASS")
