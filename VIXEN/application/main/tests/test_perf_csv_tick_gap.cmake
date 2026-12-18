# Offline unit test for the between-tick perf.csv columns (sn-tickgap1). Same link shape as test_app_run_tick.
if(NOT BUILD_TESTS)
    return()
endif()

if(TARGET VixenApp AND TARGET GTest::gtest_main)
    add_executable(test_perf_csv_tick_gap ${CMAKE_CURRENT_LIST_DIR}/test_perf_csv_tick_gap.cpp)
    vixen_whole_archive_link_vixen_app(test_perf_csv_tick_gap PRIVATE)
    target_link_libraries(test_perf_csv_tick_gap PRIVATE GTest::gtest_main)
    set_target_properties(test_perf_csv_tick_gap PROPERTIES FOLDER "Tests/Application")
    vixen_gtest_discover_tests(Application test_perf_csv_tick_gap)
    message(STATUS "[Application Tests] Added: test_perf_csv_tick_gap (perf.csv between-tick columns, offline)")
endif()
