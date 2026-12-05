# A translation unit outside VIXEN's directories (KFR, an undertow host, an installed-package user)
# sees only the usage requirements of the targets it links, never VIXEN's add_compile_definitions.
# Clearing this directory's inherited definitions reproduces that view for the test below.
set_property(DIRECTORY PROPERTY COMPILE_DEFINITIONS "")

if(VIXEN_LOG_OUTPUT)
    set(_logger_contract_log_output 1)
else()
    set(_logger_contract_log_output 0)
endif()

add_executable(test_logger_consumer_contract test_logger_consumer_contract.cpp)
target_compile_definitions(test_logger_consumer_contract PRIVATE
    VIXEN_LOG_OUTPUT_CONFIGURED=${_logger_contract_log_output})
target_link_libraries(test_logger_consumer_contract PRIVATE GTest::gtest_main Logger)
set_target_properties(test_logger_consumer_contract PROPERTIES FOLDER "Tests/Logger Tests")
vixen_gtest_discover_tests(logger test_logger_consumer_contract)
