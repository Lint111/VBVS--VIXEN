cmake_minimum_required(VERSION 3.15)
project(LoggerTests)

# Include GoogleTest utilities (for gtest_discover_tests)
include(GoogleTest)

add_executable(test_logger_basic test_logger_basic.cpp)
target_include_directories(test_logger_basic PRIVATE
    ${VIXEN_ROOT}/application/main/include
)
if(TARGET Logger)
    target_link_libraries(test_logger_basic PRIVATE GTest::gtest_main Logger)
else()
    target_link_libraries(test_logger_basic PRIVATE GTest::gtest_main)
endif()

# Visual Studio solution folder organization
set_target_properties(test_logger_basic PROPERTIES FOLDER "Tests/Logger Tests")

vixen_gtest_discover_tests(logger test_logger_basic)

# R889.1 consumer contract: VIXEN_LOG_OUTPUT is part of the ABI (ILoggable is empty when output is
# compiled out). The test lives in its own directory, which drops the definitions inherited from
# VIXEN's directory scope, so it compiles exactly like an external consumer of the Logger target.
if(TARGET Logger AND DEFINED VIXEN_LOG_OUTPUT)
    add_subdirectory(consumer_contract)
endif()
