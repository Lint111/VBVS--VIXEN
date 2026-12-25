cmake_minimum_required(VERSION 3.21)

# A compiled recipe document whose text the configuration no longer names is never built again. It must not stay in the
# build tree: a test that opens it would pass on a document nobody produced.
if(NOT DEFINED VIXEN_RECIPE_DOCUMENTS_TEST_ROOT)
    message(FATAL_ERROR "VIXEN_RECIPE_DOCUMENTS_TEST_ROOT must be a scratch directory inside the caller's build tree")
endif()
get_filename_component(vixen_root "${CMAKE_CURRENT_LIST_DIR}/../.." ABSOLUTE)
set(source "${VIXEN_RECIPE_DOCUMENTS_TEST_ROOT}/source")
set(build "${VIXEN_RECIPE_DOCUMENTS_TEST_ROOT}/build")
set(undertow "${VIXEN_RECIPE_DOCUMENTS_TEST_ROOT}/undertow")
set(boulder "${undertow}/modpacks/_templates/render_recipe/boulder.vxdt")
file(REMOVE_RECURSE "${VIXEN_RECIPE_DOCUMENTS_TEST_ROOT}")
file(WRITE "${source}/CMakeLists.txt"
    "cmake_minimum_required(VERSION 3.21)\nproject(recipe_documents NONE)\n"
    "set(VIXEN_ROOT \"${vixen_root}\")\nset(VIXEN_BINARIES_DIR \"\${CMAKE_BINARY_DIR}/binaries\")\n"
    "include(\"${vixen_root}/cmake/VixenRecipeText.cmake\")\n")
file(WRITE "${undertow}/core/content/core/recipes/asteroid.vxdt" "")
file(WRITE "${boulder}" "")

function(expect_documents what undertow_root)
    set(ENV{UNDERTOW_ROOT} "${undertow_root}")
    execute_process(COMMAND "${CMAKE_COMMAND}" -S "${source}" -B "${build}"
            -G "${VIXEN_RECIPE_DOCUMENTS_TEST_GENERATOR}" "-DCMAKE_MAKE_PROGRAM=${VIXEN_RECIPE_DOCUMENTS_TEST_MAKE_PROGRAM}"
        RESULT_VARIABLE result OUTPUT_VARIABLE output ERROR_VARIABLE output)
    if(NOT result EQUAL 0)
        message(FATAL_ERROR "${what}: configure failed\n${output}")
    endif()
    file(GLOB documents RELATIVE "${build}/recipe-documents" "${build}/recipe-documents/*")
    list(SORT documents)
    if(NOT "${documents}" STREQUAL "${ARGN}")
        message(FATAL_ERROR "${what}: the build tree has [${documents}], expected [${ARGN}]")
    endif()
endfunction()

expect_documents("a new build tree" "${undertow}")
foreach(name asteroid boulder rivet_plate-editor sample_tri_layer)
    file(WRITE "${build}/recipe-documents/${name}.vxd" "")
endforeach()
expect_documents("every text is named" "${undertow}" asteroid.vxd boulder.vxd rivet_plate-editor.vxd sample_tri_layer.vxd)
file(REMOVE "${boulder}")
expect_documents("boulder.vxdt is gone" "${undertow}" asteroid.vxd rivet_plate-editor.vxd sample_tri_layer.vxd)
expect_documents("no undertow folder" "" rivet_plate-editor.vxd sample_tri_layer.vxd)
