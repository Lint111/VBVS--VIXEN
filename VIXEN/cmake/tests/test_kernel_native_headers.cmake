# A new kernel pin whose native headers did not change must leave what the header target gives to compile commands and
# every header timestamp alone; otherwise each pin recompiles all of RenderGraph. A changed or removed header must still
# reach the build. The project enables no language, so the test needs no compiler environment, which a Windows test run
# does not have.
if(NOT DEFINED VIXEN_NATIVE_HEADERS_TEST_ROOT)
    message(FATAL_ERROR "VIXEN_NATIVE_HEADERS_TEST_ROOT must be a scratch directory")
endif()
set(root "${VIXEN_NATIVE_HEADERS_TEST_ROOT}")
get_filename_component(module "${CMAKE_CURRENT_LIST_DIR}/../VixenKernelSnapshot.cmake" ABSOLUTE)
file(REMOVE_RECURSE "${root}")

function(write_snapshot sha types record)
    file(WRITE "${root}/sources/yeroket-${sha}/Native/yeroket/settings_types.h" "${types}")
    if(record)
        file(WRITE "${root}/sources/yeroket-${sha}/Native/yeroket/settings_record.h" "${record}")
    endif()
endfunction()
write_snapshot(aaaa "// types\n" "// record\n")
write_snapshot(bbbb "// types\n" "// record\n")
write_snapshot(cccc "// types, changed\n" "")

file(WRITE "${root}/project/CMakeLists.txt" "cmake_minimum_required(VERSION 3.24)
project(kernel_native_headers LANGUAGES NONE)
include(\"${module}\")
vixen_add_kernel_native_headers(kernel_native_headers \"${root}/sources/yeroket-\${KERNEL_SHA}/Native\")
file(GENERATE OUTPUT include-dir CONTENT \"$<TARGET_PROPERTY:kernel_native_headers,INTERFACE_INCLUDE_DIRECTORIES>\")
file(GENERATE OUTPUT usage CONTENT \"$<TARGET_PROPERTY:kernel_native_headers,INTERFACE_INCLUDE_DIRECTORIES>
$<TARGET_PROPERTY:kernel_native_headers,INTERFACE_SYSTEM_INCLUDE_DIRECTORIES>
$<TARGET_PROPERTY:kernel_native_headers,INTERFACE_COMPILE_DEFINITIONS>
$<TARGET_PROPERTY:kernel_native_headers,INTERFACE_COMPILE_OPTIONS>\")
")

function(configure sha)
    execute_process(COMMAND "${CMAKE_COMMAND}" -G "${VIXEN_NATIVE_HEADERS_TEST_GENERATOR}" -S "${root}/project" -B "${root}/build"
            "-DCMAKE_MAKE_PROGRAM=${VIXEN_NATIVE_HEADERS_TEST_MAKE_PROGRAM}" "-DKERNEL_SHA=${sha}" "-DVIXEN_KERNEL_CACHE_DIR=${root}/cache"
        RESULT_VARIABLE result OUTPUT_VARIABLE output ERROR_VARIABLE output)
    if(NOT result EQUAL 0)
        message(FATAL_ERROR "configure with ${sha} failed: ${output}")
    endif()
    file(READ "${root}/build/usage" usage)
    file(READ "${root}/build/include-dir" include_dir)
    file(TIMESTAMP "${include_dir}/yeroket/settings_types.h" stamp "%s")
    set(usage "${usage}" PARENT_SCOPE)
    set(include_dir "${include_dir}" PARENT_SCOPE)
    set(stamp "${stamp}" PARENT_SCOPE)
endfunction()

configure(aaaa)
set(first_usage "${usage}")
set(first_stamp "${stamp}")
execute_process(COMMAND "${CMAKE_COMMAND}" -E sleep 1.1)
file(TOUCH "${root}/sources/yeroket-bbbb/Native/yeroket/settings_types.h")

configure(bbbb)
if(NOT usage STREQUAL first_usage)
    message(FATAL_ERROR "the kernel sha changed what compile commands get although no header changed: ${usage}")
endif()
if(NOT stamp STREQUAL first_stamp)
    message(FATAL_ERROR "the kernel sha changed the timestamp of an unchanged header")
endif()
message(STATUS "PASS unchanged headers keep the include directory and timestamps")

configure(cccc)
file(READ "${include_dir}/yeroket/settings_types.h" types)
if(NOT types STREQUAL "// types, changed\n")
    message(FATAL_ERROR "a changed header did not reach the include directory: ${types}")
endif()
if(EXISTS "${include_dir}/yeroket/settings_record.h")
    message(FATAL_ERROR "a header the kernel removed is still in the include directory")
endif()
message(STATUS "PASS changed and removed headers reach the include directory")
