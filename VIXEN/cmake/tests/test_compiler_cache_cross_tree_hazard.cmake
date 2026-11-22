# Hazard test of the shared Windows compiler cache, with the real compiler and the real ccache.
#
# Three checkouts under one root share one cache through the launcher environment the build uses
# (vixen_compiler_cache_launcher_env). The cache must hand a tree an object only when that tree's
# own sources and headers have the content the object was compiled from:
#   1. tree a compiles first                                        -> miss
#   2. tree b: the header differs in content only (same size, OLDER timestamp than a's header and
#      than the cached object)                                      -> must NOT get a's object
#   3. tree c: identical content at another path, newer timestamps  -> must get a's object (a cache
#      that never shares is sound and useless; that is a failure too)
#   4. tree a: its header is replaced in place by the older-dated variant (same size, timestamp
#      older than everything the cache has seen)                    -> object of the NEW content
# and no lookup may go through preprocessor mode, whose MSVC include list is the unsound one.
#
# Required: -DVIXEN_HAZARD_ROOT=<scratch dir> -DVIXEN_HAZARD_CL=<cl.exe> -DVIXEN_HAZARD_CCACHE=<ccache.exe>
# Optional: -DVIXEN_HAZARD_SLOPPINESS=<the build's VIXEN_CCACHE_SLOPPINESS>
foreach(_required VIXEN_HAZARD_ROOT VIXEN_HAZARD_CL VIXEN_HAZARD_CCACHE)
    if(NOT DEFINED ${_required} OR "${${_required}}" STREQUAL "")
        message(FATAL_ERROR "${_required} is required")
    endif()
endforeach()
get_filename_component(vixen_root "${CMAKE_CURRENT_LIST_DIR}/../.." ABSOLUTE)
include("${vixen_root}/cmake/VixenCompilerCache.cmake")

set(root "${VIXEN_HAZARD_ROOT}")
file(REMOVE_RECURSE "${root}")
file(MAKE_DIRECTORY "${root}/cache")

# The two header contents have the same byte count, so size never tells them apart.
set(value_first "hazard-value-FIRST")
set(value_other "hazard-value-OTHER")
# Written before anything else: copies of this file (file(COPY) keeps the timestamp) are older than
# every tree file and every cache entry below.
file(WRITE "${root}/variants/other/value.h" "#define VIXEN_HAZARD_VALUE \"${value_other}\"\n")
execute_process(COMMAND "${CMAKE_COMMAND}" -E sleep 2)

function(make_tree name)
    set(tree "${root}/trees/${name}")
    file(MAKE_DIRECTORY "${tree}/build/ninja-release")
    file(WRITE "${tree}/VIXEN/src/tu.cpp"
        "#include \"value.h\"\nconst char* VixenHazardValue() { return VIXEN_HAZARD_VALUE; }\n")
    if(ARGN STREQUAL "other")
        file(COPY "${root}/variants/other/value.h" DESTINATION "${tree}/VIXEN/inc")
    else()
        file(WRITE "${tree}/VIXEN/inc/value.h" "#define VIXEN_HAZARD_VALUE \"${value_first}\"\n")
    endif()
endfunction()

vixen_compiler_cache_base_dir(base "${root}/trees/a/VIXEN" "")
if(NOT base STREQUAL "${root}/trees")
    message(FATAL_ERROR "base_dir of ${root}/trees/a/VIXEN is '${base}', expected '${root}/trees'")
endif()
vixen_compiler_cache_launcher_env(launcher_env ccache "${root}/cache" "${base}" "1G" "${VIXEN_HAZARD_SLOPPINESS}")

function(read_stat name out)
    execute_process(
        COMMAND "${CMAKE_COMMAND}" -E env ${launcher_env} "${VIXEN_HAZARD_CCACHE}" --print-stats
        OUTPUT_VARIABLE _stats RESULT_VARIABLE _result ERROR_VARIABLE _error)
    if(NOT _result EQUAL 0)
        message(FATAL_ERROR "ccache --print-stats failed (${_result}): ${_error}")
    endif()
    if(_stats MATCHES "(^|\n)${name}[ \t]+([0-9]+)")
        set(${out} "${CMAKE_MATCH_2}" PARENT_SCOPE)
    else()
        set(${out} 0 PARENT_SCOPE)
    endif()
endfunction()

# Compiles <tree>'s tu.cpp the way the Ninja build does (absolute native paths, the build directory
# as the working directory, /showIncludes) and reports whether the cache answered and which value
# the object carries.
function(compile_tree name out_hit out_value)
    set(tree "${root}/trees/${name}")
    file(TO_NATIVE_PATH "${tree}/VIXEN/inc" _include)
    file(TO_NATIVE_PATH "${tree}/VIXEN/src/tu.cpp" _source)
    file(TO_NATIVE_PATH "${tree}/build/ninja-release/tu.obj" _object)
    file(REMOVE "${tree}/build/ninja-release/tu.obj")
    read_stat(direct_cache_hit _hits_before)
    execute_process(
        COMMAND "${CMAKE_COMMAND}" -E env ${launcher_env} "${VIXEN_HAZARD_CCACHE}" "${VIXEN_HAZARD_CL}"
                /nologo /TP /c /showIncludes "-I${_include}" "/Fo${_object}" "${_source}"
        WORKING_DIRECTORY "${tree}/build/ninja-release"
        OUTPUT_VARIABLE _output ERROR_VARIABLE _error RESULT_VARIABLE _result)
    if(NOT _result EQUAL 0 OR NOT EXISTS "${tree}/build/ninja-release/tu.obj")
        message(FATAL_ERROR "tree ${name}: compile failed (${_result})\n${_output}\n${_error}")
    endif()
    read_stat(direct_cache_hit _hits_after)
    math(EXPR _hit "${_hits_after} - ${_hits_before}")
    file(STRINGS "${tree}/build/ninja-release/tu.obj" _values REGEX "hazard-value-[A-Z]+")
    string(REGEX MATCHALL "hazard-value-[A-Z]+" _values "${_values}")
    list(REMOVE_DUPLICATES _values)
    set(${out_hit} "${_hit}" PARENT_SCOPE)
    set(${out_value} "${_values}" PARENT_SCOPE)
endfunction()

function(expect what actual expected)
    if(NOT "${actual}" STREQUAL "${expected}")
        message(FATAL_ERROR "${what}: expected '${expected}', got '${actual}'")
    endif()
endfunction()

make_tree(a)
make_tree(b other)
make_tree(c)

compile_tree(a hit value)
expect("1. tree a, first compile: cache hits" "${hit}" 0)
expect("1. tree a, first compile: object value" "${value}" "${value_first}")

compile_tree(b hit value)
expect("2. tree b, header changed (same size, older timestamp): object value" "${value}" "${value_other}")
expect("2. tree b, header changed (same size, older timestamp): cache hits" "${hit}" 0)

compile_tree(c hit value)
expect("3. tree c, identical content at another path: object value" "${value}" "${value_first}")
expect("3. tree c, identical content at another path: cache hits (the cache must share across trees)" "${hit}" 1)

file(REMOVE "${root}/trees/a/VIXEN/inc/value.h")
file(COPY "${root}/variants/other/value.h" DESTINATION "${root}/trees/a/VIXEN/inc")
compile_tree(a hit value)
expect("4. tree a, header replaced in place by an older-dated file of the same size: object value"
    "${value}" "${value_other}")

read_stat(preprocessed_cache_hit preprocessed_hits)
read_stat(preprocessed_cache_miss preprocessed_misses)
expect("preprocessor-mode hits (depend mode must answer every lookup)" "${preprocessed_hits}" 0)
expect("preprocessor-mode misses (depend mode must answer every lookup)" "${preprocessed_misses}" 0)
read_stat(direct_cache_miss direct_misses)
expect("direct-mode misses (trees a and b compiled once each)" "${direct_misses}" 2)

file(REMOVE_RECURSE "${root}")
message(STATUS "compiler cache cross-tree hazard: sound (4 cases)")
