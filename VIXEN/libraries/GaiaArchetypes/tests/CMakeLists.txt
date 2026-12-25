# GaiaArchetypes Tests

add_executable(test_gaia_archetypes
    test_archetype_builder.cpp
    test_relationship_observer.cpp
    test_voxel_volume_archetype.cpp
)

target_link_libraries(test_gaia_archetypes
    PRIVATE
        GaiaArchetypes
        GTest::gtest_main
)

# Organize in Tests folder
set_target_properties(test_gaia_archetypes PROPERTIES FOLDER "Tests")

include(GoogleTest)
vixen_gtest_discover_tests(GaiaArchetypes test_gaia_archetypes)

# RmlUi and Gaia in one program. The Gaia file comes first and is compiled without optimisation, so that the program
# takes the functions both libraries define from Gaia, as the launcher does.
add_executable(test_rmlui_beside_gaia
    test_rmlui_robin_hood_gaia_side.cpp
    test_rmlui_beside_gaia.cpp
)
set_source_files_properties(test_rmlui_robin_hood_gaia_side.cpp PROPERTIES
    COMPILE_OPTIONS "$<IF:$<CXX_COMPILER_ID:MSVC>,/Od,-O0>")
target_link_libraries(test_rmlui_beside_gaia PRIVATE gaia rmlui_core GTest::gtest_main)
set_target_properties(test_rmlui_beside_gaia PROPERTIES FOLDER "Tests")
vixen_gtest_discover_tests(GaiaArchetypes test_rmlui_beside_gaia)
vixen_schedule_runtime_dlls_for_current_directory()
