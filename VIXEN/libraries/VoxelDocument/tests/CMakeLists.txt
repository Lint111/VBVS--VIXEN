add_executable(test_editor_document_model_preview
    test_editor_document_model_preview.cpp
)
target_compile_features(test_editor_document_model_preview PRIVATE cxx_std_23)
target_link_libraries(test_editor_document_model_preview PRIVATE VoxelDocument AppFlow GTest::gtest_main)
file(MAKE_DIRECTORY "${CMAKE_BINARY_DIR}/VoxelDocument-tests")
file(TO_CMAKE_PATH "$ENV{UNDERTOW_ROOT}" _vixen_undertow_root)
# The undertow folder somebody named. A folder that VIXEN only found beside itself can be of any age, so it promises nothing.
set(_vixen_named_undertow_root "${_vixen_undertow_root}")
if(DEFINED _undertow_root_derived)
    set(_vixen_named_undertow_root "")
endif()
target_compile_definitions(test_editor_document_model_preview PRIVATE
    VXD_GOLDEN_PATH="${VIXEN_RECIPE_DOCUMENT_DIR}/sample_tri_layer.vxd"
    VXD_RIVET_PLAN_PATH="${VIXEN_RECIPE_DOCUMENT_DIR}/rivet_plate-editor.vxd"
    VXD_ASTEROID_PATH="${VIXEN_RECIPE_DOCUMENT_DIR}/asteroid.vxd"
    VXD_BOULDER_PATH="${VIXEN_RECIPE_DOCUMENT_DIR}/boulder.vxd"
    VXD_NAMED_UNDERTOW_ROOT="${_vixen_named_undertow_root}"
    UNDERTOW_CONTENT_IDS_PATH="${_vixen_undertow_root}/core/content/content-ids.g.json"
    UNDERTOW_CORE_MATERIALS_PATH="${_vixen_undertow_root}/core/content/core/materials.utdl"
    VXD_TEST_TEMP_DIR="${CMAKE_BINARY_DIR}/VoxelDocument-tests"
)
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    target_compile_definitions(test_editor_document_model_preview PRIVATE VIXEN_LINUX_EVIDENCE_FIXTURE=1)
endif()
add_dependencies(test_editor_document_model_preview vixen_recipe_documents)
set_target_properties(test_editor_document_model_preview PROPERTIES FOLDER "Tests/VoxelDocument Tests")

# This CPU-only module test deliberately uses ordinary GoogleTest discovery so CTest does not
# attach the RenderGraph suite's Vulkan loader environment.
vixen_gtest_discover_tests(VoxelDocument test_editor_document_model_preview)
add_executable(test_pack_recipe_source
    test_pack_recipe_source.cpp
)
target_compile_features(test_pack_recipe_source PRIVATE cxx_std_23)
target_link_libraries(test_pack_recipe_source PRIVATE VoxelDocument GTest::gtest_main)
target_compile_definitions(test_pack_recipe_source PRIVATE
    CMAKE_PROGRAM_PATH="${CMAKE_COMMAND}"
    RECIPE_TOOL_PATH="${VIXEN_RECIPE_TOOL}"
    RECIPE_TEXT_PATH="${VIXEN_ROOT}/BuiltAssets/documents/sample_tri_layer.vxdt"
    VXD_TEST_TEMP_DIR="${CMAKE_BINARY_DIR}/VoxelDocument-tests"
)
add_dependencies(test_pack_recipe_source vixen_recipe_tool)
set_target_properties(test_pack_recipe_source PROPERTIES FOLDER "Tests/VoxelDocument Tests")
vixen_gtest_discover_tests(VoxelDocument test_pack_recipe_source)
vixen_schedule_runtime_dlls_for_current_directory()
