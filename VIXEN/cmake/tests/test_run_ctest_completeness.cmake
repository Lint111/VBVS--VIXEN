# A test run must fail and name every enabled test that CTest listed but never reported, and CTest must not be handed
# disabled tests: with a jobserver in the environment a disabled test can make CTest forget a waiting one.
if(NOT DEFINED VIXEN_RUN_CTEST_TEST_ROOT)
    message(FATAL_ERROR "VIXEN_RUN_CTEST_TEST_ROOT must be a scratch directory")
endif()
set(root "${VIXEN_RUN_CTEST_TEST_ROOT}")
get_filename_component(runner "${CMAKE_CURRENT_LIST_DIR}/../VixenRunCTest.cmake" ABSOLUTE)
file(REMOVE_RECURSE "${root}")

# The tree of case `name`: ok1, one with an awkward name and a disabled one, plus whatever `extra` registers.
function(run name extra out_result out_text)
    file(WRITE "${root}/${name}/CTestTestfile.cmake" "
add_test(ok1 \"${CMAKE_COMMAND}\" -E true)
add_test([==[══ odd <name> & \"quotes\" [1]:  PASSED (x)]==] \"${CMAKE_COMMAND}\" -E true)
add_test(switched.off \"${CMAKE_COMMAND}\" -E true)
set_tests_properties(switched.off PROPERTIES DISABLED TRUE)
${extra}")
    execute_process(COMMAND "${CMAKE_COMMAND}" -P "${runner}" -- --test-dir "${root}/${name}" --parallel 2 ${ARGN}
        RESULT_VARIABLE result OUTPUT_VARIABLE text ERROR_VARIABLE text)
    set(${out_result} "${result}" PARENT_SCOPE)
    set(${out_text} "${text}" PARENT_SCOPE)
endfunction()

function(expect condition_text)
    if(NOT (${ARGN}))
        message(FATAL_ERROR "expected ${condition_text}; exit ${result}, output:\n${text}")
    endif()
endfunction()

run(complete "" result text)
expect("a complete run to pass" result EQUAL 0)
expect("every enabled test to be counted" text MATCHES "all 2 enabled tests have a result")
expect("the disabled test to be printed" text MATCHES "Not run \\(disabled\\): switched.off")
expect("the disabled test to be kept from CTest" text MATCHES "0 tests failed out of 2")
file(READ "${root}/complete/Testing/vixen-run-ctest.junit.xml" junit)
expect("the disabled test to be kept from CTest's results" NOT junit MATCHES "switched.off")

# CTest reads this file once to list the tests and once to run them; the second reading leaves one test out.
run(lost "
if(EXISTS \"${root}/lost/listed\")
else()
    file(WRITE \"${root}/lost/listed\" \"\")
    add_test(never.started \"${CMAKE_COMMAND}\" -E true)
endif()
" result text)
expect("a run that lost a test to fail" NOT result EQUAL 0)
expect("the lost test to be named" text MATCHES "No result: never.started")

# CTest takes a disabled fixture setup back when a selected test needs it, so a test can still be lost next to it.
run(fixture "
add_test(setup.off \"${CMAKE_COMMAND}\" -E true)
set_tests_properties(setup.off PROPERTIES DISABLED TRUE FIXTURES_SETUP shared)
add_test(needs.setup \"${CMAKE_COMMAND}\" -E true)
set_tests_properties(needs.setup PROPERTIES FIXTURES_REQUIRED shared)
if(EXISTS \"${root}/fixture/listed\")
else()
    file(WRITE \"${root}/fixture/listed\" \"\")
    add_test(never.started \"${CMAKE_COMMAND}\" -E true)
endif()
" result text)
expect("CTest to take the disabled setup back" text MATCHES "setup.off [.]*[*]*Not Run \\(Disabled\\)")
expect("a run that lost a test beside a disabled setup to fail" NOT result EQUAL 0)
expect("the test lost beside a disabled setup to be named" text MATCHES "No result: never.started")

run(failing "add_test(broken \"${CMAKE_COMMAND}\" -E false)\n" result text)
expect("CTest's own exit code to be kept" result EQUAL 8)
expect("no lost test to be claimed" NOT text MATCHES "No result:")

run(selected "add_test(broken \"${CMAKE_COMMAND}\" -E false)\n" result text -R "^ok1$" --output-junit "${root}/chosen.xml")
expect("the caller's selection to be used" result EQUAL 0)
expect("the caller's result file to be written" EXISTS "${root}/chosen.xml")
# Two runs with their own result files may use one tree at the same time (the parts of tools/run-tests-split.sh do).
file(GLOB_RECURSE shared "${root}/selected/Testing/vixen-run-ctest*")
expect("no list in the tree that a second run would overwrite, found: ${shared}" NOT shared)

run(stopped "add_test(broken \"${CMAKE_COMMAND}\" -E false)
add_test(after \"${CMAKE_COMMAND}\" -E true)
set_tests_properties(after PROPERTIES DEPENDS broken)
" result text --stop-on-failure)
expect("a run that was told to stop to keep CTest's exit code" result EQUAL 8)
message(STATUS "VixenRunCTest completeness: PASS")
