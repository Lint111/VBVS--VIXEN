cmake_minimum_required(VERSION 3.15...4.2 FATAL_ERROR)

add_library(VoxelDocument STATIC
    include/EditorDocumentModel.h
    include/PackRecipeSource.h
    include/ToolProcess.h
    src/EditorDocumentModel.cpp
    src/PackRecipeSource.cpp
    src/ToolProcess.cpp
)

target_compile_features(VoxelDocument PUBLIC cxx_std_23)
target_include_directories(VoxelDocument
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<INSTALL_INTERFACE:include>
)
target_link_libraries(VoxelDocument PUBLIC SVO PRIVATE nlohmann_json::nlohmann_json)
set_target_properties(VoxelDocument PROPERTIES FOLDER "Libraries")
if(WIN32)
    # A program that opens packs and starts tools must hold every file name in a narrow string.
    target_sources(VoxelDocument INTERFACE
        "$<$<STREQUAL:$<TARGET_PROPERTY:TYPE>,EXECUTABLE>:${CMAKE_CURRENT_SOURCE_DIR}/utf8-code-page.manifest>")
endif()

if(MSVC)
    target_compile_options(VoxelDocument PRIVATE /W4 /WX)
else()
    target_compile_options(VoxelDocument PRIVATE -Wall -Wextra -Werror -Wno-unused-parameter)
endif()

if(BUILD_TESTS)
    add_subdirectory(tests)
endif()
