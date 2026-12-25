cmake_minimum_required(VERSION 3.15)
project(SVOTests)

# Include Google Test helpers (provided by FetchContent in the top-level CMake)
include(GoogleTest)

function(enable_recipe_strict_fp target_name)
    if(MSVC)
        target_compile_options(${target_name} PRIVATE /fp:strict)
    else()
        target_compile_options(${target_name} PRIVATE
            -fno-fast-math -ffp-contract=off)
    endif()
endfunction()

# ===========================================================================
# Basic SVO Builder Tests
# ===========================================================================
# Tests mesh-based octree construction, triangle filtering, SAT

add_executable(test_svo_builder
    test_svo_builder.cpp
)

if(TARGET SVO)
    target_link_libraries(test_svo_builder PRIVATE GTest::gtest_main SVO)
else()
    target_link_libraries(test_svo_builder PRIVATE GTest::gtest_main)
endif()

# Visual Studio solution folder organization
set_target_properties(test_svo_builder PROPERTIES FOLDER "Tests/SVO Tests")

vixen_gtest_discover_tests(SVO test_svo_builder)

# ===========================================================================
# Voxel Injection Tests
# ===========================================================================
# Tests voxel-based octree construction, procedural samplers

add_executable(test_voxel_injection
    test_voxel_injection.cpp
)

if(TARGET SVO)
    target_link_libraries(test_voxel_injection PRIVATE GTest::gtest_main SVO GaiaVoxelWorld)
else()
    target_link_libraries(test_voxel_injection PRIVATE GTest::gtest_main)
endif()
enable_recipe_strict_fp(test_voxel_injection)

set_target_properties(test_voxel_injection PROPERTIES FOLDER "Tests/SVO Tests")

vixen_gtest_discover_tests(SVO test_voxel_injection)

add_executable(test_bulk_materialization_dispatch
    test_bulk_materialization_dispatch.cpp
)
target_link_libraries(test_bulk_materialization_dispatch PRIVATE GTest::gtest_main SVO GaiaVoxelWorld)
set_target_properties(test_bulk_materialization_dispatch PROPERTIES FOLDER "Tests/SVO Tests")

vixen_gtest_discover_tests(SVO test_bulk_materialization_dispatch)

# ===========================================================================
# Data Structures Tests
# ===========================================================================
# Tests ChildDescriptor, Contour encoding/decoding, attributes

add_executable(test_svo_types
    test_svo_types.cpp
)

if(TARGET SVO)
    target_link_libraries(test_svo_types PRIVATE GTest::gtest_main SVO)
else()
    target_link_libraries(test_svo_types PRIVATE GTest::gtest_main)
endif()

set_target_properties(test_svo_types PROPERTIES FOLDER "Tests/SVO Tests")

vixen_gtest_discover_tests(SVO test_svo_types)

add_executable(test_sdf_recipes
    test_sdf_recipes.cpp
)
if(TARGET SVO)
    target_link_libraries(test_sdf_recipes PRIVATE GTest::gtest_main SVO)
else()
    target_link_libraries(test_sdf_recipes PRIVATE GTest::gtest_main)
endif()
vixen_gtest_discover_tests(SVO test_sdf_recipes)

add_executable(test_lod_ladder
    test_lod_ladder.cpp
)
if(TARGET SVO)
    target_link_libraries(test_lod_ladder PRIVATE GTest::gtest_main SVO)
else()
    target_link_libraries(test_lod_ladder PRIVATE GTest::gtest_main)
endif()
set_target_properties(test_lod_ladder PROPERTIES FOLDER "Tests/SVO Tests")
vixen_gtest_discover_tests(SVO test_lod_ladder)

# ===========================================================================
# BodyFootprintRegime Tests — body-scale classifier and LOD integration
# ===========================================================================
add_executable(test_body_footprint_regime
    test_body_footprint_regime.cpp
)
if(TARGET SVO)
    target_link_libraries(test_body_footprint_regime PRIVATE GTest::gtest_main SVO)
else()
    target_link_libraries(test_body_footprint_regime PRIVATE GTest::gtest_main)
endif()
set_target_properties(test_body_footprint_regime PROPERTIES FOLDER "Tests/SVO Tests")
vixen_gtest_discover_tests(SVO test_body_footprint_regime)

# ===========================================================================
# Multi-body Rendering Tests — registry, per-body LOD, skip handling, and draw order
# ===========================================================================
add_executable(test_multi_body_renderer
    test_multi_body_renderer.cpp
)
if(TARGET SVO)
    target_link_libraries(test_multi_body_renderer PRIVATE GTest::gtest_main SVO)
else()
    target_link_libraries(test_multi_body_renderer PRIVATE GTest::gtest_main)
endif()
set_target_properties(test_multi_body_renderer PROPERTIES FOLDER "Tests/SVO Tests")
vixen_gtest_discover_tests(SVO test_multi_body_renderer)

add_executable(test_recipe_composition
    test_recipe_composition.cpp
)
if(TARGET SVO)
    target_link_libraries(test_recipe_composition PRIVATE GTest::gtest_main SVO)
else()
    target_link_libraries(test_recipe_composition PRIVATE GTest::gtest_main)
endif()
set_target_properties(test_recipe_composition PROPERTIES FOLDER "Tests/SVO Tests")
vixen_gtest_discover_tests(SVO test_recipe_composition)

# ===========================================================================
# SoA-SDF Serialize Tests  (Inc2 M2 — SoA-SDF brick + grid-lookup + descriptor)
# ===========================================================================
add_executable(test_soa_sdf_serialize test_soa_sdf_serialize.cpp)
if(TARGET SVO)
    target_link_libraries(test_soa_sdf_serialize PRIVATE
        GTest::gtest_main SVO GaiaVoxelWorld VoxelComponents VoxelData)
else()
    target_link_libraries(test_soa_sdf_serialize PRIVATE GTest::gtest_main)
endif()
set_target_properties(test_soa_sdf_serialize PROPERTIES FOLDER "Tests/SVO Tests")

vixen_gtest_discover_tests(SVO test_soa_sdf_serialize)

# ===========================================================================
# SoA-Mip Serialize Tests  (Sparse-Mip ESVO LOD Inc1 M1 Task 3 — MipPool
# round-trip through SerializedOctree::mipPool + ConcatenatedOctrees::mipPool)
# ===========================================================================
add_executable(test_soa_mip_serialize test_soa_mip_serialize.cpp)
if(TARGET SVO)
    target_link_libraries(test_soa_mip_serialize PRIVATE
        GTest::gtest_main SVO GaiaVoxelWorld VoxelComponents VoxelData)
else()
    target_link_libraries(test_soa_mip_serialize PRIVATE GTest::gtest_main)
endif()
set_target_properties(test_soa_mip_serialize PROPERTIES FOLDER "Tests/SVO Tests")

vixen_gtest_discover_tests(SVO test_soa_mip_serialize)

# ===========================================================================
# TierRefTable Tests  (Tiered ESVO Inc2 M1 Tasks 2-3 — TierRefTable
# concatenation bookkeeping on ConcatenatedOctrees + OctreeConfig's new
# tierRefTableBase field, mirroring test_soa_mip_serialize's mipPool pattern)
# ===========================================================================
add_executable(test_tier_ref_table test_tier_ref_table.cpp)
if(TARGET SVO)
    target_link_libraries(test_tier_ref_table PRIVATE
        GTest::gtest_main SVO GaiaVoxelWorld VoxelComponents VoxelData)
else()
    target_link_libraries(test_tier_ref_table PRIVATE GTest::gtest_main)
endif()
set_target_properties(test_tier_ref_table PROPERTIES FOLDER "Tests/SVO Tests")

vixen_gtest_discover_tests(SVO test_tier_ref_table)

# ===========================================================================
# Tier-Crossing Construction Tests  (Tiered ESVO Inc2 M2 Tasks 4-5 —
# MarkLeafAsTierCrossing's farBit=1 construction path + the two-tree
# hand-authored round-trip fixture proving a marked leaf's TierRef resolves
# to the child tree's real ConcatenatedOctrees slot)
# ===========================================================================
add_executable(test_tier_crossing_construction test_tier_crossing_construction.cpp)
if(TARGET SVO)
    target_link_libraries(test_tier_crossing_construction PRIVATE
        GTest::gtest_main SVO GaiaVoxelWorld VoxelComponents VoxelData)
else()
    target_link_libraries(test_tier_crossing_construction PRIVATE GTest::gtest_main)
endif()
set_target_properties(test_tier_crossing_construction PROPERTIES FOLDER "Tests/SVO Tests")

vixen_gtest_discover_tests(SVO test_tier_crossing_construction)

# ===========================================================================
# Tier-Crossing Mirror Parity Tests  (Tiered ESVO Inc2 M4 Task 10 sync — a
# cheap win flagged by the M3 Opus validator addendum: no automated parity
# test previously exercised GpuTraversalMirror's crossing-restart path at
# all. Proves the mirror's own castRay()/RegisterTierCrossingChild composes
# correctly with a resident vs. non-resident child config.)
# ===========================================================================
add_executable(test_tier_crossing_mirror_parity test_tier_crossing_mirror_parity.cpp)
if(TARGET SVO)
    target_link_libraries(test_tier_crossing_mirror_parity PRIVATE
        GTest::gtest_main SVO GaiaVoxelWorld VoxelComponents VoxelData)
else()
    target_link_libraries(test_tier_crossing_mirror_parity PRIVATE GTest::gtest_main)
endif()
set_target_properties(test_tier_crossing_mirror_parity PROPERTIES FOLDER "Tests/SVO Tests")

vixen_gtest_discover_tests(SVO test_tier_crossing_mirror_parity)

# ===========================================================================
# Stored-SDF March Mirror Tests  (gpu-shader-debug — CPU mirror of StoredSdf.glsl
# marchBrickSdf + BodyInstanceRayMarch.comp handleLeafHitInstancedSdf, reproducing
# the GPU's brick-aligned holes on the CPU for root-cause debugging)
# ===========================================================================
add_executable(test_stored_sdf_march_mirror test_stored_sdf_march_mirror.cpp)
if(TARGET SVO)
    target_link_libraries(test_stored_sdf_march_mirror PRIVATE
        GTest::gtest_main SVO GaiaVoxelWorld VoxelComponents VoxelData)
else()
    target_link_libraries(test_stored_sdf_march_mirror PRIVATE GTest::gtest_main)
endif()
set_target_properties(test_stored_sdf_march_mirror PROPERTIES FOLDER "Tests/SVO Tests")

vixen_gtest_discover_tests(SVO test_stored_sdf_march_mirror
    ON_DEMAND_TESTS
        "^(StoredSdfMarchMirror\\.(ReproducesBrickAlignedHoles|OccupancyFixRemovesHoles|RootCause_.*|.*Repro))$")

# ===========================================================================
# Channel Format Tests  (Inc3 M1 — VIXEN channel vocabulary + OctreeConfig table)
# ===========================================================================
add_executable(test_channel_format test_channel_format.cpp)
if(TARGET SVO)
    target_link_libraries(test_channel_format PRIVATE
        GTest::gtest_main SVO)
else()
    target_link_libraries(test_channel_format PRIVATE GTest::gtest_main)
endif()
set_target_properties(test_channel_format PROPERTIES FOLDER "Tests/SVO Tests")

vixen_gtest_discover_tests(SVO test_channel_format)

# ===========================================================================
# Mip Sample Filter Tests  (Sparse-Mip ESVO LOD Inc1 M1 Task 1 — pure math,
# no octree needed: weighted-mean color/roughness + min-magnitude SDF filter)
# ===========================================================================
add_executable(test_mip_sample_filter test_mip_sample_filter.cpp)
if(TARGET SVO)
    target_link_libraries(test_mip_sample_filter PRIVATE
        GTest::gtest_main SVO)
else()
    target_link_libraries(test_mip_sample_filter PRIVATE GTest::gtest_main)
endif()
set_target_properties(test_mip_sample_filter PROPERTIES FOLDER "Tests/SVO Tests")

vixen_gtest_discover_tests(SVO test_mip_sample_filter)

# ===========================================================================
# Mip Sample Bake Tests  (Sparse-Mip ESVO LOD Inc1 M1 Task 2 — bottom-up
# bake-time fill of MipPool from an already-built Octree + SerializeSdf output)
# ===========================================================================
add_executable(test_mip_sample_bake test_mip_sample_bake.cpp)
if(TARGET SVO)
    target_link_libraries(test_mip_sample_bake PRIVATE
        GTest::gtest_main SVO GaiaVoxelWorld VoxelComponents VoxelData)
else()
    target_link_libraries(test_mip_sample_bake PRIVATE GTest::gtest_main)
endif()
set_target_properties(test_mip_sample_bake PROPERTIES FOLDER "Tests/SVO Tests")

vixen_gtest_discover_tests(SVO test_mip_sample_bake)

# ===========================================================================
# Sparse emitter power lane (R502.2, EmitterPower.h): sum-of-leaves == root,
# brute-force parity, concatenated-stream placement, shell pass-through.
# ===========================================================================
add_executable(test_emitter_power test_emitter_power.cpp)
if(TARGET SVO)
    target_link_libraries(test_emitter_power PRIVATE
        GTest::gtest_main SVO GaiaVoxelWorld VoxelComponents VoxelData)
else()
    target_link_libraries(test_emitter_power PRIVATE GTest::gtest_main)
endif()
set_target_properties(test_emitter_power PROPERTIES FOLDER "Tests/SVO Tests")

vixen_gtest_discover_tests(SVO test_emitter_power
    BENCHMARK_TESTS
        "^(EmitterPower\\.(LaneBakeTimeAndMemoryReport|InteriorNodePowerIsChildSum)|Trees/EmitterPowerSizes\\..*)$")

# ===========================================================================
# Mip Aniso Pool Tests (Deep-Field Mip Policy — anisotropic coarse mips,
# MipAnisoPool.h). Uses a synthetic single-node Octree, no recipe/SdfBake
# plumbing needed.
# ===========================================================================
add_executable(test_mip_aniso_pool test_mip_aniso_pool.cpp)
if(TARGET SVO)
    target_link_libraries(test_mip_aniso_pool PRIVATE
        GTest::gtest_main SVO)
else()
    target_link_libraries(test_mip_aniso_pool PRIVATE GTest::gtest_main)
endif()
set_target_properties(test_mip_aniso_pool PROPERTIES FOLDER "Tests/SVO Tests")

vixen_gtest_discover_tests(SVO test_mip_aniso_pool)

# ===========================================================================
# Light Tree Tests  (Sampled Lighting Inc3 M3 — mip-cut light-tree: bounded
# cut through the emissive mip pyramid, plus the brute-force-leaf-sum vs cut
# tolerance validation)
# ===========================================================================
add_executable(test_light_tree test_light_tree.cpp)
if(TARGET SVO)
    target_link_libraries(test_light_tree PRIVATE
        GTest::gtest_main SVO GaiaVoxelWorld VoxelComponents VoxelData)
else()
    target_link_libraries(test_light_tree PRIVATE GTest::gtest_main)
endif()
set_target_properties(test_light_tree PROPERTIES FOLDER "Tests/SVO Tests")

vixen_gtest_discover_tests(SVO test_light_tree)

# ===========================================================================
# Reservoir Mirror Tests  (Sampled Lighting Inc3 M4 — CPU mirror of the RIS/
# ReSTIR reservoir math: WRS update + MIS-balance-heuristic temporal combine,
# red-green BEFORE the GPU shading path is trusted)
# ===========================================================================
add_executable(test_reservoir_mirror test_reservoir_mirror.cpp)
if(TARGET SVO)
    target_link_libraries(test_reservoir_mirror PRIVATE
        GTest::gtest_main SVO)
else()
    target_link_libraries(test_reservoir_mirror PRIVATE GTest::gtest_main)
endif()
set_target_properties(test_reservoir_mirror PROPERTIES FOLDER "Tests/SVO Tests")
vixen_gtest_discover_tests(SVO test_reservoir_mirror)

# ===========================================================================
# Hit-Accumulation Mirror Tests  (Wavefront W3a — CPU mirror of the
# (recipeId, cell@mip) hierarchical accumulation math: mip selection, cell
# keying, fixed-point average-sums with EXACT associative merge, Toksvig
# widen. Red-green BEFORE the W3b GPU pass exists — HitAccumulation.h is the
# specification and the future GLSL's sync-contract source.)
# ===========================================================================
add_executable(test_hit_accumulation_mirror test_hit_accumulation_mirror.cpp)
if(TARGET SVO)
    target_link_libraries(test_hit_accumulation_mirror PRIVATE
        GTest::gtest_main SVO)
else()
    target_link_libraries(test_hit_accumulation_mirror PRIVATE GTest::gtest_main)
endif()
set_target_properties(test_hit_accumulation_mirror PROPERTIES FOLDER "Tests/SVO Tests")
vixen_gtest_discover_tests(SVO test_hit_accumulation_mirror)

# ===========================================================================
# Photon world-cell cache witness (C0/C1) — headless mirror of the
# world-anchored key, fixed-point deposit/fold, and epoch reset contract.
# ===========================================================================
add_executable(test_photon_cells_mirror test_photon_cells_mirror.cpp)
# PhotonCells.h is a header-only CPU twin.  Keep this witness independent of
# the heavy SVO archive so generated recipe/SIMD implementation failures in an
# unrelated target cannot make the cache arithmetic gate vacuous.
target_link_libraries(test_photon_cells_mirror PRIVATE GTest::gtest_main)
target_compile_features(test_photon_cells_mirror PRIVATE cxx_std_23)
target_include_directories(test_photon_cells_mirror PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/../include)
if(TARGET glm::glm)
    target_link_libraries(test_photon_cells_mirror PRIVATE glm::glm)
endif()
enable_recipe_strict_fp(test_photon_cells_mirror)
set_target_properties(test_photon_cells_mirror PROPERTIES FOLDER "Tests/SVO Tests")
vixen_gtest_discover_tests(SVO test_photon_cells_mirror)

# ===========================================================================
# Resolvable-Level Formula Tests  (Sparse-Mip ESVO LOD Inc1 M4a Task 10 part 1
# — pure math, no octree/GPU needed: minResolvableLevel(distance, fovRadians,
# screenHeightPx, leafSize_m, pxThreshold), both distance- and FOV-driven axes)
# ===========================================================================
add_executable(test_resolvable_level test_resolvable_level.cpp)
if(TARGET SVO)
    target_link_libraries(test_resolvable_level PRIVATE
        GTest::gtest_main SVO)
else()
    target_link_libraries(test_resolvable_level PRIVATE GTest::gtest_main)
endif()
set_target_properties(test_resolvable_level PROPERTIES FOLDER "Tests/SVO Tests")

vixen_gtest_discover_tests(SVO test_resolvable_level)

# ===========================================================================
# CellFootprintRegime Tests  (E6-T1 — the shared CellFootprintRegime classifier: CPU
# twin of shaders/SceneBindings.glsl's classifyCellFootprintRegime. Pure math, no
# octree/GPU needed: all three regimes, zero/negative coefficients, exact
# thresholds, float boundary behavior)
# ===========================================================================
add_executable(test_cell_footprint_regime test_cell_footprint_regime.cpp)
if(TARGET SVO)
    target_link_libraries(test_cell_footprint_regime PRIVATE
        GTest::gtest_main SVO)
else()
    target_link_libraries(test_cell_footprint_regime PRIVATE GTest::gtest_main)
endif()
set_target_properties(test_cell_footprint_regime PROPERTIES FOLDER "Tests/SVO Tests")
vixen_gtest_discover_tests(SVO test_cell_footprint_regime)

add_executable(test_wholesale_availability test_wholesale_availability.cpp)
target_compile_features(test_wholesale_availability PRIVATE cxx_std_17)
target_include_directories(test_wholesale_availability PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../include)
target_link_libraries(test_wholesale_availability PRIVATE GTest::gtest_main)
set_target_properties(test_wholesale_availability PROPERTIES FOLDER "Tests/SVO Tests")
vixen_gtest_discover_tests(SVO test_wholesale_availability)

# Out-of-core R0: the declared residency rows (ResidencyRow.h / ResidencyTier.h) —
# header-only, dependency-free like the wholesale ledger above.
add_executable(test_residency_row test_residency_row.cpp)
target_compile_features(test_residency_row PRIVATE cxx_std_17)
target_include_directories(test_residency_row PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../include)
target_link_libraries(test_residency_row PRIVATE GTest::gtest_main)
set_target_properties(test_residency_row PROPERTIES FOLDER "Tests/SVO Tests")
vixen_gtest_discover_tests(SVO test_residency_row)

add_executable(test_wholesale_capacity_arena test_wholesale_capacity_arena.cpp)
target_compile_features(test_wholesale_capacity_arena PRIVATE cxx_std_17)
target_include_directories(test_wholesale_capacity_arena PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../include)
target_link_libraries(test_wholesale_capacity_arena PRIVATE GTest::gtest_main)
set_target_properties(test_wholesale_capacity_arena PROPERTIES FOLDER "Tests/SVO Tests")
vixen_gtest_discover_tests(SVO test_wholesale_capacity_arena)

# ===========================================================================
# Frustum Cull Tests  (Sparse-Mip ESVO LOD Inc1 M4b Task 10 part 2, frustum piece
# — pure math, no octree/GPU needed: BuildFrustum/SphereIntersectsFrustum, plus
# the residency hysteresis-pad constant)
# ===========================================================================
add_executable(test_frustum_cull test_frustum_cull.cpp)
if(TARGET SVO)
    target_link_libraries(test_frustum_cull PRIVATE
        GTest::gtest_main SVO)
else()
    target_link_libraries(test_frustum_cull PRIVATE GTest::gtest_main)
endif()
set_target_properties(test_frustum_cull PROPERTIES FOLDER "Tests/SVO Tests")

vixen_gtest_discover_tests(SVO test_frustum_cull)

# ===========================================================================
# TierAddress Tests  (Tiered ESVO Inc1 M1 Task 1 — pure type/math, no
# octree/GPU needed: hop-chain construction + shared-prefix comparison)
# ===========================================================================
add_executable(test_tier_address test_tier_address.cpp)
if(TARGET SVO)
    target_link_libraries(test_tier_address PRIVATE
        GTest::gtest_main SVO)
else()
    target_link_libraries(test_tier_address PRIVATE GTest::gtest_main)
endif()
set_target_properties(test_tier_address PROPERTIES FOLDER "Tests/SVO Tests")

vixen_gtest_discover_tests(SVO test_tier_address)

# ===========================================================================
# Tier Math Tests  (Tiered ESVO Inc1 M1 Task 2 — pure math, no octree/GPU
# needed: tier-index -> linear scale-range table, T0/T1/T2/System/Galaxy)
# ===========================================================================
add_executable(test_tier_math test_tier_math.cpp)
if(TARGET SVO)
    target_link_libraries(test_tier_math PRIVATE
        GTest::gtest_main SVO)
else()
    target_link_libraries(test_tier_math PRIVATE GTest::gtest_main)
endif()
set_target_properties(test_tier_math PROPERTIES FOLDER "Tests/SVO Tests")

vixen_gtest_discover_tests(SVO test_tier_math)

# ===========================================================================
# TierRef Tests  (Tiered ESVO Inc2 M1 Task 1 — pure data/layout, no
# octree/GPU needed: field round-trip + std430-safe byte layout proof for the
# tier-crossing-leaf indirect payload)
# ===========================================================================
add_executable(test_tier_ref test_tier_ref.cpp)
if(TARGET SVO)
    target_link_libraries(test_tier_ref PRIVATE
        GTest::gtest_main SVO)
else()
    target_link_libraries(test_tier_ref PRIVATE GTest::gtest_main)
endif()
set_target_properties(test_tier_ref PROPERTIES FOLDER "Tests/SVO Tests")

vixen_gtest_discover_tests(SVO test_tier_ref)

# ===========================================================================
# Tier Direction Tests  (Tiered ESVO Inc1 M2 Task 3 — pure math, no
# octree/GPU needed: shared-prefix-composed direction/distance between two
# TierAddress values, via synthetic per-hop TierHopFrame fixtures)
# ===========================================================================
add_executable(test_tier_direction test_tier_direction.cpp)
if(TARGET SVO)
    target_link_libraries(test_tier_direction PRIVATE
        GTest::gtest_main SVO)
else()
    target_link_libraries(test_tier_direction PRIVATE GTest::gtest_main)
endif()
set_target_properties(test_tier_direction PROPERTIES FOLDER "Tests/SVO Tests")

vixen_gtest_discover_tests(SVO test_tier_direction)

# ===========================================================================
# Tier Magnitude Tests  (Tiered ESVO Inc1 M2 Task 4 — pure math, no
# octree/GPU needed: apparent-magnitude falloff + optional light-delay
# staleness no-op stub)
# ===========================================================================
add_executable(test_tier_magnitude test_tier_magnitude.cpp)
if(TARGET SVO)
    target_link_libraries(test_tier_magnitude PRIVATE
        GTest::gtest_main SVO)
else()
    target_link_libraries(test_tier_magnitude PRIVATE GTest::gtest_main)
endif()
set_target_properties(test_tier_magnitude PROPERTIES FOLDER "Tests/SVO Tests")

vixen_gtest_discover_tests(SVO test_tier_magnitude)

# ===========================================================================
# Instance Sort Tests  (Sparse-Mip ESVO LOD Inc1 M4b Task 10 part 2, occlusion piece
# — pure math, no octree/GPU needed: SortInstancesFrontToBack)
# ===========================================================================
add_executable(test_instance_sort test_instance_sort.cpp)
if(TARGET SVO)
    target_link_libraries(test_instance_sort PRIVATE
        GTest::gtest_main SVO)
else()
    target_link_libraries(test_instance_sort PRIVATE GTest::gtest_main)
endif()
set_target_properties(test_instance_sort PROPERTIES FOLDER "Tests/SVO Tests")

vixen_gtest_discover_tests(SVO test_instance_sort)

# ===========================================================================
# Residency Trigger Tests  (Sparse-Mip ESVO LOD Inc1 M4c Task 10 part 3 —
# pure math, no octree/GPU needed: InstanceWantsBrickResidency, the combined
# M4a+M4b trigger, three scenarios — distance/zoom/orientation-driven)
# ===========================================================================
add_executable(test_residency_trigger test_residency_trigger.cpp)
if(TARGET SVO)
    target_link_libraries(test_residency_trigger PRIVATE
        GTest::gtest_main SVO)
else()
    target_link_libraries(test_residency_trigger PRIVATE GTest::gtest_main)
endif()
set_target_properties(test_residency_trigger PROPERTIES FOLDER "Tests/SVO Tests")

vixen_gtest_discover_tests(SVO test_residency_trigger)

# ===========================================================================
# CPU-Side Residency Occlusion Gate Tests  (Sparse-Mip ESVO LOD Inc2 M3 — deferred
# from Inc1 M4b — pure math, no octree/GPU needed: RaySphereNearestHit,
# IsOccludedByResidentTrees; three-body camera->occluder->target line-up)
# ===========================================================================
add_executable(test_occlusion_gate test_occlusion_gate.cpp)
if(TARGET SVO)
    target_link_libraries(test_occlusion_gate PRIVATE
        GTest::gtest_main SVO)
else()
    target_link_libraries(test_occlusion_gate PRIVATE GTest::gtest_main)
endif()
set_target_properties(test_occlusion_gate PROPERTIES FOLDER "Tests/SVO Tests")

vixen_gtest_discover_tests(SVO test_occlusion_gate)

# ===========================================================================
# SDF Bake Tests  (Inc2 M1 — recipe → narrow-band SDF voxels + body octree)
# ===========================================================================
add_executable(test_sdf_bake test_sdf_bake.cpp)
if(TARGET SVO)
    target_link_libraries(test_sdf_bake PRIVATE
        GTest::gtest_main SVO GaiaVoxelWorld VoxelComponents VoxelData)
else()
    target_link_libraries(test_sdf_bake PRIVATE GTest::gtest_main)
endif()
set_target_properties(test_sdf_bake PROPERTIES FOLDER "Tests/SVO Tests")

vixen_gtest_discover_tests(SVO test_sdf_bake)

# ===========================================================================
# Shell Derive Tests (Surface-Shell ESVO cache — CPU classifier source of truth)
# ===========================================================================
add_executable(test_shell_derive test_shell_derive.cpp)
if(TARGET SVO)
    target_link_libraries(test_shell_derive PRIVATE
        GTest::gtest_main SVO GaiaVoxelWorld VoxelComponents VoxelData)
else()
    target_link_libraries(test_shell_derive PRIVATE GTest::gtest_main)
endif()
set_target_properties(test_shell_derive PROPERTIES FOLDER "Tests/SVO Tests")

vixen_gtest_discover_tests(SVO test_shell_derive
    BENCHMARK_TESTS "^ShellDerive\\.SerialVsWaveWallClockMeasurement$")

# ===========================================================================
# Recipe Codegen Tests (P2.2 M1 — instruction→HLSL emitter + SPIR-V compile gate)
# ===========================================================================
add_executable(test_recipe_codegen test_recipe_codegen.cpp)
if(TARGET SVO AND TARGET ShaderManagement)
    target_link_libraries(test_recipe_codegen PRIVATE
        GTest::gtest_main SVO ShaderManagement)
elseif(TARGET SVO)
    target_link_libraries(test_recipe_codegen PRIVATE
        GTest::gtest_main SVO)
else()
    target_link_libraries(test_recipe_codegen PRIVATE GTest::gtest_main)
endif()
target_compile_definitions(test_recipe_codegen PRIVATE
    SDF_CORE_KERNELS_HLSL_PATH="${CMAKE_SOURCE_DIR}/libraries/SVO/shaders/recipe/SdfCoreKernels.g.hlsl"
)
set_target_properties(test_recipe_codegen PROPERTIES FOLDER "Tests/SVO Tests")

vixen_gtest_discover_tests(SVO test_recipe_codegen)

# ===========================================================================
# SdfCore generated GLSL artifact check (recipe kernel codegen freshness is checked by CMake)
# ===========================================================================
add_executable(test_sdf_core_glsl test_sdf_core_glsl.cpp)
target_link_libraries(test_sdf_core_glsl PRIVATE GTest::gtest_main)
target_compile_definitions(test_sdf_core_glsl PRIVATE
    SDF_CORE_KERNELS_GLSL_PATH="${CMAKE_SOURCE_DIR}/libraries/SVO/shaders/recipe/SdfCoreKernels.g.glsl"
)
if(TARGET sdf_core_kernels_check)
    add_dependencies(test_sdf_core_glsl sdf_core_kernels_check)
endif()
set_target_properties(test_sdf_core_glsl PROPERTIES FOLDER "Tests/SVO Tests")
vixen_gtest_discover_tests(SVO test_sdf_core_glsl)

# ===========================================================================
# GLSL field-function emitter smoke tests (Inc1 M4 Task 8)
# ===========================================================================
add_executable(test_recipe_codegen_glsl test_recipe_codegen_glsl.cpp)
if(TARGET SVO)
    target_link_libraries(test_recipe_codegen_glsl PRIVATE GTest::gtest_main SVO)
else()
    target_link_libraries(test_recipe_codegen_glsl PRIVATE GTest::gtest_main)
endif()
set_target_properties(test_recipe_codegen_glsl PROPERTIES FOLDER "Tests/SVO Tests")
vixen_gtest_discover_tests(SVO test_recipe_codegen_glsl)

# R841 consumer parity: fixed-provider services versus the retired VIXEN oracle paths.
add_executable(test_recipe_services test_recipe_services.cpp)
if(TARGET SVO)
    target_link_libraries(test_recipe_services PRIVATE GTest::gtest_main SVO)
else()
    target_link_libraries(test_recipe_services PRIVATE GTest::gtest_main)
endif()
set_target_properties(test_recipe_services PROPERTIES FOLDER "Tests/SVO Tests")
vixen_gtest_discover_tests(SVO test_recipe_services)

# ===========================================================================
# Recipe parity fixture EXPORTER (task #26 cross-repo gate) — env-gated:
# skips without VIXEN_EXPORT_RECIPE_PARITY_FIXTURES=<out.json>; with it,
# dumps ParityCorpus programs + sample points + SdfRecipeEval ground truth
# for the kernel-side RecipeInstructionLowering numeric-parity tests.
# ===========================================================================
add_executable(test_recipe_parity_fixture_export test_recipe_parity_fixture_export.cpp)
if(TARGET SVO)
    target_link_libraries(test_recipe_parity_fixture_export PRIVATE GTest::gtest_main SVO)
else()
    target_link_libraries(test_recipe_parity_fixture_export PRIVATE GTest::gtest_main)
endif()
set_target_properties(test_recipe_parity_fixture_export PROPERTIES FOLDER "Tests/SVO Tests")
vixen_gtest_discover_tests(SVO test_recipe_parity_fixture_export)

# ===========================================================================
# Recipe GLSL Numerical Parity Tests (Lazy-Procedural-Delta-Baseline Inc1 M4
# Task 9 — GLSL field-function emitter vs CPU evalRecipe, across the full
# ParityCorpus. CPU-eval + glslang-compile run on every machine; the actual
# GPU dispatch+compare runs on a real GPU, or on Dozen for the glyph bucket
# parity fixture only; the fixture SetUp() GTEST_SKIPs otherwise. See file
# header for the Windows-native hand-off command.)
# ===========================================================================
# Baked fonts of the build (cmake/VixenGlyphBake.cmake), for the baked glyph walk tests.
vixen_glyph_bake_file(_glyph_bake_lato_image LatoLatin-Regular 0.03 glyphimage)
vixen_glyph_bake_file(_glyph_bake_lato_samples LatoLatin-Regular 0.03 glyphsamples)
vixen_glyph_bake_file(_glyph_bake_noto_image NotoSansArabic-VF 0.03 glyphimage)
vixen_glyph_bake_file(_glyph_bake_noto_samples NotoSansArabic-VF 0.03 glyphsamples)
add_executable(test_recipe_glsl_numerical_parity test_recipe_glsl_numerical_parity.cpp)
if(TARGET SVO AND TARGET ShaderManagement AND TARGET VulkanResources)
    target_link_libraries(test_recipe_glsl_numerical_parity PRIVATE
        GTest::gtest_main SVO ShaderManagement VulkanResources)
elseif(TARGET SVO AND TARGET ShaderManagement)
    target_link_libraries(test_recipe_glsl_numerical_parity PRIVATE
        GTest::gtest_main SVO ShaderManagement)
else()
    target_link_libraries(test_recipe_glsl_numerical_parity PRIVATE GTest::gtest_main)
endif()
target_compile_definitions(test_recipe_glsl_numerical_parity PRIVATE
    SDF_CORE_KERNELS_GLSL_PATH="${CMAKE_SOURCE_DIR}/libraries/SVO/shaders/recipe/SdfCoreKernels.g.glsl"
    GLYPH_OUTLINE_INSTANCE_GLSL_PATH="${CMAKE_SOURCE_DIR}/libraries/SVO/shaders/recipe/GlyphOutlineInstance.g.glsl"
    VIXEN_RECIPE_GLYPH_BINDINGS_GLSL_PATH="${CMAKE_SOURCE_DIR}/shaders/RecipeGlyphBindings.glsl"
    GLYPH_BAKE_LATO_IMAGE="${_glyph_bake_lato_image}"
    GLYPH_BAKE_NOTO_IMAGE="${_glyph_bake_noto_image}"
)
add_dependencies(test_recipe_glsl_numerical_parity vixen_glyph_bake)
set_target_properties(test_recipe_glsl_numerical_parity PROPERTIES FOLDER "Tests/SVO Tests")

vixen_gtest_discover_tests(SVO test_recipe_glsl_numerical_parity
    GPU_TESTS "^RecipeGlslNumericalParityTest\\..*")

# ===========================================================================
# Recipe-compiler uplift S1 step 4 (task #26, 2026-08-04): CPU-side compile-
# round-trip gate for KERNEL-FRAMEWORK-emitted GLSL. Env-gated on
# VIXEN_S1_EMITTED_GLSL=<handoff.json> (loud GTEST_SKIP otherwise); composes
# each kernel-emitted sdfRecipe function exactly as production does and runs
# it through the real glslang-backed ShaderCompiler. Host-side only, no GPU.
# ===========================================================================
add_executable(test_recipe_kernel_glsl_roundtrip test_recipe_kernel_glsl_roundtrip.cpp)
if(TARGET ShaderManagement)
    target_link_libraries(test_recipe_kernel_glsl_roundtrip PRIVATE
        GTest::gtest_main ShaderManagement)
else()
    target_link_libraries(test_recipe_kernel_glsl_roundtrip PRIVATE GTest::gtest_main)
endif()
target_compile_definitions(test_recipe_kernel_glsl_roundtrip PRIVATE
    SDF_CORE_KERNELS_GLSL_PATH="${CMAKE_SOURCE_DIR}/libraries/SVO/shaders/recipe/SdfCoreKernels.g.glsl"
)
set_target_properties(test_recipe_kernel_glsl_roundtrip PROPERTIES FOLDER "Tests/SVO Tests")
vixen_gtest_discover_tests(SVO test_recipe_kernel_glsl_roundtrip)

# ===========================================================================
# Recipe-Nested-Invocation-Unroll-AB-Direction-2026-07 M1 — InvokeRecipe opcode
# correctness gate: CPU interpreter parity + GLSL recursive-inlining emit/compile run on
# every machine; GPU dispatch+compare only runs on a REAL (non-lavapipe, non-Dozen) GPU —
# same SetUp()-GTEST_SKIP shape as test_recipe_glsl_numerical_parity above.
# ===========================================================================
add_executable(test_recipe_nested_invocation test_recipe_nested_invocation.cpp)
if(TARGET SVO AND TARGET ShaderManagement AND TARGET VulkanResources)
    target_link_libraries(test_recipe_nested_invocation PRIVATE
        GTest::gtest_main SVO ShaderManagement VulkanResources)
elseif(TARGET SVO AND TARGET ShaderManagement)
    target_link_libraries(test_recipe_nested_invocation PRIVATE
        GTest::gtest_main SVO ShaderManagement)
else()
    target_link_libraries(test_recipe_nested_invocation PRIVATE GTest::gtest_main)
endif()
target_compile_definitions(test_recipe_nested_invocation PRIVATE
    SDF_CORE_KERNELS_GLSL_PATH="${CMAKE_SOURCE_DIR}/libraries/SVO/shaders/recipe/SdfCoreKernels.g.glsl"
)
set_target_properties(test_recipe_nested_invocation PROPERTIES FOLDER "Tests/SVO Tests")

vixen_gtest_discover_tests(SVO test_recipe_nested_invocation
    GPU_TESTS "^RecipeNestedInvocationGpuParityTest\\..*")

# ===========================================================================
# W-RT Slice 1 feasibility spike (2026-08-07) — standalone proof that VK_KHR_ray_query works
# end-to-end on this toolchain (capability gate, device+feature-chain creation, procedural
# voxel-sphere BLAS/TLAS build, rayQueryEXT compute dispatch, CPU parity, microbench).
# Deliberately no SVO dependency — the scene is self-contained, no octree integration.
# Same SetUp()-GTEST_SKIP shape as the fixtures above: SKIPs on missing Vulkan / no real GPU /
# missing RT extensions or features (WSL/Dozen always SKIPs here).
# ===========================================================================
add_executable(test_rayquery_feasibility test_rayquery_feasibility.cpp)
if(TARGET ShaderManagement AND TARGET VulkanResources)
    target_link_libraries(test_rayquery_feasibility PRIVATE
        GTest::gtest_main ShaderManagement VulkanResources)
else()
    target_link_libraries(test_rayquery_feasibility PRIVATE GTest::gtest_main)
endif()
# The shader directory is a build input, not something to derive from __FILE__: under the shared
# compiler cache the compiler is given a relative source path, so __FILE__ is not a path the test
# can open (base-reds 140).
target_compile_definitions(test_rayquery_feasibility PRIVATE
    VIXEN_SHADERS_DIR="${CMAKE_SOURCE_DIR}/shaders")
set_target_properties(test_rayquery_feasibility PROPERTIES FOLDER "Tests/SVO Tests")

vixen_gtest_discover_tests(SVO test_rayquery_feasibility GPU)

# The time rule of the tile test above, without a GPU.
add_executable(test_repeated_maximum test_repeated_maximum.cpp)
target_link_libraries(test_repeated_maximum PRIVATE GTest::gtest_main)
set_target_properties(test_repeated_maximum PROPERTIES FOLDER "Tests/SVO Tests")
vixen_gtest_discover_tests(SVO test_repeated_maximum)

# ===========================================================================
# Recipe-Diversity-Stress-Scene-Inc6 M1 — spatial-contract meta/resolve prototype's
# live-render/visual gate (2D distance-field slice, not a full 3D ray-traced render — see
# file header). Same GPU-required/SKIP behavior as test_recipe_glsl_numerical_parity above.
# ===========================================================================
add_executable(test_recipe_declared_position_render test_recipe_declared_position_render.cpp)
if(TARGET SVO AND TARGET ShaderManagement AND TARGET VulkanResources)
    target_link_libraries(test_recipe_declared_position_render PRIVATE
        GTest::gtest_main SVO ShaderManagement VulkanResources)
elseif(TARGET SVO AND TARGET ShaderManagement)
    target_link_libraries(test_recipe_declared_position_render PRIVATE
        GTest::gtest_main SVO ShaderManagement)
else()
    target_link_libraries(test_recipe_declared_position_render PRIVATE GTest::gtest_main)
endif()
if(TARGET stb)
    target_link_libraries(test_recipe_declared_position_render PRIVATE stb)
else()
    target_include_directories(test_recipe_declared_position_render PRIVATE "${stb_SOURCE_DIR}")
endif()
target_compile_definitions(test_recipe_declared_position_render PRIVATE
    SDF_CORE_KERNELS_GLSL_PATH="${CMAKE_SOURCE_DIR}/libraries/SVO/shaders/recipe/SdfCoreKernels.g.glsl"
    SDF_RECIPE_TAPE_GLSL_PATH="${CMAKE_SOURCE_DIR}/libraries/SVO/shaders/recipe/RecipeTapeEval.g.glsl"
)
set_target_properties(test_recipe_declared_position_render PROPERTIES FOLDER "Tests/SVO Tests")

vixen_gtest_discover_tests(SVO test_recipe_declared_position_render GPU)

# Baked glyph rows (R892.14): image reader, packed stream, and the CPU face of the walk against
# the walk results the kernel tool wrote beside each baked font (bit for bit). CPU only.
add_executable(test_glyph_bake_stream test_glyph_bake_stream.cpp)
target_link_libraries(test_glyph_bake_stream PRIVATE GTest::gtest_main SVO)
add_dependencies(test_glyph_bake_stream vixen_glyph_bake)
target_compile_definitions(test_glyph_bake_stream PRIVATE
    GLYPH_BAKE_LATO_IMAGE="${_glyph_bake_lato_image}"
    GLYPH_BAKE_LATO_SAMPLES="${_glyph_bake_lato_samples}"
    GLYPH_BAKE_NOTO_IMAGE="${_glyph_bake_noto_image}"
    GLYPH_BAKE_NOTO_SAMPLES="${_glyph_bake_noto_samples}"
    GLYPH_BAKE_MANIFEST="${VIXEN_GLYPH_BAKE_MANIFEST}")
set_target_properties(test_glyph_bake_stream PROPERTIES FOLDER "Tests/SVO Tests")
vixen_gtest_discover_tests(SVO test_glyph_bake_stream)

# ===========================================================================
# Uber-Shader Splice Tests (Lazy-Procedural-Delta-Baseline Inc0 M5 Task 11 —
# SpliceProceduralRecipesIntoSource compiles the REAL BodyInstanceRayMarch.comp
# through the production ShaderBundleBuilder path, CPU-only / no GPU needed)
# ===========================================================================
add_executable(test_uber_shader_splice test_uber_shader_splice.cpp)
if(TARGET SVO AND TARGET ShaderManagement)
    target_link_libraries(test_uber_shader_splice PRIVATE
        GTest::gtest_main SVO ShaderManagement)
else()
    target_link_libraries(test_uber_shader_splice PRIVATE GTest::gtest_main)
endif()
target_compile_definitions(test_uber_shader_splice PRIVATE
    BODY_INSTANCE_RAYMARCH_COMP_PATH="${CMAKE_SOURCE_DIR}/shaders/BodyInstanceRayMarch.comp"
    VIXEN_SHADERS_DIR="${CMAKE_SOURCE_DIR}/shaders"
    VIXEN_SVO_SHADERS_DIR="${CMAKE_SOURCE_DIR}/libraries/SVO/shaders"
)
set_target_properties(test_uber_shader_splice PROPERTIES FOLDER "Tests/SVO Tests")

vixen_gtest_discover_tests(SVO test_uber_shader_splice)

# The disabled UberShaderSplice.DISABLED_CompileDiagnosticShaderDirectory compiles every *.comp in the
# directory named by BOUNDSCORE_DIAGNOSTIC_SHADER_DIR and writes a .spv beside each. Declare a scratch
# fixture directory (never the source tree) so the compile path has a supported, explicit CTest job
# instead of a hand-built CTestTestfile (T-4852). Point the env var at a real diagnostic-shader dir to
# use the same test on other shaders.
set(VIXEN_DIAGNOSTIC_SHADER_FIXTURE_DIR "${CMAKE_CURRENT_BINARY_DIR}/diagnostic-shader-fixture")
file(MAKE_DIRECTORY "${VIXEN_DIAGNOSTIC_SHADER_FIXTURE_DIR}")
file(WRITE "${VIXEN_DIAGNOSTIC_SHADER_FIXTURE_DIR}/fixture_noop.comp" "#version 450
layout(local_size_x = 1) in;
layout(std430, binding = 0) buffer Out { uint value; } outBuf;
void main() { outBuf.value = gl_GlobalInvocationID.x; }
")
add_test(NAME UberShaderSplice.DiagnosticShaderDirectory
    COMMAND test_uber_shader_splice --gtest_also_run_disabled_tests
            --gtest_filter=UberShaderSplice.DISABLED_CompileDiagnosticShaderDirectory)
set_tests_properties(UberShaderSplice.DiagnosticShaderDirectory PROPERTIES
    ENVIRONMENT "BOUNDSCORE_DIAGNOSTIC_SHADER_DIR=${VIXEN_DIAGNOSTIC_SHADER_FIXTURE_DIR}"
    LABELS "cpu" TIMEOUT 120)

# ===========================================================================
# Recipe Bake Parity Tests (P2.1 M1 — recipe-sphere bake == analytic-sphere bake)
# ===========================================================================
add_executable(test_recipe_bake test_recipe_bake.cpp)
if(TARGET SVO)
    target_link_libraries(test_recipe_bake PRIVATE
        GTest::gtest_main SVO GaiaVoxelWorld VoxelComponents VoxelData)
else()
    target_link_libraries(test_recipe_bake PRIVATE GTest::gtest_main)
endif()
set_target_properties(test_recipe_bake PROPERTIES FOLDER "Tests/SVO Tests")

vixen_gtest_discover_tests(SVO test_recipe_bake)

# ===========================================================================
# Recipe Bake Center Test (Inc2a Task 1 — proves BakeRecipeInstructionsToSdfWorld
# honors `center`, mirroring evalSdf's existing p - center convention)
# ===========================================================================
add_executable(test_recipe_bake_center test_recipe_bake_center.cpp)
if(TARGET SVO)
    target_link_libraries(test_recipe_bake_center PRIVATE
        GTest::gtest_main SVO GaiaVoxelWorld VoxelComponents VoxelData)
else()
    target_link_libraries(test_recipe_bake_center PRIVATE GTest::gtest_main)
endif()
set_target_properties(test_recipe_bake_center PROPERTIES FOLDER "Tests/SVO Tests")

vixen_gtest_discover_tests(SVO test_recipe_bake_center)

# ===========================================================================
# Recipe Eval Parity Tests (P0 T4 — CPU stack-VM parity vs analytic golden)
# ===========================================================================
add_executable(test_recipe_eval_parity test_recipe_eval_parity.cpp)
if(TARGET SVO)
    target_link_libraries(test_recipe_eval_parity PRIVATE GTest::gtest_main SVO)
else()
    target_link_libraries(test_recipe_eval_parity PRIVATE GTest::gtest_main)
endif()
set_target_properties(test_recipe_eval_parity PROPERTIES FOLDER "Tests/SVO Tests")
vixen_gtest_discover_tests(SVO test_recipe_eval_parity)

# ===========================================================================
# Recipe Container Parity Test (I1.6 — C# writer blob round-trips via generated C++ reader)
# Fixture bytes come from C# RecipeContainer.Serialize via the committed Yeroket dumper.
# ===========================================================================
add_executable(test_recipe_container_parity test_recipe_container_parity.cpp)
if(TARGET SVO)
    target_link_libraries(test_recipe_container_parity PRIVATE GTest::gtest_main SVO)
else()
    target_link_libraries(test_recipe_container_parity PRIVATE GTest::gtest_main)
endif()
target_compile_definitions(test_recipe_container_parity PRIVATE
    RECIPE_CONTAINER_FIXTURE_PATH="${CMAKE_SOURCE_DIR}/libraries/SVO/tests/fixtures/recipe-container/sphere26.vrc"
)
set_target_properties(test_recipe_container_parity PROPERTIES FOLDER "Tests/SVO Tests")
vixen_gtest_discover_tests(SVO test_recipe_container_parity)

# ===========================================================================
# Recipe Registry Tests (I2.1+I2.2 — RecipeRegistry core + StackOverflow guard)
# ===========================================================================
add_executable(test_recipe_registry test_recipe_registry.cpp)
if(TARGET SVO)
    target_link_libraries(test_recipe_registry PRIVATE GTest::gtest_main SVO)
else()
    target_link_libraries(test_recipe_registry PRIVATE GTest::gtest_main)
endif()
set_target_properties(test_recipe_registry PROPERTIES FOLDER "Tests/SVO Tests")
vixen_gtest_discover_tests(SVO test_recipe_registry)

# ===========================================================================
# Recipe Bounds Tests (Lazy-Procedural-Delta-Baseline Inc0 M5 Task 10 —
# whitelist-restricted bound derivation + RecipeEntry bounds-metadata validation)
# ===========================================================================
add_executable(test_recipe_bounds test_recipe_bounds.cpp)
if(TARGET SVO)
    target_link_libraries(test_recipe_bounds PRIVATE GTest::gtest_main SVO)
else()
    target_link_libraries(test_recipe_bounds PRIVATE GTest::gtest_main)
endif()
set_target_properties(test_recipe_bounds PROPERTIES FOLDER "Tests/SVO Tests")
vixen_gtest_discover_tests(SVO test_recipe_bounds)

# ===========================================================================
# Generated interval proof and exact per-tile recipe tape reduction.
# ===========================================================================
add_executable(test_recipe_interval_pruning test_recipe_interval_pruning.cpp)
target_link_libraries(test_recipe_interval_pruning PRIVATE GTest::gtest_main SVO)
enable_recipe_strict_fp(test_recipe_interval_pruning)
set_target_properties(test_recipe_interval_pruning PROPERTIES FOLDER "Tests/SVO Tests")
vixen_gtest_discover_tests(SVO test_recipe_interval_pruning)

# ===========================================================================
# Recipe Occupancy Grid Tests (Lazy-Procedural-Delta-Baseline Inc0 M6 Task 13 —
# dense-eval + conservative-downsample coarse occupancy grid, random-probe
# conservativeness gate: stored value never exceeds the true |sd| anywhere in
# its cell)
# ===========================================================================
add_executable(test_recipe_occupancy test_recipe_occupancy.cpp)
if(TARGET SVO)
    target_link_libraries(test_recipe_occupancy PRIVATE GTest::gtest_main SVO)
else()
    target_link_libraries(test_recipe_occupancy PRIVATE GTest::gtest_main)
endif()
set_target_properties(test_recipe_occupancy PROPERTIES FOLDER "Tests/SVO Tests")
vixen_gtest_discover_tests(SVO test_recipe_occupancy)

# SDF trace probe contract (T-2895): CPU decoder + shader-include layout check
add_executable(test_sdf_trace_probe test_sdf_trace_probe.cpp)
if(TARGET SVO)
    target_link_libraries(test_sdf_trace_probe PRIVATE GTest::gtest_main SVO)
else()
    target_link_libraries(test_sdf_trace_probe PRIVATE GTest::gtest_main)
endif()
target_compile_definitions(test_sdf_trace_probe PRIVATE
    VIXEN_SHADERS_DIR="${CMAKE_SOURCE_DIR}/shaders")
set_target_properties(test_sdf_trace_probe PROPERTIES FOLDER "Tests/SVO Tests")
vixen_gtest_discover_tests(SVO test_sdf_trace_probe)

# ===========================================================================
# Recipe Manifest Tests (I2.3 — RecipeManifest model + validation)
# ===========================================================================
add_executable(test_recipe_manifest test_recipe_manifest.cpp)
if(TARGET SVO)
    target_link_libraries(test_recipe_manifest PRIVATE GTest::gtest_main SVO)
else()
    target_link_libraries(test_recipe_manifest PRIVATE GTest::gtest_main)
endif()
set_target_properties(test_recipe_manifest PROPERTIES FOLDER "Tests/SVO Tests")
vixen_gtest_discover_tests(SVO test_recipe_manifest)

# ===========================================================================
# Recipe Ingest Tests (I2.4 — IngestBlob consumes the vendored reader)
# ===========================================================================
add_executable(test_recipe_ingest test_recipe_ingest.cpp)
if(TARGET SVO)
    target_link_libraries(test_recipe_ingest PRIVATE GTest::gtest_main SVO)
else()
    target_link_libraries(test_recipe_ingest PRIVATE GTest::gtest_main)
endif()
set_target_properties(test_recipe_ingest PROPERTIES FOLDER "Tests/SVO Tests")
vixen_gtest_discover_tests(SVO test_recipe_ingest)

# ===========================================================================
# Recipe Boot Ingest Tests (Spec B I3/Task 6 — host packed buffer -> registry+bake, fail-loud)
# ===========================================================================
add_executable(test_recipe_boot_ingest test_recipe_boot_ingest.cpp)
if(TARGET SVO)
    target_link_libraries(test_recipe_boot_ingest PRIVATE GTest::gtest_main SVO)
else()
    target_link_libraries(test_recipe_boot_ingest PRIVATE GTest::gtest_main)
endif()
set_target_properties(test_recipe_boot_ingest PROPERTIES FOLDER "Tests/SVO Tests")

vixen_gtest_discover_tests(SVO test_recipe_boot_ingest)

# ===========================================================================
# Recipe Pack Loader Tests (I2.5 — manifest+blobs->registry, fail-loud)
# ===========================================================================
add_executable(test_recipe_pack_loader test_recipe_pack_loader.cpp)
if(TARGET SVO)
    target_link_libraries(test_recipe_pack_loader PRIVATE GTest::gtest_main SVO)
else()
    target_link_libraries(test_recipe_pack_loader PRIVATE GTest::gtest_main)
endif()
set_target_properties(test_recipe_pack_loader PROPERTIES FOLDER "Tests/SVO Tests")

vixen_gtest_discover_tests(SVO test_recipe_pack_loader)

# ===========================================================================
# Voxel Document Flatten Tests (Voxel-Authoring Inc1 M3 — VoxelDocumentFlattener,
# document -> VRC1 recipe blob, consumable unchanged by the existing registry/pool path)
# ===========================================================================
add_executable(test_voxel_document_flatten test_voxel_document_flatten.cpp)
if(TARGET SVO)
    target_link_libraries(test_voxel_document_flatten PRIVATE GTest::gtest_main SVO)
else()
    target_link_libraries(test_voxel_document_flatten PRIVATE GTest::gtest_main)
endif()
target_compile_definitions(test_voxel_document_flatten PRIVATE
    SAMPLE_TRI_LAYER_VXD_PATH="${VIXEN_RECIPE_DOCUMENT_DIR}/sample_tri_layer.vxd"
)
add_dependencies(test_voxel_document_flatten vixen_recipe_documents)
set_target_properties(test_voxel_document_flatten PROPERTIES FOLDER "Tests/SVO Tests")

vixen_gtest_discover_tests(SVO test_voxel_document_flatten)

# ===========================================================================
# Octree Pool Tests (I3.1 — dynamic-N pool + I3.2 config-size formula)
# ===========================================================================
add_executable(test_octree_pool test_octree_pool.cpp)
if(TARGET SVO)
    target_link_libraries(test_octree_pool PRIVATE
        GTest::gtest_main SVO GaiaVoxelWorld VoxelComponents VoxelData)
else()
    target_link_libraries(test_octree_pool PRIVATE GTest::gtest_main)
endif()
set_target_properties(test_octree_pool PROPERTIES FOLDER "Tests/SVO Tests")

vixen_gtest_discover_tests(SVO test_octree_pool)

# ===========================================================================
# Recipe Baker Tests (I3.3 — BakeRegistryToPool, memory-budgeted fail-loud)
# ===========================================================================
add_executable(test_recipe_baker test_recipe_baker.cpp)
if(TARGET SVO)
    target_link_libraries(test_recipe_baker PRIVATE
        GTest::gtest_main SVO GaiaVoxelWorld VoxelComponents VoxelData)
else()
    target_link_libraries(test_recipe_baker PRIVATE GTest::gtest_main)
endif()
set_target_properties(test_recipe_baker PROPERTIES FOLDER "Tests/SVO Tests")

vixen_gtest_discover_tests(SVO test_recipe_baker)

# ===========================================================================
# Generation-Cost Benchmark (Lazy-Procedural-Delta-Baseline Inc0 M3, Task 6)
# ===========================================================================
add_executable(test_generation_cost_benchmark test_generation_cost_benchmark.cpp)
if(TARGET SVO)
    target_link_libraries(test_generation_cost_benchmark PRIVATE
        GTest::gtest_main SVO GaiaVoxelWorld VoxelComponents VoxelData)
else()
    target_link_libraries(test_generation_cost_benchmark PRIVATE GTest::gtest_main)
endif()
set_target_properties(test_generation_cost_benchmark PROPERTIES FOLDER "Tests/SVO Tests")

vixen_gtest_discover_tests(SVO test_generation_cost_benchmark
    BENCHMARK_TESTS "^GenerationCostBenchmark\\..*$")

add_executable(benchmark_materialization_simd benchmark_materialization_simd.cpp)
target_link_libraries(benchmark_materialization_simd PRIVATE
    SVO GaiaVoxelWorld VoxelComponents VoxelData)
enable_recipe_strict_fp(benchmark_materialization_simd)
set_target_properties(benchmark_materialization_simd PROPERTIES
    FOLDER "Benchmarks/SVO")

add_executable(test_recipe_simd_parity test_recipe_simd_parity.cpp)
target_link_libraries(test_recipe_simd_parity PRIVATE
    GTest::gtest_main SVO GaiaVoxelWorld VoxelComponents VoxelData)
enable_recipe_strict_fp(test_recipe_simd_parity)
set_target_properties(test_recipe_simd_parity PROPERTIES
    FOLDER "Tests/SVO Tests")
vixen_gtest_discover_tests(SVO test_recipe_simd_parity)

add_executable(test_residency_default test_residency_default.cpp)
if(TARGET SVO)
    target_link_libraries(test_residency_default PRIVATE
        GTest::gtest_main SVO GaiaVoxelWorld VoxelComponents VoxelData)
else()
    target_link_libraries(test_residency_default PRIVATE GTest::gtest_main)
endif()
set_target_properties(test_residency_default PROPERTIES FOLDER "Tests/SVO Tests")

vixen_gtest_discover_tests(SVO test_residency_default)

# ===========================================================================
# Sampler Tests
# ===========================================================================
# Tests NoiseSampler, SDFSampler, HeightmapSampler

add_executable(test_samplers
    test_samplers.cpp
)

if(TARGET SVO)
    target_link_libraries(test_samplers PRIVATE GTest::gtest_main SVO)
else()
    target_link_libraries(test_samplers PRIVATE GTest::gtest_main)
endif()

set_target_properties(test_samplers PROPERTIES FOLDER "Tests/SVO Tests")

vixen_gtest_discover_tests(SVO test_samplers)

# ===========================================================================
# Octree Query Interface Tests
# ===========================================================================
# Tests voxelExists, getVoxelData, getChildMask, castRay, castRayLOD

add_executable(test_octree_queries
    test_octree_queries.cpp
)

if(TARGET SVO)
    target_link_libraries(test_octree_queries PRIVATE GTest::gtest_main SVO GaiaVoxelWorld VoxelComponents)
else()
    target_link_libraries(test_octree_queries PRIVATE GTest::gtest_main)
endif()

set_target_properties(test_octree_queries PROPERTIES FOLDER "Tests/SVO Tests")

vixen_gtest_discover_tests(SVO test_octree_queries)

# ===========================================================================
# BrickView Tests (Converted from Legacy BrickStorage)
# ===========================================================================
# Tests AttributeRegistry + BrickView integration:
# - Brick allocation and indexing
# - Multi-attribute access (Float, Uint32, Vec3)
# - 3D coordinate API (setAt3D / getAt3D)
# - Pointer-based access (zero-cost path)
# - Index-based access (AttributeIndex for O(1) lookup)
# - Data isolation between bricks
# - Backward compatibility (string-based lookup)

add_executable(test_brick_view
    test_brick_view.cpp
)

if(TARGET VoxelData)
    target_link_libraries(test_brick_view PRIVATE GTest::gtest_main VoxelData)
else()
    target_link_libraries(test_brick_view PRIVATE GTest::gtest_main)
endif()

set_target_properties(test_brick_view PROPERTIES FOLDER "Tests/VoxelData Tests")

vixen_gtest_discover_tests(SVO test_brick_view)

# ===========================================================================
# EntityBrickView Tests (Spatial View Pattern)
# ===========================================================================
# Tests entity-based brick view pattern (SVO spatial indexing concern):
# - Zero-copy entity span access over 8³ brick regions
# - Linear and 3D coordinate entity access
# - Component access (density, color, normal, material)
# - Span iteration (std::span over 512 entities)
# - Utility functions (countSolidVoxels, isEmpty, isFull)
# - Memory efficiency validation (4 KB entity refs vs 70 KB data copies)

add_executable(test_entity_brick_view
    test_entity_brick_view.cpp
)

target_link_libraries(test_entity_brick_view PRIVATE
    GTest::gtest_main
    GaiaVoxelWorld
    VoxelData
)

set_target_properties(test_entity_brick_view PROPERTIES FOLDER "Tests/SVO Tests")

vixen_gtest_discover_tests(SVO test_entity_brick_view)

# ===========================================================================
# Comprehensive Ray Casting Tests
# ===========================================================================
# Tests axis-aligned rays, diagonal rays, inside/outside grid, miss cases,
# multiple voxel traversal, dense volumes, edge cases, stress testing,
# performance characteristics, and Cornell box scene rendering

add_executable(test_ray_casting_comprehensive
    test_ray_casting_comprehensive.cpp
)

if(TARGET SVO)
    target_link_libraries(test_ray_casting_comprehensive PRIVATE GTest::gtest_main SVO)
else()
    target_link_libraries(test_ray_casting_comprehensive PRIVATE GTest::gtest_main)
endif()

set_target_properties(test_ray_casting_comprehensive PROPERTIES FOLDER "Tests/SVO Tests")

vixen_gtest_discover_tests(SVO test_ray_casting_comprehensive)

# ===========================================================================
# Brick Creation Tests
# ===========================================================================
# Tests that bricks are properly allocated and populated during voxel injection,
# and that ray casting finds and traverses them (using GaiaVoxelWorld API)

add_executable(test_brick_creation
    test_brick_creation.cpp
)

target_link_libraries(test_brick_creation PRIVATE
    GTest::gtest_main
    SVO
    GaiaVoxelWorld
    VoxelComponents
)

set_target_properties(test_brick_creation PROPERTIES FOLDER "Tests/SVO Tests")

vixen_gtest_discover_tests(SVO test_brick_creation)

# ===========================================================================
# AttributeRegistry Integration Tests
# ===========================================================================
# Tests LaineKarrasOctree integration with AttributeRegistry (using GaiaVoxelWorld API).
# Validates key attribute lookup, multi-attribute access, BrickView pointer access,
# type safety, and entity-to-octree integration.

add_executable(test_attribute_registry_integration
    test_attribute_registry_integration.cpp
)

target_link_libraries(test_attribute_registry_integration PRIVATE
    GTest::gtest_main
    SVO
    VoxelData
    GaiaVoxelWorld
    VoxelComponents
)

set_target_properties(test_attribute_registry_integration PROPERTIES FOLDER "Tests/SVO Tests")

vixen_gtest_discover_tests(SVO test_attribute_registry_integration)

# ===========================================================================
# Brick Traversal Tests
# ===========================================================================
# Tests brick DDA traversal within LaineKarrasOctree. Validates brick-to-leaf
# transitions, brick misses with grid continuation, multi-brick traversal,
# brick boundary conditions, and axis-parallel rays through bricks.

add_executable(test_brick_traversal
    test_brick_traversal.cpp
)

if(TARGET SVO)
    target_link_libraries(test_brick_traversal PRIVATE GTest::gtest_main SVO)
else()
    target_link_libraries(test_brick_traversal PRIVATE GTest::gtest_main)
endif()

set_target_properties(test_brick_traversal PROPERTIES FOLDER "Tests/SVO Tests")

vixen_gtest_discover_tests(SVO test_brick_traversal)

# ===========================================================================
# Rebuild Hierarchy Tests
# ===========================================================================
# Tests rebuild() hierarchical structure construction (Phase 3)

add_executable(test_rebuild_hierarchy
    test_rebuild_hierarchy.cpp
)

target_link_libraries(test_rebuild_hierarchy PRIVATE
    GTest::gtest_main
    SVO
    GaiaVoxelWorld
    VoxelComponents
)

set_target_properties(test_rebuild_hierarchy PROPERTIES FOLDER "Tests/SVO Tests")

vixen_gtest_discover_tests(SVO test_rebuild_hierarchy)

# ===========================================================================
# Cornell Box Tests
# ===========================================================================
# Tests Cornell Box scene construction and ray casting using GaiaVoxelWorld.
# Validates material color retrieval, normal vectors, and entity-based hits.

add_executable(test_cornell_box
    test_cornell_box.cpp
)

target_link_libraries(test_cornell_box PRIVATE
    GTest::gtest_main
    SVO
    GaiaVoxelWorld
    VoxelComponents
    VoxelData
)

set_target_properties(test_cornell_box PROPERTIES FOLDER "Tests/SVO Tests")

vixen_gtest_discover_tests(SVO test_cornell_box)

# ===========================================================================
# Screen-Space LOD Tests (Phase B.2)
# ===========================================================================
# Tests LODParameters structure and screen-space adaptive ray termination.
# Based on ESVO paper Section 4.4 and Raycast.inl line 181.

add_executable(test_lod
    test_lod.cpp
)

target_link_libraries(test_lod PRIVATE
    GTest::gtest_main
    SVO
    GaiaVoxelWorld
    VoxelComponents
    VoxelData
)

set_target_properties(test_lod PROPERTIES FOLDER "Tests/SVO Tests")

vixen_gtest_discover_tests(SVO test_lod
    BENCHMARK_TESTS "^LODRayCastingTest\\.NoPerformanceRegressionWithoutLOD$")

# ===========================================================================
# Shell Octree Tests  (SP1 — surface-shell voxelizer + body octree)
# ===========================================================================
add_executable(test_shell_octree test_shell_octree.cpp)
if(TARGET SVO)
    target_link_libraries(test_shell_octree PRIVATE
        GTest::gtest_main SVO GaiaVoxelWorld VoxelComponents VoxelData)
else()
    target_link_libraries(test_shell_octree PRIVATE GTest::gtest_main)
endif()
set_target_properties(test_shell_octree PROPERTIES FOLDER "Tests/SVO Tests")

vixen_gtest_discover_tests(SVO test_shell_octree)

# ===========================================================================
# Shell Octree GPU Serialization Tests  (SP2 Task 5a — CPU byte format)
# ===========================================================================
add_executable(test_shell_octree_gpu test_shell_octree_gpu.cpp)
if(TARGET SVO)
    target_link_libraries(test_shell_octree_gpu PRIVATE
        GTest::gtest_main SVO GaiaVoxelWorld VoxelComponents VoxelData)
else()
    target_link_libraries(test_shell_octree_gpu PRIVATE GTest::gtest_main)
endif()
set_target_properties(test_shell_octree_gpu PROPERTIES FOLDER "Tests/SVO Tests")

vixen_gtest_discover_tests(SVO test_shell_octree_gpu)

# ===========================================================================
# GPU Parity Tests  (castRay vs the GpuTraversalMirror oracle — NO Vulkan/GPU)
# ===========================================================================
# Drives LaineKarrasOctree::castRay to bit-for-bit parity with a faithful 1:1 C++
# mirror of the GPU body shader (GpuTraversalMirror.h), run against the EXACT byte
# buffers the shader consumes (ShellOctreeGpu::Serialize). Headless / gtest-only.
add_executable(test_gpu_parity test_gpu_parity.cpp)
target_compile_definitions(test_gpu_parity PRIVATE
    ESVO_TRAVERSAL_GLSL_PATH="${CMAKE_SOURCE_DIR}/shaders/ESVOTraversal.glsl"
    GPU_TRAVERSAL_MIRROR_H_PATH="${CMAKE_SOURCE_DIR}/libraries/SVO/include/GpuTraversalMirror.h")
if(TARGET SVO)
    target_link_libraries(test_gpu_parity PRIVATE
        GTest::gtest_main SVO GaiaVoxelWorld VoxelComponents VoxelData)
else()
    target_link_libraries(test_gpu_parity PRIVATE GTest::gtest_main)
endif()
set_target_properties(test_gpu_parity PROPERTIES FOLDER "Tests/SVO Tests")

vixen_gtest_discover_tests(SVO test_gpu_parity)

# ===========================================================================
# CPU Body Render Tool  (headless visual check — pure castRay, NO Vulkan/GPU)
# ===========================================================================
# Standalone `main` that mirrors BodyInstanceRayMarch.comp ON THE CPU using the
# proven LaineKarrasOctree::castRay / castRayWithLOD traversal, rendering the SP2
# body scene to two PNGs (/tmp/body_render_far.png + _near.png). It builds the same
# ≤3 per-kind shell octrees as BodyOctreeSceneNode and reuses vixen/render's
# BuildBodyInstances rule. It touches NO Vulkan — safe to run anywhere.
#
# Not a gtest target (it writes images + prints a report), so no gtest_discover_tests.
# Gate on the UNDERTOW consumer headers (render/scene_instances.h, render/star_scene.h): they
# only exist when VIXEN is embedded in the UNDERTOW repo (render/ as a sibling submodule, five
# levels up). In a standalone VIXEN checkout they are absent, so this consumer-integration tool
# cannot build — skip it rather than failing the whole build.
if(TARGET SVO AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/../../../../../render/star_scene.h")
    add_executable(cpu_body_render cpu_body_render_main.cpp)
    target_link_libraries(cpu_body_render PRIVATE
        SVO GaiaVoxelWorld VoxelComponents VoxelData)
    # glm comes transitively from SVO (PUBLIC). stb provides stb_image_write.h.
    if(TARGET stb)
        target_link_libraries(cpu_body_render PRIVATE stb)
    endif()
    target_include_directories(cpu_body_render PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/../../../../../render)
    set_target_properties(cpu_body_render PROPERTIES FOLDER "Tools/SVO")

else()
    message(STATUS "[SVO Tests] SKIPPED cpu_body_render — UNDERTOW consumer headers (render/) absent (standalone VIXEN build)")
endif()

# ===========================================================================
# CPU castRay COMPARISON render  (same shell + same camera as the GPU shader)
# ===========================================================================
# Renders the SAME single octree-0 shell at the SAME shader camera as
# test_body_instance_raymarch_render, via pure CPU castRay, to
# /tmp/cpu_castray_near_cmp.png — the direct apples-to-apples brick-crack
# comparison against /tmp/glsl_shader_near.png. NO Vulkan. Not a gtest target.
if(TARGET SVO)
    add_executable(cpu_castray_cmp cpu_castray_cmp_main.cpp)
    target_link_libraries(cpu_castray_cmp PRIVATE
        SVO GaiaVoxelWorld VoxelComponents VoxelData)
    if(TARGET stb)
        target_link_libraries(cpu_castray_cmp PRIVATE stb)
    endif()
    set_target_properties(cpu_castray_cmp PROPERTIES FOLDER "Tools/SVO")

endif()

# ===========================================================================
# CPU Body Render Diagnostics  (artifact isolation — pure castRay, NO Vulkan)
# ===========================================================================
# 5 diagnostic variant PNGs: shell/solid/thickband × depth-6/depth-8.
# Same NEAR camera as cpu_body_render. Not a gtest target.
# Same UNDERTOW-consumer-header gate as cpu_body_render above.
if(TARGET SVO AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/../../../../../render/star_scene.h")
    add_executable(cpu_body_render_diag cpu_body_render_diag.cpp)
    target_link_libraries(cpu_body_render_diag PRIVATE
        SVO GaiaVoxelWorld VoxelComponents VoxelData)
    if(TARGET stb)
        target_link_libraries(cpu_body_render_diag PRIVATE stb)
    endif()
    target_include_directories(cpu_body_render_diag PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/../../../../../render)
    set_target_properties(cpu_body_render_diag PROPERTIES FOLDER "Tools/SVO")

else()
    message(STATUS "[SVO Tests] SKIPPED cpu_body_render_diag — UNDERTOW consumer headers (render/) absent (standalone VIXEN build)")
endif()

vixen_register_verification_targets("${CMAKE_CURRENT_BINARY_DIR}")

# ===========================================================================
# Emitter Sampling Tests (R502 / R502.2 S0): recipe/sparse emitter table, CPU mirror of
# shaders/EmitterSampling.glsl, seeded replay.
# ===========================================================================
add_executable(test_emitter_sampling test_emitter_sampling.cpp)
if(TARGET SVO)
    target_link_libraries(test_emitter_sampling PRIVATE
        GTest::gtest_main SVO GaiaVoxelWorld VoxelComponents VoxelData)
else()
    target_link_libraries(test_emitter_sampling PRIVATE GTest::gtest_main)
endif()
set_target_properties(test_emitter_sampling PROPERTIES FOLDER "Tests/SVO Tests")

vixen_gtest_discover_tests(SVO test_emitter_sampling)

# The CPU side of the recipe input value buffer (R770): layout, defaults, changed ranges.
add_executable(test_recipe_values test_recipe_values.cpp)
target_include_directories(test_recipe_values PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../include)
target_link_libraries(test_recipe_values PRIVATE GTest::gtest_main)
set_target_properties(test_recipe_values PROPERTIES FOLDER "Tests/SVO Tests")
vixen_gtest_discover_tests(SVO test_recipe_values)
