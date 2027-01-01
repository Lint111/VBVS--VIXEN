#
# VIXEN - Vulkan Interactive eXample Engine
# Graph-Based Rendering Environment
#

cmake_minimum_required(VERSION 3.15...4.2 FATAL_ERROR)  # 3.15: add_custom_target(... JOB_POOL) (task #29)

set(CMAKE_POLICY_VERSION_MINIMUM 3.5)

# The policy state of this build tree, as a file: <build>/cmake-policies.txt.
include("${CMAKE_CURRENT_LIST_DIR}/cmake/VixenPolicyReport.cmake" NO_POLICY_SCOPE)

# Root of the VIXEN engine tree. Use this (NOT CMAKE_SOURCE_DIR) for engine-relative source paths so
# VIXEN works both standalone AND when add_subdirectory'd into a super-build (e.g. the UNDERTOW
# vixen/ build that also builds the render host). Standalone, this equals CMAKE_SOURCE_DIR.
set(VIXEN_ROOT ${CMAKE_CURRENT_SOURCE_DIR})
include("${VIXEN_ROOT}/cmake/VixenWindowsGitTrust.cmake")

# A VIXEN lane and its Undertow consumer share a lane name under sibling
# .claude-worktrees directories. Publish the derived consumer root in the
# configure environment before libraries are added; Text and codegen both use
# that interface, and neither needs a hand-set UNDERTOW_ROOT.
option(VIXEN_AUTO_DERIVE_UNDERTOW_ROOT
    "Derive UNDERTOW_ROOT from the paired lane or pinned provider layout" ON)
if(NOT DEFINED ENV{UNDERTOW_ROOT} AND VIXEN_AUTO_DERIVE_UNDERTOW_ROOT)
    get_filename_component(_vixen_lane_root "${CMAKE_CURRENT_SOURCE_DIR}/.." ABSOLUTE)
    get_filename_component(_vixen_lane_name "${_vixen_lane_root}" NAME)
    get_filename_component(_vixen_worktrees_root "${_vixen_lane_root}" DIRECTORY)
    get_filename_component(_vixen_provider_repo "${_vixen_worktrees_root}" DIRECTORY)
    get_filename_component(_vixen_projects_root "${_vixen_provider_repo}" DIRECTORY)
    set(_undertow_lane_candidate
        "${_vixen_projects_root}/undertow/.claude-worktrees/${_vixen_lane_name}")
    set(_undertow_candidates
        "${_undertow_lane_candidate}"
        "${_vixen_projects_root}/undertow")
    # A checkout with the schema catalogue is not sufficient for the Text consumer: it also
    # needs the paired text shader interface. If the exact lane is not generated yet, choose a
    # complete provider from a sibling worktree instead of silently exporting an unusable root.
    file(GLOB _undertow_sibling_candidates LIST_DIRECTORIES true
        "${_vixen_projects_root}/undertow/.claude-worktrees/*")
    list(SORT _undertow_sibling_candidates)
    list(APPEND _undertow_candidates ${_undertow_sibling_candidates})
    foreach(_undertow_candidate IN LISTS _undertow_candidates)
        if(EXISTS "${_undertow_candidate}/core/src/Undertow.Authoring/Schema/schemas.json"
           AND EXISTS "${_undertow_candidate}/transpiled/textshader/Text/Text.g.h"
           AND EXISTS "${_undertow_candidate}/transpiled/textshader/Text/text.g.glsl")
            get_filename_component(_undertow_root_derived "${_undertow_candidate}" REALPATH)
            set(ENV{UNDERTOW_ROOT} "${_undertow_root_derived}")
            if("${_undertow_candidate}" STREQUAL "${_undertow_lane_candidate}")
                message(STATUS "[vixen] using paired Undertow lane: ${_undertow_root_derived}")
            elseif("${_undertow_candidate}" MATCHES "/undertow$" OR "${_undertow_candidate}" MATCHES "\\\\undertow$")
                message(STATUS "[vixen] using Undertow sibling with generated text shader interface: ${_undertow_root_derived}")
            else()
                message(STATUS "[vixen] using Undertow provider worktree with generated text shader interface: ${_undertow_root_derived}")
            endif()
            break()
        endif()
    endforeach()
endif()

set(Recipe_Name "VIXEN")

# Standalone entry point for the renderer's non-graphics dependency contract.
# It deliberately branches before Vulkan provisioning and the render/UI project is configured.
option(VIXEN_NATIVE_DEPENDENCIES_ONLY
    "Configure only VIXEN's native loader dependency composition target" OFF)
if(VIXEN_NATIVE_DEPENDENCIES_ONLY)
    project(VIXENNativeDependencies VERSION 1.0 LANGUAGES C CXX)
    set(CMAKE_CXX_STANDARD 23)
    set(CMAKE_CXX_STANDARD_REQUIRED ON)
    set(CMAKE_CXX_EXTENSIONS OFF)
    set(FETCHCONTENT_BASE_DIR "${CMAKE_BINARY_DIR}/_deps" CACHE PATH
        "Build-tree FetchContent sources for the native dependency provider")
    file(MAKE_DIRECTORY "${FETCHCONTENT_BASE_DIR}")
    vixen_trust_wsl_git_directory("${FETCHCONTENT_BASE_DIR}" CHILDREN)
    set(USE_PRECOMPILED_HEADERS OFF CACHE BOOL
        "Keep the native dependency provider independent of VIXEN library PCH settings")
    add_subdirectory(dependencies/native)
    return()
endif()

# ============================================================================
# Build Performance Optimizations
# ============================================================================

# Use Ninja generator for faster builds (if available)
# Run: cmake -G Ninja -B build
if(NOT CMAKE_GENERATOR)
    find_program(NINJA_EXECUTABLE ninja)
    if(NINJA_EXECUTABLE)
        set(CMAKE_GENERATOR "Ninja" CACHE STRING "CMake generator" FORCE)
        message(STATUS "Ninja found, using Ninja generator for faster builds")
    endif()
endif()

# Ccache/sccache support for faster rebuilds.
#
# ccache is preferred over sccache here specifically because MSVC precompiled headers
# (/Yc, /Yu, /Fp — used by target_precompile_headers() on most of this project's core
# libraries: Core, EventBus, CashSystem, GaiaArchetypes, GaiaVoxelWorld, Logger,
# RenderGraphCore) are UNCONDITIONALLY uncacheable under sccache (upstream: sccache
# routes /Fp and /Yc as TooHardPath in src/compiler/msvc.rs — open issue
# mozilla/sccache#978, unresolved since 2021, no roadmap commitment). Measured impact:
# a fresh worktree's clean build hit only 38.9% cache-hit rate under sccache, with
# /Fp (310 occurrences) as the single largest non-cacheable-reason bucket — i.e. every
# fresh worktree on this multi-worktree-agent machine was paying full uncached
# PCH-compile cost for 7 core libraries regardless of the shared FetchContent/sccache
# cache-dir config already being correct. ccache added real MSVC /Yc PCH support in
# 2024 (refined through 2025 point releases) and is the documented fix other CMake
# projects (e.g. Qt) use for this exact gap. If ccache isn't installed, fall back to
# sccache (better than nothing on the non-PCH majority of the build) rather than
# failing the configure.
option(USE_CCACHE "Use ccache/sccache for compilation caching" ON)
# On Windows the cache is shared by every tree (see VixenCompilerCache.cmake): the per-tree default
# below counts as "not set", so only an explicit -DVIXEN_COMPILER_CACHE_DIR=<dir> moves it.
set(_vixen_legacy_compiler_cache_dir "${CMAKE_BINARY_DIR}/_cache/compiler")
set(VIXEN_COMPILER_CACHE_DIR "${_vixen_legacy_compiler_cache_dir}" CACHE PATH
    "Directory for VIXEN compiler cache data (Windows: the default means the shared C:/ccache)")
# ccache sloppiness for the Windows launcher. Empty on purpose: pch_defines,time_macros makes ccache
# "use" MSVC /Yu compiles, but ccache 4.13.6 then compiles the preprocessed text and cl.exe fails with
# C1010 (measured 11-12: 271 targets failed). Its manual documents PCH for GCC/Clang only.
set(VIXEN_CCACHE_SLOPPINESS "" CACHE STRING "ccache sloppiness for the Windows launcher (comma list; empty = ccache default)")
# A /Yu compile is uncacheable under ccache ("could not use precompiled header": 331 of 1027 calls of a
# cold tree, 32%, each runs cl.exe uncached on every tree). With the compiler cache on, Windows builds
# compile without precompiled headers so those units are cached and shared like the rest.
option(VIXEN_CCACHE_DISABLE_PCH "Windows: build without precompiled headers when a compiler cache is active (PCH compiles are uncacheable)" ON)
if(USE_CCACHE)
    # Self-provisioning (Windows only — see ProvisionCcache.cmake): auto-downloads ccache into a
    # project-local cache if not already on PATH, same contract as Vulkan/gdb/windowing-deps
    # provisioning. Sets VIXEN_PROVISIONED_CCACHE_PROGRAM when a usable ccache is available
    # (system or provisioned); a no-op on non-Windows or if provisioning is disabled/fails.
    include("${VIXEN_ROOT}/cmake/ProvisionCcache.cmake" OPTIONAL)
    find_program(CCACHE_PROGRAM ccache)
    find_program(SCCACHE_PROGRAM sccache)

    if(VIXEN_PROVISIONED_CCACHE_PROGRAM)
        set(_vixen_compiler_cache_program "${VIXEN_PROVISIONED_CCACHE_PROGRAM}")
        set(_vixen_compiler_cache_env "CCACHE_DIR")
        set(_vixen_compiler_cache_kind "ccache")
        message(STATUS "Using ccache: ${VIXEN_PROVISIONED_CCACHE_PROGRAM} (preferred over sccache - caches MSVC PCH)")
    elseif(CCACHE_PROGRAM)
        set(_vixen_compiler_cache_program "${CCACHE_PROGRAM}")
        set(_vixen_compiler_cache_env "CCACHE_DIR")
        set(_vixen_compiler_cache_kind "ccache")
        message(STATUS "Using system ccache: ${CCACHE_PROGRAM}")
    elseif(SCCACHE_PROGRAM)
        set(_vixen_compiler_cache_program "${SCCACHE_PROGRAM}")
        set(_vixen_compiler_cache_env "SCCACHE_DIR")
        set(_vixen_compiler_cache_kind "sccache")
        message(STATUS "Found sccache: ${SCCACHE_PROGRAM} (ccache not found/provisioned - note: sccache cannot cache MSVC PCH compiles)")
    else()
        message(STATUS "ccache/sccache not found - install for faster rebuilds")
    endif()

    if(_vixen_compiler_cache_program)
        if(WIN32)
            include("${VIXEN_ROOT}/cmake/VixenCompilerCache.cmake")
            vixen_resolve_windows_compiler_cache_dir(${_vixen_compiler_cache_kind} _vixen_compiler_cache_path
                "${VIXEN_COMPILER_CACHE_DIR}" "${_vixen_legacy_compiler_cache_dir}"
                "$ENV{${_vixen_compiler_cache_env}}" "$ENV{SystemDrive}")
            vixen_compiler_cache_base_dir(_vixen_compiler_cache_base "${VIXEN_ROOT}" "$ENV{CCACHE_BASEDIR}")
            vixen_compiler_cache_launcher_env(_vixen_compiler_cache_env_list ${_vixen_compiler_cache_kind}
                "${_vixen_compiler_cache_path}" "${_vixen_compiler_cache_base}" "$ENV{CCACHE_MAXSIZE}"
                "${VIXEN_CCACHE_SLOPPINESS}")
            set(_vixen_compiler_launcher
                "${CMAKE_COMMAND};-E;env;${_vixen_compiler_cache_env_list};${_vixen_compiler_cache_program}")
            if(VIXEN_CCACHE_DISABLE_PCH)
                set(CMAKE_DISABLE_PRECOMPILE_HEADERS ON)
                message(STATUS "VIXEN compiler cache: precompiled headers off (VIXEN_CCACHE_DISABLE_PCH; /Yu compiles are uncacheable)")
            endif()
        else()
            set(_vixen_compiler_cache_path "${VIXEN_COMPILER_CACHE_DIR}/${_vixen_compiler_cache_kind}")
            set(_vixen_compiler_launcher "${_vixen_compiler_cache_program}")
        endif()
        foreach(_language C CXX)
            if(NOT DEFINED CMAKE_${_language}_COMPILER_LAUNCHER)
                set(CMAKE_${_language}_COMPILER_LAUNCHER "${_vixen_compiler_launcher}")
            endif()
        endforeach()
        if(WIN32)
            message(STATUS "VIXEN compiler cache data: ${_vixen_compiler_cache_path}")
            if(_vixen_compiler_cache_kind STREQUAL "ccache")
                message(STATUS "VIXEN compiler cache base_dir: ${_vixen_compiler_cache_base} (depend mode; trees under it share objects, checked by header content)")
            endif()
        endif()
    endif()
else()
    include("${VIXEN_ROOT}/cmake/VixenCompilerCache.cmake")
    vixen_clear_cached_compiler_cache_launchers()
endif()

# Unity builds - combine source files for faster compilation
option(USE_UNITY_BUILD "Use Unity builds for faster compilation" OFF)
if(USE_UNITY_BUILD)
    message(STATUS "Unity builds enabled - faster initial compilation")
    set(CMAKE_UNITY_BUILD ON)
    set(CMAKE_UNITY_BUILD_BATCH_SIZE 16)
endif()

# NOTE: the MSVC-specific block that used to live here (parallel compilation, linker warning
# suppression, job-pool cap) was DEAD CODE — `if(MSVC)` is never true before project() runs,
# since CMake hasn't done compiler detection yet at this point in the file. Confirmed live: a
# `message(STATUS "DEBUG_MARKER...")` placed at the very top of that block never printed in
# any configure, fresh or cached, direct `cmake --preset` or through build.bat. Moved into the
# existing post-project() `if(MSVC)` block below (same one Fix 4's /INCREMENTAL:NO fix already
# had to live in, for the identical reason) — see Worktree-Build-Artifact-Accumulation-Audit-
# 2026-07.md Fix 10 for the full story, including why this one had gone unnoticed even though
# it looked like it was working (CMake's own MSVC+Ninja default flags already include an
# equivalent of /MP, which is why compiles were still parallel despite this block never
# running — the /MP here was pure no-op duplication, not a broken feature).

# Generate compile_commands.json for better IDE integration
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# Precompiled headers option
option(USE_PRECOMPILED_HEADERS "Use precompiled headers" ON)

# Link-time optimization option (disable by default for faster debug builds)
option(USE_LTO "Enable link-time optimization (slower builds, faster runtime)" OFF)
if(USE_LTO)
    include(CheckIPOSupported)
    check_ipo_supported(RESULT ipo_supported OUTPUT ipo_error)
    if(ipo_supported)
        message(STATUS "Link-time optimization enabled")
        set(CMAKE_INTERPROCEDURAL_OPTIMIZATION TRUE)
    else()
        message(WARNING "LTO not supported: ${ipo_error}")
    endif()
endif()

# ============================================================================
# Build Configuration
# ============================================================================

# Configure build output directories to use temp for intermediate files
set(CMAKE_ARCHIVE_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/lib)
set(CMAKE_LIBRARY_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/lib)
# Final exes (and their runtime-adjacent files: PDB/ILK, logs, generated/sdi — all written
# CWD-relative to wherever the exe runs from, so they follow this directory automatically)
# live under the build dir, NOT the source tree, so `rm -rf build` reclaims everything in one
# shot instead of leaving multi-GB PDB/ILK files behind (see Worktree-Build-Artifact-
# Accumulation-Audit-2026-07.md Fix 2). RUNTIME_OUTPUT_DIRECTORY is set per-target below.
set(VIXEN_BINARIES_DIR ${CMAKE_BINARY_DIR}/binaries)
set(VIXEN_RUNTIME_CACHE_DIR "runtime-cache" CACHE STRING
    "Persistent runtime cache directory (relative paths resolve beside the executable at runtime)")
# Consumed only by libraries/Core/src/RuntimeCachePaths.cpp (a source-scoped definition there);
# keep the default relative so the compile definition cannot embed this build tree's path.

# AUTO_LOCATE_VULKAN - accepted value ON or OFF
# ON  - Use CMake to auto locate the Vulkan SDK.
# OFF - Vulkan SDK path can be specified manually. This is helpful to test the build on various Vulkan version.
option(AUTO_LOCATE_VULKAN "AUTO_LOCATE_VULKAN" ON)

# VULKAN_TRIMMED_BUILD - Build without full Vulkan SDK (headers only)
# ON  - Auto-fetch Vulkan headers if SDK not found, build only header-only components
# OFF - Require full Vulkan SDK with runtime libraries
option(VULKAN_TRIMMED_BUILD "Build with Vulkan headers only (no runtime libs)" OFF)

# Enable testing early so subprojects can use BUILD_TESTING
option(BUILD_TESTS "Build unit tests" ON)
option(VIXEN_RENDERER_BYTE_IDENTITY_TEST
    "Register the two-build renderer object byte-identity check (expensive; opt-in)" OFF)
if(BUILD_TESTS)
    set(BUILD_TESTING ON CACHE BOOL "Build tests" FORCE)
else()
    # BUILD_TESTS is the one switch: OFF must also stop dependencies' ctest/test targets
    set(BUILD_TESTING OFF CACHE BOOL "Build tests" FORCE)
endif()

# Enable code coverage (requires Debug build and GCC/Clang)
option(ENABLE_COVERAGE "Enable code coverage" OFF)
if(ENABLE_COVERAGE)
    if(CMAKE_BUILD_TYPE STREQUAL "Debug")
        message(STATUS "Code coverage enabled")
        set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} --coverage -fprofile-arcs -ftest-coverage")
        set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} --coverage -fprofile-arcs -ftest-coverage")
        set(CMAKE_EXE_LINKER_FLAGS "${CMAKE_EXE_LINKER_FLAGS} --coverage")
    else()
        message(WARNING "Coverage requires Debug build type. Set CMAKE_BUILD_TYPE=Debug")
    endif()
endif()

# Centralized debug build macro
# Automatically defined for Debug builds, can be used consistently across all code
if(CMAKE_BUILD_TYPE STREQUAL "Debug" OR CMAKE_CONFIGURATION_TYPES)
    add_compile_definitions(VIXEN_DEBUG_BUILD=1)
else()
    add_compile_definitions(VIXEN_DEBUG_BUILD=0)
endif()

# Benchmark-only measurement hooks.  Keep the keyword shared with Undertow's native-bench
# tooling so a benchmark selects the same instrumentation contract across the native layers.
option(UNDERSET_NATIVE_BENCHMARK
    "Compile benchmark/profiling hooks and diagnostic timing output" OFF)
if(UNDERSET_NATIVE_BENCHMARK)
    message(STATUS "Native benchmark instrumentation enabled (UNDERSET_NATIVE_BENCHMARK)")
    add_compile_definitions(UNDERSET_NATIVE_BENCHMARK=1)
else()
    add_compile_definitions(UNDERSET_NATIVE_BENCHMARK=0)
endif()

# Logger output is a compile-time facility. Release defaults to no output; Debug keeps the
# historical logger behavior unless a consumer explicitly overrides the option. The macros in
# LoggerMacros.h erase their message argument before preprocessing the call site when this is OFF.
set(_vixen_log_output_default OFF)
if(CMAKE_BUILD_TYPE STREQUAL "Debug" OR CMAKE_CONFIGURATION_TYPES)
    set(_vixen_log_output_default ON)
endif()
# A native-benchmark build needs the Prepare START / "prepared and ready to render" INFO pair (the
# Prepare total is measured end to end from it), so it keeps logger output on in Release. The
# compile-time level floor stays at its default (0) so DEBUG call sites and the logger tests keep
# their historical behavior; runtime filtering is VIXEN_LOG_LEVEL.
if(UNDERSET_NATIVE_BENCHMARK)
    set(_vixen_log_output_default ON)
endif()
option(VIXEN_LOG_OUTPUT "Compile VIXEN logger output and sinks" ${_vixen_log_output_default})
set(VIXEN_LOG_MIN_LEVEL "0" CACHE STRING "Compile-time minimum VIXEN log level (0=debug..4=critical)")
set_property(CACHE VIXEN_LOG_MIN_LEVEL PROPERTY STRINGS 0 1 2 3 4)
if(VIXEN_LOG_OUTPUT)
    add_compile_definitions(VIXEN_LOG_OUTPUT=1)
else()
    add_compile_definitions(VIXEN_LOG_OUTPUT=0)
endif()
add_compile_definitions(VIXEN_LOG_MIN_LEVEL=${VIXEN_LOG_MIN_LEVEL})

# Fail-scenario simulation (Inc 1): declarations, injection seams, and the live sweep harness.
# OFF by default — zero footprint in real builds (everything guarded compiles out). ON must be a
# global, consistent view (nodes, app, and tests all see the same macro expansion).
option(VIXEN_FAIL_SCENARIOS "Compile fail-scenario declarations, injection seams, and harness" OFF)
if(VIXEN_FAIL_SCENARIOS)
    add_compile_definitions(VIXEN_FAIL_SCENARIOS=1)
endif()

# Lock census (Core/LockCensus.h) — lock-free federation phase 0. ON swaps the frame-path mutex
# declarations for counting wrappers (acquisitions/contention/wait/hold per inventory family) and
# makes RenderGraph sample them per frame (summary at graph teardown; VIXEN_LOCK_CENSUS_CSV=<path>
# for a per-frame CSV). OFF (default) is a pure type alias: no wrapper, no counters, no code.
option(VIXEN_LOCK_CENSUS "Count/time mutex acquisitions per lock-inventory family on the frame path" OFF)
if(VIXEN_LOCK_CENSUS AND UNDERSET_NATIVE_BENCHMARK)
    message(STATUS "Lock census enabled (VIXEN_LOCK_CENSUS)")
    add_compile_definitions(VIXEN_LOCK_CENSUS=1)
elseif(VIXEN_LOCK_CENSUS)
    message(WARNING "VIXEN_LOCK_CENSUS requires UNDERSET_NATIVE_BENCHMARK; ignoring in normal builds")
endif()

# Descriptor resource lifecycle tracking (Debug/DescriptorResourceTracker.h) - records every
# DescriptorResourceEntry creation/extraction/bind event (source location, handle value, node
# name) into a thread-safe registry, with optional real-time console printing. Used to diagnose
# descriptor-write bugs (stale/null handles, binding mismatches) that are otherwise very hard to
# localize from a Release stack trace. Debug-only; compiles to zero-overhead no-ops otherwise, so
# it can never leak perf/verbosity into Release/RelWithDebInfo. Off by default even in Debug -
# opt in per debugging session (it's tens of thousands of events/run - see the header's own note).
option(VIXEN_ENABLE_DESCRIPTOR_TRACKING "Track DescriptorSetNode resource lifecycle events (Debug builds only)" OFF)
if(VIXEN_ENABLE_DESCRIPTOR_TRACKING)
    if(CMAKE_BUILD_TYPE STREQUAL "Debug")
        message(STATUS "Descriptor resource tracking enabled (VIXEN_DEBUG_DESCRIPTOR_TRACKING)")
        add_compile_definitions(VIXEN_DEBUG_DESCRIPTOR_TRACKING=1)
    else()
        message(WARNING "VIXEN_ENABLE_DESCRIPTOR_TRACKING requires Debug build type; ignoring "
                         "(current CMAKE_BUILD_TYPE=${CMAKE_BUILD_TYPE}). Set CMAKE_BUILD_TYPE=Debug.")
    endif()
endif()

# Self-provision Vulkan: download the prebuilt SDK into a cache if none is found, so a consumer only
# ever builds VIXEN (never installs Vulkan by hand). The legacy locate logic below then simply finds
# the provisioned SDK and sets VULKAN_PATH / VULKAN_TRIMMED_BUILD_ACTIVE as before.
include(cmake/ProvisionVulkan.cmake)
include(${CMAKE_CURRENT_SOURCE_DIR}/cmake/ProvisionWslVulkan.cmake)

# Detect (and optionally auto-provision) gdb — needed to get a real backtrace on the
# vixen-wsl-debug preset. Sets VIXEN_GDB_EXECUTABLE and the vixen_add_gdb_target() function.
include(cmake/ProvisionGdb.cmake)

# Reusable runtime-asset staging helper (vixen_stage_assets) for apps + consumers.
include(cmake/VixenAssets.cmake)
include(cmake/VixenCaptureRoot.cmake)
include(cmake/VixenTesting.cmake)
include(cmake/VixenGlyphBake.cmake)
include(cmake/VixenRecipeText.cmake)

# Configure-time AddNode<T>-call-site scan (vixen_generate_node_manifest) — drives scoped
# per-app RenderGraph node linkage (Graph-Derived-Node-Linkage-Spec-2026-07).
include(cmake/VixenNodeManifest.cmake)

# vixen_link_used_nodes() — links a target against only the RenderGraphNode_<Name> OBJECT
# libraries named in its generated node manifest (Inc-1 M4 scoped linkage).
include(cmake/VixenNodeLinkage.cmake)

if(AUTO_LOCATE_VULKAN)
	message(STATUS "Attempting auto locate Vulkan using CMake......")
	
	# Find Vulkan Path using CMake's Vulkan Module
	# This will return Boolean 'Vulkan_FOUND' indicating the status of find as success(ON) or fail(OFF).
	# Include directory path - 'Vulkan_INCLUDE_DIRS' and 'Vulkan_LIBRARY' with required libraries.
	find_package(Vulkan)
	
	# Try extracting VulkanSDK path from ${Vulkan_INCLUDE_DIRS}
	if (NOT ${Vulkan_INCLUDE_DIRS} STREQUAL "")
		set(VULKAN_PATH ${Vulkan_INCLUDE_DIRS})
		STRING(REGEX REPLACE "/[Ii]nclude" "" VULKAN_PATH ${VULKAN_PATH})
	endif()
		 
	if(NOT Vulkan_FOUND)
		# CMake may fail to locate the libraries but could be able to
		# provide some path in Vulkan SDK include directory variable
		# 'Vulkan_INCLUDE_DIRS', try to extract path from this.
		message(STATUS "Failed to locate Vulkan SDK, retrying again...")
		if(EXISTS "${VULKAN_PATH}")
			message(STATUS "Successfully located the Vulkan SDK: ${VULKAN_PATH}")
		else()
			# Vulkan SDK not found - offer trimmed build option
			if(VULKAN_TRIMMED_BUILD)
				message(STATUS "==========================================================")
				message(STATUS "Vulkan SDK not found, enabling TRIMMED BUILD mode")
				message(STATUS "Fetching Vulkan headers (no runtime libraries)")
				message(STATUS "Only header-only components will be built")
				message(STATUS "==========================================================")
				include(cmake/VulkanHeaders.cmake)
				set(VULKAN_TRIMMED_BUILD_ACTIVE TRUE)
			else()
				message(WARNING "Unable to locate Vulkan SDK.")
				message(WARNING "Options:")
				message(WARNING "  1. Install Vulkan SDK")
				message(WARNING "  2. Use -DVULKAN_TRIMMED_BUILD=ON to fetch headers only")
				message(WARNING "  3. Turn off auto locate: -DAUTO_LOCATE_VULKAN=OFF")
				message(FATAL_ERROR "Vulkan SDK required or use VULKAN_TRIMMED_BUILD")
			endif()
		endif()
	else()
		message(STATUS "Vulkan SDK found: ${VULKAN_PATH}")
		set(VULKAN_TRIMMED_BUILD_ACTIVE FALSE)
	endif()
else()
	message(STATUS "Attempting to locate Vulkan SDK using manual path......")
	set(VULKAN_SDK "C:/VulkanSDK")
	set(VULKAN_VERSION "1.4.321.1")
	set(VULKAN_PATH "${VULKAN_SDK}/${VULKAN_VERSION}")
	message(STATUS "Using manual specified path: ${VULKAN_PATH}")

	# Check if manual set path exists
	if(NOT EXISTS "${VULKAN_PATH}")
		if(VULKAN_TRIMMED_BUILD)
			message(STATUS "==========================================================")
			message(STATUS "Manual Vulkan path not found, enabling TRIMMED BUILD mode")
			message(STATUS "Fetching Vulkan headers (no runtime libraries)")
			message(STATUS "Only header-only components will be built")
			message(STATUS "==========================================================")
			include(cmake/VulkanHeaders.cmake)
			set(VULKAN_TRIMMED_BUILD_ACTIVE TRUE)
		else()
			message(WARNING "Unable to locate this Vulkan SDK path VULKAN_PATH: ${VULKAN_PATH}")
			message(WARNING "Options:")
			message(WARNING "  1. Install Vulkan SDK at correct path")
			message(WARNING "  2. Use -DVULKAN_TRIMMED_BUILD=ON to fetch headers only")
			message(WARNING "  3. Use AUTO_LOCATE_VULKAN=ON for automatic detection")
			message(FATAL_ERROR "Vulkan SDK required or use VULKAN_TRIMMED_BUILD")
		endif()
	else()
		set(VULKAN_TRIMMED_BUILD_ACTIVE FALSE)
	endif()
endif()

# BUILD_SPV_ON_COMPILE_TIME - accepted value ON or OFF
# ON - Reads the GLSL shader file and auto convert in SPIR-V form (.spv).
# This requires additional libraries support from VulkanSDK like
# SPIRV glslang OGLCompiler OSDependent HLSL.
# OFF - Only reads .spv files, which need to be compiled offline using
# glslangValidator.exe.
# For example: glslangValidator.exe <GLSL file name> -V -o <output fileneame in SPIR-V(.spv) form>

# Disable SPV compile in trimmed mode (requires glslang libraries)
if(VULKAN_TRIMMED_BUILD_ACTIVE)
	set(BUILD_SPV_ON_COMPILE_TIME OFF)
	message(STATUS "BUILD_SPV_ON_COMPILE_TIME disabled (trimmed build mode)")
else()
	option(BUILD_SPV_ON_COMPILE_TIME "BUILD_SPV_ON_COMPILE_TIME" ON)
endif()

if(BUILD_SPV_ON_COMPILE_TIME AND NOT VULKAN_TRIMMED_BUILD_ACTIVE)
	# Preprocessor flag allows the solution to use glslang library functions
	add_definitions(-DAUTO_COMPILE_GLSL_TO_SPV)

	# GLSL - use vulkan SDK's glslang library for compiling GLSL to SPIR-V
	# This does not require offline conversion of GLSL shader to SPIR-V(.spv) form.
	# Modern Vulkan SDK has glslang in Include directory. The Linux SDK uses a
	# lowercase include/ directory, so accept either casing (Include first, which
	# keeps the Windows lookup unchanged).
	set(GLSLANGDIR "${VULKAN_PATH}/Include/glslang")
	if(NOT EXISTS "${VULKAN_PATH}/Include/glslang" AND EXISTS "${VULKAN_PATH}/include/glslang")
		set(GLSLANGDIR "${VULKAN_PATH}/include/glslang")
	endif()

	get_filename_component(GLSLANG_PREFIX "${GLSLANGDIR}" ABSOLUTE)

	# Check if glslang directory exists
	if(NOT EXISTS "${GLSLANG_PREFIX}")
		message ("Fatal Error: glslang directory not found in Vulkan SDK path: ${GLSLANG_PREFIX}.")
		message ("Note: glslang headers are expected in ${VULKAN_PATH}/Include/glslang or ${VULKAN_PATH}/include/glslang")
	endif()

	# Include the glslang directory (the parent Include directory is already included below)
	# No need to include_directories here as it's already done at line 115

	# If compiling GLSL to SPV using we need the following libraries
	# Modern Vulkan SDK includes these in Lib directory
	set (GLSLANG_LIBS SPIRV glslang OSDependent glslang-default-resource-limits SPIRV-Tools SPIRV-Tools-opt)

	# Generate the list of files to link, per flavor. The "d"-suffixed debug
	# libraries (e.g. SPIRVd) only exist in the LunarG *Windows* SDK; the Linux
	# SDK ships a single unsuffixed library per name.
	foreach(x ${GLSLANG_LIBS})
		if(WIN32)
			list (APPEND VULKAN_LIB_LIST debug ${x}d optimized ${x})
		else()
			list (APPEND VULKAN_LIB_LIST ${x})
		endif()

	endforeach()

	# Modern Vulkan SDK has libraries in Lib directory (not glslang/build subdirectories)
	# No additional link_directories needed - already configured at line 125
endif()

# Specify a suitable project name.
# VERSION is the single source of truth for VIXEN's version (AR#13): it populates
# PROJECT_VERSION*, which feeds both the generated <VixenVersion.h> (cmake/VixenVersion.h.in)
# and the find_package(VIXEN) package-version file (cmake/VixenInstall.cmake).
# One read-only copy of every third-party source per node. The store installs its own CMake provider
# (undertow: `toolstack native-sources install`); without a store, dependencies are fetched as before.
if(DEFINED ENV{UNDERSET_SOURCE_STORE})
    set(_vixen_source_store "$ENV{UNDERSET_SOURCE_STORE}")
elseif(CMAKE_HOST_WIN32)
    set(_vixen_source_store "$ENV{SystemDrive}/vixen-sources")
elseif(DEFINED ENV{XDG_CACHE_HOME})
    set(_vixen_source_store "$ENV{XDG_CACHE_HOME}/underset/native-sources")
else()
    set(_vixen_source_store "$ENV{HOME}/.cache/underset/native-sources")
endif()
if(EXISTS "${_vixen_source_store}/SharedSources.cmake")
    list(APPEND CMAKE_PROJECT_TOP_LEVEL_INCLUDES "${_vixen_source_store}/SharedSources.cmake")
endif()

project(${Recipe_Name} VERSION 0.1.0)

# Keep the language mode consistent for every target, including small tools and tests that do not
# inherit a library's PUBLIC compile features.  In particular, filesystem and the C++17 syntax
# used by the closure and run-data tests must not depend on each target remembering its own flag.
set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# Windows headers can arrive through Vulkan before the optional central PCH.
# Preserve ordinary C++ min/max semantics in both PCH and non-PCH builds.
if(WIN32)
    add_compile_definitions("$<$<COMPILE_LANGUAGE:CXX>:NOMINMAX=>")
endif()

# The CapabilityGraph owns build-time capability evaluation as well as runtime resolution. The
# configure probe compiles that graph with its Vulkan loader dependency and asks it to emit the
# constexpr header consumed by all VIXEN targets.
set(VIXEN_CAPABILITY_BUILD_MODE "FULL" CACHE STRING
    "CapabilityGraph binding mode: FULL keeps every node runtime-bound; PERSONALIZED binds to this device")
set_property(CACHE VIXEN_CAPABILITY_BUILD_MODE PROPERTY STRINGS FULL PERSONALIZED)
string(TOUPPER "${VIXEN_CAPABILITY_BUILD_MODE}" VIXEN_CAPABILITY_BUILD_MODE)
if(NOT VIXEN_CAPABILITY_BUILD_MODE STREQUAL "FULL" AND
   NOT VIXEN_CAPABILITY_BUILD_MODE STREQUAL "PERSONALIZED")
    message(FATAL_ERROR "VIXEN_CAPABILITY_BUILD_MODE must be FULL or PERSONALIZED (got '${VIXEN_CAPABILITY_BUILD_MODE}')")
endif()
set(VIXEN_PRODUCT_VARIANT "default" CACHE STRING "Product variant recorded by CapabilityGraph")

set(_vixen_capability_config_header "${CMAKE_BINARY_DIR}/generated/CapabilityGraphBuildConfig.h")
file(MAKE_DIRECTORY "${CMAKE_BINARY_DIR}/generated")
unset(_vixen_capability_probe_compiled CACHE)
unset(_vixen_capability_probe_result CACHE)
unset(_vixen_capability_probe_compiled)
unset(_vixen_capability_probe_result)

# The configure probe must query the same Dozen adapter that the WSL test and run environment uses.
if(VIXEN_WSL_DZN_ICD AND (NOT DEFINED ENV{VK_ICD_FILENAMES} OR "$ENV{VK_ICD_FILENAMES}" STREQUAL ""))
    set(ENV{VK_ICD_FILENAMES} "${VIXEN_WSL_DZN_ICD}")
endif()

try_run(_vixen_capability_probe_result _vixen_capability_probe_compiled
    SOURCES
        "${VIXEN_ROOT}/libraries/VulkanResources/src/CapabilityGraphConfigureProbe.cpp"
        "${VIXEN_ROOT}/libraries/VulkanResources/src/CapabilityGraph.cpp"
    CMAKE_FLAGS
        "-DCMAKE_CXX_STANDARD:STRING=23"
        "-DINCLUDE_DIRECTORIES:STRING=${VIXEN_ROOT}/libraries/VulkanResources/include;${CMAKE_BINARY_DIR}/generated"
    COMPILE_DEFINITIONS -DVIXEN_CAPABILITY_CONFIGURE_PROBE=1
    LINK_LIBRARIES Vulkan::Vulkan
    ARGS
        "${_vixen_capability_config_header}"
        "${VIXEN_CAPABILITY_BUILD_MODE}"
        "${CMAKE_SYSTEM_NAME}"
        "${CMAKE_SYSTEM_PROCESSOR}"
        "${CMAKE_CXX_COMPILER_ID}"
        "${CMAKE_CXX_COMPILER_VERSION}"
        "${VIXEN_PRODUCT_VARIANT}"
    COMPILE_OUTPUT_VARIABLE _vixen_capability_probe_compile_output
    RUN_OUTPUT_VARIABLE _vixen_capability_probe_run_output)
if(NOT _vixen_capability_probe_compiled)
    message(FATAL_ERROR
        "CapabilityGraph configure probe failed to compile:\n${_vixen_capability_probe_compile_output}")
endif()
if(NOT "${_vixen_capability_probe_result}" STREQUAL "0")
    message(FATAL_ERROR
        "CapabilityGraph configure probe failed (${_vixen_capability_probe_result}):\n${_vixen_capability_probe_run_output}")
endif()
message(STATUS "[CapabilityGraph] ${VIXEN_CAPABILITY_BUILD_MODE} mode; generated ${_vixen_capability_config_header}")
if(_vixen_capability_probe_run_output)
    message(STATUS "[CapabilityGraph] ${_vixen_capability_probe_run_output}")
endif()

# ============================================================================
# msbuild ninja job pool (task #29): no two MSBuild-entering custom commands may
# ============================================================================
# run concurrently anywhere in the composite graph. Every engine codegen check/regen
# (engine/VIXEN/codegen/CMakeLists.txt) and undertow's own codegen check/regen +
# undertow_codegen_tool build (vixen/codegen/CMakeLists.txt) invoke `dotnet build`/
# `dotnet run --project` against the SAME Yeroket CodegenTool project. Two concurrent
# MSBuild invocations race on that project's obj/bin (GenerateDepsFile IOException on
# deps.json, MSB4018) — proven live in wave-46's composite finals (two failed runs).
# A single capacity=1 ninja pool serializes every such command process-wide.
#
# This file runs both standalone (VIXEN as the top-level project) and as a subdirectory
# of the undertow super-build (vixen/CMakeLists.txt's add_subdirectory(engine/VIXEN)),
# and undertow's OWN vixen/codegen/CMakeLists.txt also needs this same pool for its own
# dotnet-invoking targets. set_property(GLOBAL PROPERTY JOB_POOLS ...) REPLACES the
# whole list (not additive) unless APPEND is used, and even APPEND errors ninja on an
# exact-duplicate pool name ("duplicate pool 'msbuild'") if declared twice — so this is
# a function + a global marker property, callable from any configure path, safe to call
# more than once.
function(vixen_ensure_msbuild_job_pool)
    get_property(_vixen_msbuild_pool_done GLOBAL PROPERTY VIXEN_MSBUILD_JOB_POOL_DEFINED)
    if(_vixen_msbuild_pool_done)
        return()
    endif()
    set_property(GLOBAL APPEND PROPERTY JOB_POOLS msbuild=1)
    set_property(GLOBAL PROPERTY VIXEN_MSBUILD_JOB_POOL_DEFINED TRUE)
endfunction()
vixen_ensure_msbuild_job_pool()

# MSVC parallel build PDB fix (must be right after project())
if(MSVC)
    set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} /FS")
    # A preset or command line that sets CMAKE_CXX_FLAGS replaces CMake's MSVC defaults, dropping
    # /EHsc and /GR (C4530 in the SVO precompiled header). Re-add them when absent so overrides
    # only need to carry their own extra flags (T-2822).
    foreach(_vixen_required_cxx_flag /EHsc /GR)
        string(FIND "${CMAKE_CXX_FLAGS}" "${_vixen_required_cxx_flag}" _vixen_flag_pos)
        if(_vixen_flag_pos EQUAL -1)
            set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} ${_vixen_required_cxx_flag}")
        endif()
    endforeach()
    set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} /FS")

    # Disable incremental linking (must ALSO be right after project() — CMake only sets its
    # own /INCREMENTAL default into CMAKE_*_LINKER_FLAGS_DEBUG inside project() itself, so an
    # earlier set() here gets silently clobbered; confirmed live, .ilk kept generating until
    # this moved below project()). This is a Ninja + sccache workflow, not MSBuild/Visual-
    # Studio-IDE incremental rebuild, so /INCREMENTAL's only benefit (fast re-link after
    # touching one .cpp in an active IDE session) doesn't apply; the actual iteration-speed
    # lever here is sccache's object cache (see USE_CCACHE above). Cost was real: ~350MB .ilk
    # per exe, x3 exes, x every worktree/preset that got built (Worktree-Build-Artifact-
    # Accumulation-Audit-2026-07.md Fix 4). /INCREMENTAL:NO also implies no .ilk is written at
    # all, so this is a pure win, not a size/speed tradeoff.
    foreach(_vixen_linker_flags_var
            CMAKE_EXE_LINKER_FLAGS_DEBUG
            CMAKE_SHARED_LINKER_FLAGS_DEBUG
            CMAKE_MODULE_LINKER_FLAGS_DEBUG)
        string(REGEX REPLACE "/INCREMENTAL[^ ]*" "" ${_vixen_linker_flags_var} "${${_vixen_linker_flags_var}}")
        set(${_vixen_linker_flags_var} "${${_vixen_linker_flags_var}} /INCREMENTAL:NO")
    endforeach()

    add_compile_options(/MP)  # Multi-processor compilation

    # Cap concurrent LINK jobs separately from compile jobs (Ninja job pool). Link is the
    # RSS-heavy step for this project's debug builds — measured 400-500MB per link.exe with
    # /Z7 embedded debug info (Fix 4) — so running as many links in parallel as cores (ninja's
    # default, matching -j/--parallel) is what actually made the whole machine stutter under
    # load, not the compile step. VIXEN_MAX_PARALLEL_LINKS overrides; default is a conservative
    # fraction of logical cores (see Worktree-Build-Artifact-Accumulation-Audit-2026-07.md
    # Fix 10 for the reasoning and measurements this is based on).
    if(DEFINED ENV{VIXEN_MAX_PARALLEL_LINKS})
        set(_vixen_max_parallel_links $ENV{VIXEN_MAX_PARALLEL_LINKS})
    else()
        cmake_host_system_information(RESULT _vixen_logical_cores QUERY NUMBER_OF_LOGICAL_CORES)
        math(EXPR _vixen_max_parallel_links "(${_vixen_logical_cores} + 3) / 4")
        if(_vixen_max_parallel_links LESS 1)
            set(_vixen_max_parallel_links 1)
        endif()
    endif()
    # APPEND, not replace: a bare set_property(GLOBAL PROPERTY JOB_POOLS ...) REPLACES the
    # whole pool list and silently clobbered the msbuild pool declared at the top of this
    # file (ninja: "unknown pool name 'msbuild'" on every MSVC configure — the WSL/gcc path
    # never enters this block, which is why only Windows builds died). Exactly the trap the
    # msbuild-pool comment above warns about.
    set_property(GLOBAL APPEND PROPERTY JOB_POOLS "link_pool=${_vixen_max_parallel_links}")
    set(CMAKE_JOB_POOL_LINK "link_pool")
    message(STATUS "Capping concurrent link jobs at ${_vixen_max_parallel_links} (override with VIXEN_MAX_PARALLEL_LINKS)")

    # Suppress warnings from third-party libraries
    # Use CMAKE_*_LINKER_FLAGS for compatibility with CMake < 3.13
    set(CMAKE_EXE_LINKER_FLAGS "${CMAKE_EXE_LINKER_FLAGS} /ignore:4099 /NOLOGO")
    set(CMAKE_SHARED_LINKER_FLAGS "${CMAKE_SHARED_LINKER_FLAGS} /ignore:4099 /NOLOGO")
    set(CMAKE_STATIC_LINKER_FLAGS "${CMAKE_STATIC_LINKER_FLAGS} /ignore:4099 /NOLOGO")

    # Suppress warnings from external headers (angle-bracket includes)
    add_compile_options(
        /external:W0           # Suppress all warnings from external headers
        /external:anglebrackets # Treat <> includes as external
    )

    # Suppress common third-party compile warnings
    add_compile_options(
        /wd4100  # Unreferenced formal parameter
        /wd4189  # Local variable initialized but not referenced
        /wd4244  # Conversion warnings
        /wd4267  # Size_t conversion warnings
    )

    message(STATUS "MSVC multi-processor compilation enabled")
    message(STATUS "MSVC linker warnings suppressed (LNK4099: missing PDB files)")
    message(STATUS "MSVC compile warnings suppressed for third-party libs (4100, 4189, 4244, 4267)")
endif()

# ============================================================================
# Third-Party Dependencies
# ============================================================================
# Keep FetchContent in the build tree by default so a fresh worktree has isolated dependency
# sources and build outputs. A shared cache is an explicit opt-in through either environment
# variable or an existing -DFETCHCONTENT_BASE_DIR cache entry. Only set it when VIXEN is the
# top-level project: a parent super-build (e.g. UNDERTOW's vixen/ add_subdirectory) already owns
# this cache-wide setting and must not be overridden by an inner add_subdirectory.
if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    # cmd.exe keeps the space in `set VAR=path && cmake`, yielding "path /glm-subbuild/..." (T-6879,
    # T-4347). Trim surrounding whitespace so a stray separator cannot split the cache path.
    foreach(_vixen_fc_var VIXEN_FETCHCONTENT_CACHE FETCHCONTENT_BASE_DIR)
        set(_vixen_fc_env_${_vixen_fc_var} "")
        if(DEFINED ENV{${_vixen_fc_var}})
            string(STRIP "$ENV{${_vixen_fc_var}}" _vixen_fc_trimmed)
            if(NOT _vixen_fc_trimmed STREQUAL "$ENV{${_vixen_fc_var}}")
                message(WARNING "${_vixen_fc_var} had leading/trailing whitespace ('$ENV{${_vixen_fc_var}}') "
                    "in VIXEN/CMakeLists.txt; using '${_vixen_fc_trimmed}'. In cmd.exe write "
                    "`set VAR=path&& cmake ...` (no space before &&).")
            endif()
            set(_vixen_fc_env_${_vixen_fc_var} "${_vixen_fc_trimmed}")
        endif()
    endforeach()
    if(NOT _vixen_fc_env_VIXEN_FETCHCONTENT_CACHE STREQUAL "")
        set(FETCHCONTENT_BASE_DIR "${_vixen_fc_env_VIXEN_FETCHCONTENT_CACHE}" CACHE PATH "FetchContent base directory" FORCE)
    elseif(NOT _vixen_fc_env_FETCHCONTENT_BASE_DIR STREQUAL "")
        set(FETCHCONTENT_BASE_DIR "${_vixen_fc_env_FETCHCONTENT_BASE_DIR}" CACHE PATH "FetchContent base directory" FORCE)
    else()
        if(DEFINED CACHE{FETCHCONTENT_BASE_DIR})
            get_property(_vixen_fetchcontent_existing CACHE FETCHCONTENT_BASE_DIR PROPERTY VALUE)
        else()
            set(_vixen_fetchcontent_existing "")
        endif()

        # Migrate the historical implicit shared-cache default once. An explicit cache value
        # (including a local path) survives later CMake regeneration unchanged.
        if(WIN32)
            set(_vixen_legacy_fetchcontent_default "C:/vixen-fetchcontent-cache")
        else()
            set(_vixen_legacy_fetchcontent_default "$ENV{HOME}/.cache/vixen-fetchcontent-cache")
        endif()
        if(NOT DEFINED CACHE{FETCHCONTENT_BASE_DIR} OR
           "${_vixen_fetchcontent_existing}" STREQUAL "${_vixen_legacy_fetchcontent_default}")
            set(FETCHCONTENT_BASE_DIR "${CMAKE_BINARY_DIR}/_deps" CACHE PATH
                "Worktree-local FetchContent source and build directory" FORCE)
        endif()
    endif()
    unset(_vixen_fetchcontent_existing)
    unset(_vixen_legacy_fetchcontent_default)
    file(MAKE_DIRECTORY "${FETCHCONTENT_BASE_DIR}")
    vixen_trust_wsl_git_directory("${FETCHCONTENT_BASE_DIR}" CHILDREN)
    message(STATUS "FetchContent base directory: ${FETCHCONTENT_BASE_DIR}")
endif()

# Normalize file/debug/macro paths before both dependencies and engine targets
# are declared. Cache location/base_dir/limits stay caller-controlled.
include("${VIXEN_ROOT}/cmake/VixenCompilerPaths.cmake")
vixen_configure_compiler_paths()

# All FetchContent and external library setup moved to dependencies/
include("${VIXEN_ROOT}/cmake/VixenRuntimeDlls.cmake")

add_subdirectory(dependencies)

# Set CTest's Vulkan loader environment from the same paths configure selected for builds. The
# suite helpers below apply these values to discovered cases, avoiding caller-side exports.
vixen_configure_ctest_gpu_environment(VIXEN_CTEST_GPU_ENVIRONMENT)
vixen_write_gpu_environment_script("${CMAKE_BINARY_DIR}/vixen-gpu-env.sh" ${VIXEN_CTEST_GPU_ENVIRONMENT})

# enable_testing() must precede any add_subdirectory() that calls add_test(),
# or CMake silently drops those tests from CTest — libraries/ and application/
# below both register tests, so this has to run before them, not in the
# TESTING INFRASTRUCTURE section near the bottom of this file.
if(BUILD_TESTS)
    enable_testing()
    # CTest resource spec (slots of the `gpu` resource) lands in DartConfiguration.tcl via CTest.
    vixen_configure_gpu_resource_spec()
    include(CTest)
    if(UNIX AND NOT APPLE)
        add_subdirectory(tools/gpu-witness-layer)
    endif()
    vixen_schedule_test_class_finalize()
endif()

# Suppress warnings from external dependencies
set(CMAKE_WARN_DEPRECATED OFF CACHE BOOL "Suppress deprecation warnings" FORCE)
set(CMAKE_SUPPRESS_DEVELOPER_WARNINGS ON CACHE BOOL "Suppress developer warnings" FORCE)

# Add any required preprocessor definitions here
add_definitions(-DVK_ENABLE_BETA_EXTENSIONS)

# Platform surface handling is cross-platform via GLFW (glfwCreateWindowSurface +
# glfwGetRequiredInstanceExtensions select the platform surface at build/runtime), so no
# VK_USE_PLATFORM_* surface define is set here.

# vulkan-1 library for build Vulkan application.
# Note: Do NOT use set() here as it would overwrite glslang libraries if they were added above
if(NOT DEFINED VULKAN_LIB_LIST)
	set(VULKAN_LIB_LIST "")
endif()

if(${CMAKE_SYSTEM_NAME} MATCHES "Windows")
	# "vulkan-1" is the Windows import-lib name for the loader. On other
	# platforms the loader (libvulkan.so) is provided via the Vulkan::Vulkan
	# target, linked transitively by the core libraries, so no by-name entry.
	list(APPEND VULKAN_LIB_LIST "vulkan-1")

	# Include Vulkan header files from Vulkan SDK
	include_directories(AFTER ${VULKAN_PATH}/include)

	# Link directory for vulkan-1 and the glslang libraries
	link_directories(${VULKAN_PATH}/Bin;${VULKAN_PATH}/Lib;)
else()
	# Ensure the loader resolves for executables that consume VULKAN_LIB_LIST
	# even if they don't otherwise pull a Vulkan::Vulkan-linked library.
	if(TARGET Vulkan::Vulkan)
		list(APPEND VULKAN_LIB_LIST Vulkan::Vulkan)
	endif()

	# The glslang/SPIRV-Tools static libraries (added by-name to VULKAN_LIB_LIST
	# above) live in <sdk>/lib on the Linux SDK; make them findable by the linker.
	link_directories(${VULKAN_PATH}/lib)
endif()

# ============================================================================
# SHADER ASSETS
# ============================================================================
# Global shader source directory - GLSL files compiled by applications
# (dir is lowercase 'shaders'; capital 'Shaders' broke case-sensitive filesystems, e.g. Linux/WSL)
add_subdirectory(shaders)

# ============================================================================
# LIBRARY STRUCTURE FOR INCREMENTAL COMPILATION
# ============================================================================
# Each component is a separate static library with proper CMake target-based dependencies
# Changing one component won't force recompilation of others

add_subdirectory(libraries)

# sn-gpumem1: the GPU ledger layer (resident allocations, per-frame uploads), benchmark tooling on Windows only.
if(UNDERSET_NATIVE_BENCHMARK AND WIN32)
    add_subdirectory(tools/gpu-ledger-layer)
endif()

# Config-struct codegen golden gate (no-ops without dotnet). Opt-out with -DVIXEN_CODEGEN_GATE=OFF.
option(VIXEN_CODEGEN_GATE "Run the config-struct codegen golden check" ON)
if(VIXEN_CODEGEN_GATE)
    add_subdirectory(codegen)
endif()

# No-new-mutex declaration gate (lock-free federation phase 0, design §5 / OD-11): changed inputs run
# scripts/check-no-new-mutex.sh, which fails when libraries/ or application/ gains a mutex declaration
# not pinned (with its inventory family) in scripts/no-new-mutex.allowlist. Needs bash + python3;
# silently skipped where either is absent (a plain MSVC shell) — run it from WSL/CI there.
option(VIXEN_NO_NEW_MUTEX_GATE "Check changed sources for undeclared mutex declarations" ON)
include("${VIXEN_ROOT}/cmake/VixenChecks.cmake")
# Windows installs a WSL `bash.exe` alias under WindowsApps before Git Bash on PATH.  That
# alias cannot consume the native `C:/...` paths passed by Ninja, so prefer Git Bash for the
# source-only gates when it is installed; WSL/CI keeps the ordinary PATH lookup.
if(WIN32)
    find_program(_VIXEN_GIT_BASH NAMES bash
        PATHS "C:/Program Files/Git/bin" "C:/Program Files/Git/usr/bin"
        NO_DEFAULT_PATH)
    if(_VIXEN_GIT_BASH)
        set(VIXEN_GATE_BASH "${_VIXEN_GIT_BASH}" CACHE FILEPATH "Bash launcher for source-only gates" FORCE)
    else()
        find_program(VIXEN_GATE_BASH NAMES bash)
    endif()
else()
    find_program(VIXEN_GATE_BASH NAMES bash)
endif()
if(VIXEN_NO_NEW_MUTEX_GATE)
    find_program(VIXEN_GATE_PYTHON3 NAMES python3)
    if(VIXEN_GATE_BASH AND VIXEN_GATE_PYTHON3)
        set(_mutex_inputs)
        foreach(_extension h hpp hxx cpp c cc cxx inl ipp ixx)
            file(GLOB_RECURSE _mutex_sources CONFIGURE_DEPENDS
                "${VIXEN_ROOT}/libraries/*.${_extension}"
                "${VIXEN_ROOT}/application/*.${_extension}")
            list(FILTER _mutex_sources EXCLUDE REGEX "/tests/")
            list(APPEND _mutex_inputs ${_mutex_sources})
        endforeach()
        vixen_add_checked_target(no_new_mutex_check ALL
            COMMAND ${VIXEN_GATE_BASH} "${CMAKE_CURRENT_SOURCE_DIR}/scripts/check-no-new-mutex.sh"
                    --root "${CMAKE_CURRENT_SOURCE_DIR}/.."
            DEPENDS ${_mutex_inputs} "${VIXEN_ROOT}/scripts/check-no-new-mutex.sh"
                "${VIXEN_ROOT}/scripts/no-new-mutex.allowlist"
            COMMENT "no-new-mutex declaration gate (scripts/check-no-new-mutex.sh)"
            VERBATIM)
    else()
        message(STATUS "no-new-mutex gate skipped: bash/python3 not found (run scripts/check-no-new-mutex.sh from WSL/CI)")
    endif()
endif()

# Raw lane evidence guard: committed Markdown reports may retain linked explanatory images, but
# logs, captures, CSV dumps, and temporary evidence directories must stay in the external evidence store.
option(VIXEN_RAW_EVIDENCE_GATE "Reject newly committed raw logs and captures" ON)
if(VIXEN_RAW_EVIDENCE_GATE)
    find_program(VIXEN_RAW_EVIDENCE_PYTHON3 NAMES python3)
    if(VIXEN_GATE_BASH AND VIXEN_RAW_EVIDENCE_PYTHON3)
        vixen_add_checked_target(raw_evidence_check ALL
            COMMAND ${VIXEN_GATE_BASH} "${CMAKE_CURRENT_SOURCE_DIR}/scripts/check-raw-evidence.sh"
                    --root "${CMAKE_CURRENT_SOURCE_DIR}/.."
            DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/scripts/check-raw-evidence.sh"
                    "${CMAKE_CURRENT_SOURCE_DIR}/../.gitignore"
            COMMENT "raw lane evidence guard (scripts/check-raw-evidence.sh)"
            VERBATIM)
    else()
        message(STATUS "raw evidence guard skipped: bash or python3 not found (run scripts/check-raw-evidence.sh from WSL/CI)")
    endif()
endif()

# Keep the tracked Python tooling surface on the R878 shrink ratchet.  This is a source-only
# check, so it remains useful on the WSL/CI side even when native C++ targets are unavailable.
option(VIXEN_PYTHON_LINES_GATE "Reject growth of tracked Python tooling" ON)
if(VIXEN_PYTHON_LINES_GATE)
    if(VIXEN_GATE_BASH AND EXISTS "${VIXEN_ROOT}/tools/check-python-lines.sh")
        vixen_add_checked_target(python_lines_check ALL
            COMMAND ${VIXEN_GATE_BASH} "${VIXEN_ROOT}/tools/check-python-lines.sh"
                    --root "${CMAKE_CURRENT_SOURCE_DIR}/.."
            DEPENDS "${VIXEN_ROOT}/tools/check-python-lines.sh"
            COMMENT "tracked Python line ratchet (tools/check-python-lines.sh)"
            VERBATIM)
    else()
        message(STATUS "Python line ratchet skipped: bash or tools/check-python-lines.sh not found")
    endif()
endif()

# Windows SDK headers define short, un-namespaced macros such as near/far/min/max.  A declaration
# using one of those spellings compiles on Linux and then fails only when MSVC sees the same header
# graph.  Keep this source-only scan cheap and make it part of every normal build and pre-commit run.
option(VIXEN_WINDOWS_IDENTIFIER_GATE "Reject declarations that collide with Windows SDK macros" ON)
if(VIXEN_WINDOWS_IDENTIFIER_GATE)
    set(_windows_identifier_inputs)
    foreach(_extension h hpp hxx cpp c cc cxx inl ipp ixx)
        file(GLOB_RECURSE _windows_identifier_sources CONFIGURE_DEPENDS
            "${VIXEN_ROOT}/*.${_extension}")
        list(APPEND _windows_identifier_inputs ${_windows_identifier_sources})
    endforeach()
    list(FILTER _windows_identifier_inputs EXCLUDE REGEX "/(third_party|build|archive|generated|Vixen-Docs)/")
    list(REMOVE_DUPLICATES _windows_identifier_inputs)
    vixen_add_checked_target(windows_identifier_check ALL
        COMMAND "${CMAKE_COMMAND}"
                "-DVIXEN_WINDOWS_IDENTIFIER_ROOT=${VIXEN_ROOT}"
                -P "${VIXEN_ROOT}/cmake/check-windows-identifiers.cmake"
        DEPENDS ${_windows_identifier_inputs}
                "${VIXEN_ROOT}/cmake/check-windows-identifiers.cmake"
        COMMENT "Windows SDK identifier collision gate"
        VERBATIM)
endif()

get_property(_vixen_check_targets GLOBAL PROPERTY VIXEN_CHECK_TARGETS)
add_custom_target(vixen_codegen_checks)
add_dependencies(vixen_codegen_checks ${_vixen_check_targets})

# ============================================================================
# GENERATED VERSION HEADER (AR#13)
# ============================================================================
# <VixenVersion.h> generated from project()'s VERSION (single source of truth) and put on
# RenderGraphCore's PUBLIC include path, so VIXEN's own TUs and any consumer linking
# Vixen::RenderGraph (the INTERFACE facade → RenderGraphCore) can #include <VixenVersion.h>.
# (RenderGraph is now an INTERFACE library and cannot take PUBLIC include dirs directly;
# Core's PUBLIC include propagates through the facade to every consumer and to Nodes.)
# The matching install() (into the SDK include dir) lives in cmake/VixenInstall.cmake;
# INSTALL_INTERFACE include is already the flattened include/ injected there, so the
# installed header resolves for consumers.
configure_file(
    ${CMAKE_CURRENT_SOURCE_DIR}/cmake/VixenVersion.h.in
    ${CMAKE_BINARY_DIR}/generated/include/VixenVersion.h
    @ONLY)
target_include_directories(RenderGraphCore PUBLIC
    $<BUILD_INTERFACE:${CMAKE_BINARY_DIR}/generated/include>)

# ============================================================================
# CONSUMABLE ARTIFACT (AR#2)
# ============================================================================
# Unified install(EXPORT VixenTargets) + VIXENConfig.cmake so an external host
# (UNDERTOW) can find_package(VIXEN) and link Vixen::* . Must follow the
# libraries subdir so every exported target exists. Standalone builds only —
# when VIXEN is add_subdirectory'd into a super-build the host owns install.
option(VIXEN_INSTALL_EXPORT "Generate the install(EXPORT)/find_package(VIXEN) consumable artifact (AR#2)" OFF)
if(VIXEN_INSTALL_EXPORT AND CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    include(cmake/VixenInstall.cmake)
endif()

# ============================================================================
# APPLICATION EXECUTABLES
# ============================================================================
# All application entry points and executables
add_subdirectory(application)

if(BUILD_TESTS)
    get_property(_rendergraph_svo_build_targets GLOBAL PROPERTY VIXEN_RENDERGRAPH_SVO_BUILD_TARGETS)
    if(_rendergraph_svo_build_targets)
        # Capture fixture setup tests launch the real main app and editor, so the aggregate
        # verification build includes both producers as well as the suite test executables.
        if(TARGET VIXEN)
            list(APPEND _rendergraph_svo_build_targets VIXEN)
        endif()
        if(TARGET vixen_editor)
            list(APPEND _rendergraph_svo_build_targets vixen_editor)
        endif()
        if(TARGET vixen_gpu_witness_layer)
            list(APPEND _rendergraph_svo_build_targets vixen_gpu_witness_layer)
        endif()
        list(REMOVE_DUPLICATES _rendergraph_svo_build_targets)
        add_custom_target(rendergraph_svo_tests)
        add_dependencies(rendergraph_svo_tests ${_rendergraph_svo_build_targets})
        message(STATUS "RenderGraph/SVO verification target available: rendergraph_svo_tests")
    endif()
endif()

# ============================================================================
# TESTING INFRASTRUCTURE
# ============================================================================
# Note: GoogleTest is fetched early (near top of file) so all subdirectories can use it.
# enable_testing() itself now runs right after add_subdirectory(dependencies)
# above (it must precede libraries/application so their add_test() calls
# register). This section just adds the root-level tests directory.

if(BUILD_TESTS)
    # Add root-level tests subdirectory (if it exists)
    # Note: Subdirectories (RenderGraph, ShaderManagement, etc.) add their own tests
    if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/tests)
        add_subdirectory(tests)
    endif()

    message(STATUS "Unit tests enabled - use 'ctest' or 'make test' to run")
else()
    message(STATUS "Unit tests disabled - use -DBUILD_TESTS=ON to enable")
endif()
# PCH declarations are complete now, including the application and test targets.
vixen_cache_compatible_pch("${VIXEN_ROOT}")

# ============================================================================
# Code Coverage Target (for VS Code Coverage Gutters)
# ============================================================================
if(ENABLE_COVERAGE)
    add_custom_target(coverage
        COMMAND ${CMAKE_COMMAND} -E echo "Running tests with coverage..."
        COMMAND ${CMAKE_CTEST_COMMAND} --verbose --output-on-failure
        COMMAND ${CMAKE_COMMAND} -E echo "Generating coverage report..."
        COMMAND lcov --capture --directory . --output-file coverage.info
        COMMAND lcov --remove coverage.info '/usr/*' '*/build/_deps/*' --output-file coverage.info
        COMMAND genhtml coverage.info --output-directory coverage_html
        COMMAND ${CMAKE_COMMAND} -E echo "Coverage report generated in coverage_html/"
        WORKING_DIRECTORY ${CMAKE_BINARY_DIR}
        COMMENT "Generating code coverage report"
    )
    
    add_custom_target(coverage-clean
        COMMAND find . -name "*.gcda" -delete
        COMMAND find . -name "*.gcno" -delete
        COMMAND rm -f coverage.info
        COMMAND rm -rf coverage_html
        WORKING_DIRECTORY ${CMAKE_BINARY_DIR}
        COMMENT "Cleaning coverage data"
    )
endif()

vixen_write_test_executable_manifest()

# CompileTimeResourceSystem tests moved to RenderGraph/tests/
# (See RenderGraph/tests/CMakeLists.txt for test configuration)

# ============================================================================
# Visual Studio Solution Organization
# ============================================================================
# Set VIXEN as the startup project in Visual Studio
set_property(DIRECTORY ${VIXEN_ROOT} PROPERTY VS_STARTUP_PROJECT VIXEN)
