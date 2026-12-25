# Recipe texts (.vxdt) and the program that compiles them.
#
# Recipes are authored as text. The kernel's `yeroket-recipe` (Recipe~ of the pinned Yeroket kernel) compiles a text to
# the document (.vxd) that C++ loads, and writes an edited document back as text. The editor finds the program beside its
# executable (PackRecipeSource::InstalledTool). The commands live in codegen/CMakeLists.txt, next to the kernel pin; this
# file only names the outputs, so targets configured before codegen can refer to them.
include_guard(GLOBAL)

set(VIXEN_RECIPE_TOOL_DIR "${VIXEN_BINARIES_DIR}/recipe-tool")
set(VIXEN_RECIPE_TOOL "${VIXEN_RECIPE_TOOL_DIR}/yeroket-recipe${CMAKE_EXECUTABLE_SUFFIX}")
set(VIXEN_RECIPE_DOCUMENT_DIR "${CMAKE_BINARY_DIR}/recipe-documents")

set(VIXEN_RECIPE_TEXTS
    "${VIXEN_ROOT}/BuiltAssets/documents/sample_tri_layer.vxdt"
    "${VIXEN_ROOT}/libraries/VoxelDocument/tests/fixtures/rivet_plate-editor.vxdt")
# Two of undertow's recipes are test inputs where its checkout is known. Their test skips without them, and fails when UNDERTOW_ROOT named the checkout.
if(NOT "$ENV{UNDERTOW_ROOT}" STREQUAL "")
    file(TO_CMAKE_PATH "$ENV{UNDERTOW_ROOT}" _vixen_recipe_undertow)
    foreach(_text core/content/core/recipes/asteroid.vxdt modpacks/_templates/render_recipe/boulder.vxdt)
        if(EXISTS "${_vixen_recipe_undertow}/${_text}")
            list(APPEND VIXEN_RECIPE_TEXTS "${_vixen_recipe_undertow}/${_text}")
        endif()
    endforeach()
endif()

# A document of an earlier configuration whose text is not in the list is never built again; a test must not find it.
file(GLOB _vixen_stale_documents "${VIXEN_RECIPE_DOCUMENT_DIR}/*.vxd")
foreach(_text IN LISTS VIXEN_RECIPE_TEXTS)
    get_filename_component(_name "${_text}" NAME_WE)
    list(REMOVE_ITEM _vixen_stale_documents "${VIXEN_RECIPE_DOCUMENT_DIR}/${_name}.vxd")
endforeach()
if(_vixen_stale_documents)
    message(STATUS "[recipe-text] removing documents without a text: ${_vixen_stale_documents}")
    file(REMOVE ${_vixen_stale_documents})
endif()

if(NOT TARGET vixen_recipe_tool)
    add_custom_target(vixen_recipe_tool)
    add_custom_target(vixen_recipe_documents)
    set_target_properties(vixen_recipe_tool vixen_recipe_documents PROPERTIES FOLDER "Codegen")
endif()

# vixen_recipe_document(<out> <name>) : the compiled document of a text in VIXEN_RECIPE_TEXTS. A target that opens it
# depends on vixen_recipe_documents.
function(vixen_recipe_document out_var name)
    set(${out_var} "${VIXEN_RECIPE_DOCUMENT_DIR}/${name}.vxd" PARENT_SCOPE)
endfunction()
