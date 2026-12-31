# Regen + golden gate for the config-struct codegen. Only active when dotnet is
# available (D8: normal builds compile committed artifacts; only regen needs .NET).
# Canonical schemas live in config-schemas/; codegen is done by the Yeroket
# kernel-codegen tool (D5: the tool lives in Yeroket, config is authored here).
#
# KI-015: both dotnet and the Yeroket repo are resolved from the user home. On a
# WINDOWS-side configure `$ENV{HOME}` is empty (Windows uses USERPROFILE), so a
# bare `$ENV{HOME}/...` hint silently missed and the drift guards were skipped
# WITHOUT WARNING — a Windows build then looked "guarded" while the generated
# headers were never checked. Fix: probe several home candidates for both the
# tool and dotnet, keep the -DYEROKET_ROOT= override, and make EVERY not-found
# path a loud message(WARNING) that names the guard as DISABLED. (The Yeroket
# repo is WSL-only on this machine, so a Windows configure legitimately can't
# reach it — but that must be surfaced, not swallowed.)

# Candidate user-home roots, most-specific first. Any may be empty; EXISTS filters.
set(_home_candidates "$ENV{HOME}" "$ENV{USERPROFILE}")
# On a Windows configure, probe the current user's WSL home so the WSL-side clone
# is still reachable when \\wsl$ is mounted (no-op when it isn't).
if(DEFINED ENV{USERNAME})
    list(APPEND _home_candidates "//wsl$/Ubuntu/home/$ENV{USERNAME}" "//wsl.localhost/Ubuntu/home/$ENV{USERNAME}")
endif()

# Prefer the PATH-selected launcher first. Environment-managed launchers can supply runtime
# libraries or other host configuration that a raw binary under ~/.dotnet does not provide.
# On Windows, prefer the native dotnet.exe discovered by the native toolchain setup over a
# WSL dotnet inherited through WSL interop. Keep home/system locations as fallback for
# standalone installs that are not on PATH.
set(_dotnet_hints "")
foreach(_h IN LISTS _home_candidates)
    if(_h)
        list(APPEND _dotnet_hints "${_h}/.dotnet")
    endif()
endforeach()
set(_vixen_windows_dotnet "")
if(WIN32)
    find_program(_vixen_windows_dotnet NAMES dotnet.exe
        HINTS "$ENV{DOTNET_ROOT}"
        PATHS "$ENV{ProgramFiles}/dotnet")
endif()
find_program(_vixen_dotnet_on_path NAMES dotnet)
set(_vixen_dotnet_is_home_fallback FALSE)
foreach(_h IN LISTS _dotnet_hints)
    if(VIXEN_DOTNET STREQUAL "${_h}/dotnet" OR VIXEN_DOTNET STREQUAL "${_h}/dotnet.exe")
        set(_vixen_dotnet_is_home_fallback TRUE)
    endif()
endforeach()
set(_vixen_dotnet_is_wsl_path FALSE)
if(VIXEN_DOTNET MATCHES "wsl" OR VIXEN_DOTNET MATCHES "^/")
    set(_vixen_dotnet_is_wsl_path TRUE)
endif()
if(WIN32 AND _vixen_windows_dotnet AND (NOT VIXEN_DOTNET OR _vixen_dotnet_is_wsl_path))
    # A native configure may inherit the WSL dotnet from the caller's PATH or from a
    # previous build-tree cache. Replace only those auto-discovered WSL values; an
    # explicit native -DVIXEN_DOTNET remains caller-controlled.
    set(VIXEN_DOTNET "${_vixen_windows_dotnet}" CACHE FILEPATH
        "Dotnet executable used by VIXEN codegen" FORCE)
elseif(_vixen_dotnet_on_path AND (NOT VIXEN_DOTNET OR _vixen_dotnet_is_home_fallback))
    # Refresh an old auto-discovered ~/.dotnet cache entry as well as preferring PATH
    # on a new configure. Explicit custom VIXEN_DOTNET paths remain caller-controlled.
    set(VIXEN_DOTNET "${_vixen_dotnet_on_path}" CACHE FILEPATH "Dotnet executable used by VIXEN codegen" FORCE)
endif()
if(NOT VIXEN_DOTNET)
    find_program(VIXEN_DOTNET NAMES dotnet
        HINTS ${_dotnet_hints}
        PATHS "/usr/bin" "/usr/local/bin" "/usr/share/dotnet" "C:/Program Files/dotnet")
endif()
if(NOT VIXEN_DOTNET)
    message(WARNING "[codegen] KI-015: dotnet not found (searched ${_dotnet_hints} + system paths) — "
        "codegen regen/golden DRIFT GUARD DISABLED; committed generated headers are used as-is and "
        "will NOT be checked against their canonical schemas this configure. Pass -DVIXEN_DOTNET=<path> "
        "or run the WSL-side configure to enable the guard.")
    return()
endif()

set(_cg "${CMAKE_CURRENT_SOURCE_DIR}")

# WSLENV /p presents a WSL checkout to native CMake as a Windows path.  Keep
# the normalized form for CONFIGURE_DEPENDS globs; raw backslashes become
# CMake escape sequences when VerifyGlobs.cmake is generated.
set(_undertow_root_cmake "")
if(DEFINED ENV{UNDERTOW_ROOT} AND NOT "$ENV{UNDERTOW_ROOT}" STREQUAL "")
    file(TO_CMAKE_PATH "$ENV{UNDERTOW_ROOT}" _undertow_root_cmake)
endif()

# Keep this option available when codegen is embedded directly rather than
# configured through the VIXEN top-level project; the top-level project derives
# and exports the root before adding libraries and this subdirectory.
option(VIXEN_AUTO_DERIVE_UNDERTOW_ROOT
    "Derive UNDERTOW_ROOT from the paired lane or pinned provider layout" ON)
if(NOT _undertow_root_cmake AND VIXEN_AUTO_DERIVE_UNDERTOW_ROOT)
    get_filename_component(_vixen_lane_root "${CMAKE_CURRENT_SOURCE_DIR}/../.." ABSOLUTE)
    get_filename_component(_vixen_lane_name "${_vixen_lane_root}" NAME)
    get_filename_component(_vixen_worktrees_root "${_vixen_lane_root}" DIRECTORY)
    get_filename_component(_vixen_provider_repo "${_vixen_worktrees_root}" DIRECTORY)
    get_filename_component(_vixen_projects_root "${_vixen_provider_repo}" DIRECTORY)
    set(_undertow_lane_candidate
        "${_vixen_projects_root}/undertow/.claude-worktrees/${_vixen_lane_name}")
    set(_undertow_sibling_candidates
        "${_undertow_lane_candidate}"
        "${_vixen_projects_root}/undertow")
    foreach(_undertow_candidate IN LISTS _undertow_sibling_candidates)
        if(EXISTS "${_undertow_candidate}/core/src/Undertow.Authoring/Schema/schemas.json")
            get_filename_component(_undertow_root_cmake "${_undertow_candidate}" REALPATH)
            if("${_undertow_candidate}" STREQUAL "${_undertow_lane_candidate}")
                message(STATUS "[codegen] using paired Undertow lane: ${_undertow_root_cmake}")
            else()
                message(STATUS "[codegen] using Undertow sibling for pinned VIXEN provider: ${_undertow_root_cmake}")
            endif()
            break()
        endif()
    endforeach()
endif()

# R918: Underset catalogue data reaches VIXEN only as data (the pack contract / AppFlow.appflow
# loader). AppFlow.g.h and ViewNounId.g.h derive from VIXEN-owned schemas only
# (codegen/appflow-schemas, codegen/view-schemas); no Undertow schemas.json is discovered here.

# --- OctreeConfig via the Yeroket kernel-codegen tool (D5: config outside Yeroket, tool in Yeroket) ---
# Every drift guard consumes the reviewed, immutable kernel pin. Reuse a locked
# archive outside tracked directories; never check out the user's kernel clone.
include("${VIXEN_ROOT}/cmake/VixenKernelSnapshot.cmake")
include("${VIXEN_ROOT}/cmake/VixenChecks.cmake")
# A federation super-build supplies the one kernel provider already resolved by
# Undertow's provider-root contract. Keep the standalone pin below for direct
# VIXEN builds, but never let a nested VIXEN configure silently select a second
# kernel when the parent has already declared one.
set(VIXEN_KERNEL_PROVIDER_ROOT "" CACHE PATH
    "Federation kernel provider checkout replacing VIXEN's standalone kernel pin")
set(VIXEN_KERNEL_PROVIDER_REVISION "" CACHE STRING
    "Exact Git revision expected at VIXEN_KERNEL_PROVIDER_ROOT")
set(VIXEN_KERNEL_PROVIDER_REPOSITORY "" CACHE STRING
    "Repository used for the federation kernel provider")
if(NOT VIXEN_KERNEL_PROVIDER_ROOT STREQUAL "")
    get_filename_component(_vixen_kernel_provider_root "${VIXEN_KERNEL_PROVIDER_ROOT}" REALPATH)
    if(NOT EXISTS "${_vixen_kernel_provider_root}/Packages/com.yeroket.utility.kernel-framework/CodegenTool~/CodegenTool.csproj")
        message(FATAL_ERROR
            "VIXEN: federation kernel provider is missing CodegenTool~/CodegenTool.csproj: "
            "${_vixen_kernel_provider_root}")
    endif()
    if(NOT VIXEN_KERNEL_PROVIDER_REVISION MATCHES "^[0-9a-f]+$")
        message(FATAL_ERROR
            "VIXEN: VIXEN_KERNEL_PROVIDER_REVISION must be a full lowercase SHA when "
            "VIXEN_KERNEL_PROVIDER_ROOT is set")
    endif()
    string(LENGTH "${VIXEN_KERNEL_PROVIDER_REVISION}" _vixen_kernel_provider_revision_length)
    if(NOT _vixen_kernel_provider_revision_length EQUAL 40)
        message(FATAL_ERROR
            "VIXEN: VIXEN_KERNEL_PROVIDER_REVISION must be a full 40-character SHA when "
            "VIXEN_KERNEL_PROVIDER_ROOT is set")
    endif()
    execute_process(
        COMMAND git -C "${_vixen_kernel_provider_root}" rev-parse HEAD
        RESULT_VARIABLE _vixen_kernel_provider_revision_rc
        OUTPUT_VARIABLE _vixen_kernel_provider_actual_revision
        ERROR_VARIABLE _vixen_kernel_provider_revision_error
        OUTPUT_STRIP_TRAILING_WHITESPACE
    )
    if(NOT _vixen_kernel_provider_revision_rc EQUAL 0)
        message(FATAL_ERROR
            "VIXEN: cannot verify federation kernel provider ${_vixen_kernel_provider_root}: "
            "${_vixen_kernel_provider_revision_error}")
    endif()
    if(NOT "${_vixen_kernel_provider_actual_revision}" STREQUAL "${VIXEN_KERNEL_PROVIDER_REVISION}")
        message(FATAL_ERROR
            "VIXEN: federation kernel provider revision mismatch: declared "
            "${VIXEN_KERNEL_PROVIDER_REVISION}, fetched ${_vixen_kernel_provider_actual_revision} "
            "at ${_vixen_kernel_provider_root}")
    endif()
    if(VIXEN_KERNEL_PROVIDER_REPOSITORY STREQUAL "")
        set(VIXEN_KERNEL_PROVIDER_REPOSITORY "https://github.com/Lint111/Yeroket-Fantasy.git")
    endif()
    set(YEROKET_ROOT "${_vixen_kernel_provider_root}" CACHE PATH
        "Federation kernel provider root supplied by the parent build" FORCE)
    message(STATUS "[codegen] using federation kernel provider: ${_vixen_kernel_provider_root} "
        "(${VIXEN_KERNEL_PROVIDER_REVISION})")
endif()
# Not cached: a cached root would hide a later YEROKET_ROOT environment value.
vixen_resolve_yeroket_root("${_home_candidates}" YEROKET_ROOT)
# This is the standalone VIXEN pin. The recipe GPU ABI supplies the input
# count and reads a body-specific range of the fenced frame.
# Recipe compilation consumes parameter words, kernel reachability and shared root operators.
set(_vixen_tracked_yeroket_kernel_sha "8e0c03a85339eb2bdf02ead563647042753be706")
if(NOT VIXEN_KERNEL_PROVIDER_REVISION STREQUAL "")
    set(_vixen_tracked_yeroket_kernel_sha "${VIXEN_KERNEL_PROVIDER_REVISION}")
endif()
set(VIXEN_KERNEL_YEROKET_KERNEL_TRACKED_SHA "${_vixen_tracked_yeroket_kernel_sha}" CACHE INTERNAL
    "Tracked Yeroket kernel SHA retained by the codegen cache janitor" FORCE)
unset(YEROKET_KERNEL_SHA CACHE)
vixen_select_kernel_sha("${_vixen_tracked_yeroket_kernel_sha}" YEROKET_KERNEL_SHA "${YEROKET_ROOT}")
vixen_record_kernel_pin("${CMAKE_BINARY_DIR}/vixen-kernel-pin.json"
    "${_vixen_tracked_yeroket_kernel_sha}" "${YEROKET_KERNEL_SHA}")
vixen_kernel_snapshot("${YEROKET_ROOT}" "${YEROKET_KERNEL_SHA}" _yk_root)

set(_yk_tool "${_yk_root}/Packages/com.yeroket.utility.kernel-framework/CodegenTool~")
set(_channel_kinds "${_yk_root}/Packages/com.yeroket.utility.kernel-framework/Runtime/Channels")
set(_out_channel_vocabulary_cpp "${VIXEN_ROOT}/libraries/SVO/include/Generated/VoxelChannelVocabulary.g.h")
set(_out_channel_vocabulary_glsl "${VIXEN_ROOT}/shaders/Generated/VoxelChannelVocabulary.glsl")
set(_recipe_simd_build_output
    "${CMAKE_BINARY_DIR}/generated/include/Recipe/generated/RecipeSimd.g.hpp")
set(_recipe_eval_dispatch_build_output
    "${CMAKE_BINARY_DIR}/generated/include/Recipe/generated/SdfRecipeEvalDispatch.g.inc")
set(_recipe_tape_committed "${VIXEN_ROOT}/libraries/SVO/shaders/recipe/RecipeTapeEval.g.glsl")
set(_recipe_tape_build_dir "${CMAKE_CURRENT_BINARY_DIR}/recipe-tape")
set(_recipe_tape_build_output "${_recipe_tape_build_dir}/RecipeTapeEval.g.glsl")
set(_recipe_simd_input_files
    "${_yk_root}/Packages/com.utility.graph-framework/Runtime/VM/SDFInstruction.cs"
    "${_yk_root}/Packages/com.utility.sdf/Runtime/Kernels/SdfCoreKernels.cs"
    "${_yk_root}/Packages/com.utility.sdf/Runtime/Kernels/GlyphOutlineSegment.cs"
    "${_yk_root}/Packages/com.utility.sdf/Runtime/Kernels/DeterministicHashKernels.cs"
    "${_yk_root}/Packages/com.utility.sdf/Runtime/Kernels/TypedRecipeValueKernels.cs")
set(_schema_gpu_source "${_cg}/gpu-schemas")
set(_schema_gpu_systems "${_cg}/gpu-systems")
# AA kernel callables (R619.1): inlined into the GPU systems, C++ face for the resolve tests.
set(_schema_aa_callables "${_cg}/aa-callables")
# Recipe LOD band choice (R860 RL0, R619.1): inlined into TileBinPrepareSystem, C++ face for SVO.
set(_schema_lod_callables "${_cg}/lod-callables")
set(_schema_recipe_callables "${_cg}/recipe-callables")
# How a light weakens with distance (R619.1): inlined into the shade systems, GLSL face for LightEvaluation.glsl.
set(_schema_light_callables "${_cg}/light-callables")
set(_schema_transport "${_cg}/transport")
set(_schema_gpu_generated "${_cg}/generated/gpu")
set(_schema_gpu_staged "${CMAKE_CURRENT_BINARY_DIR}/gpu-schema-source")
set(_schema_kernel_runtime "${_yk_root}/Packages/com.yeroket.utility.kernel-framework/Runtime")
set(_schema_kernel_schema "${_schema_kernel_runtime}/Schema")
# Native runtime headers of the pinned kernel (<yeroket/settings_record.h>), consumed by the
# generated render settings store. Defined here because the snapshot path is resolved here;
# libraries/ links it by name (resolved at generate time).
vixen_add_kernel_native_headers(vixen_kernel_native_headers "${_schema_kernel_runtime}/Native")
set(_undertow_core_src "")
if(_undertow_root_cmake)
    set(_undertow_core_src "${_undertow_root_cmake}/core/src")
endif()
set(_schema_content_declarations "")
set(_schema_content_generated "")
if(_undertow_core_src)
    set(_candidate_content_declarations "${_undertow_core_src}/Undertow.Content.Core.Declarations")
    set(_candidate_content_generated "${_undertow_core_src}/Undertow.Content/Generated")
    if(IS_DIRECTORY "${_candidate_content_declarations}")
        set(_schema_content_declarations "${_candidate_content_declarations}")
    endif()
    if(IS_DIRECTORY "${_candidate_content_generated}")
        set(_schema_content_generated "${_candidate_content_generated}")
    endif()
endif()
set(_frame_targets_campaign_lineage "")
set(_frame_targets_pending_migrations "")
if(_undertow_core_src)
    set(_candidate_campaign_lineage "${_undertow_core_src}/Undertow.Sim/SaveHistory/lineage.json")
    if(EXISTS "${_candidate_campaign_lineage}")
        set(_frame_targets_campaign_lineage "${_candidate_campaign_lineage}")
    endif()
    set(_candidate_pending_migrations "${_undertow_core_src}/Undertow.Content/Migrations/Pending")
    if(IS_DIRECTORY "${_candidate_pending_migrations}")
        set(_frame_targets_pending_migrations "${_candidate_pending_migrations}")
    endif()
endif()
set(_schema_sim_framework "${_undertow_core_src}/Undertow.Sim.Framework")
set(_out_gpu_schema_json "${_schema_gpu_generated}/frame-targets.schemas.json")
set(_out_gpu_kind_cs "${_schema_gpu_generated}/FrameTargets.g.cs")
# R879.4: the schema type manifest of the vixen: kinds; the GPU-system compilation reads it to treat
# those row types as schema kinds (derived std430 facets), and the struct faces below are derived from it.
set(_out_gpu_kind_manifest_cs "${_schema_gpu_generated}/SchemaTypeManifest.g.cs")
# The vixen: kinds the GPU schema document carries: frame targets and the RL0 band rows (R860).
set(_gpu_schema_closure_roots
    "Vixen.Codegen.Gpu.FrameTargets"
    "Vixen.Codegen.Gpu.InstanceRecipe"
    "Vixen.Codegen.Gpu.RecipeLodBand"
    "Vixen.Codegen.Gpu.InstanceBand")
# R859 (QC2): the render-domain AppFlow settings. Declarations live beside their render modules
# (R675.1); the closure over them feeds the kernel settings wizard module (--settings-config).
set(_schema_settings_source "${VIXEN_ROOT}/application/main/modules")
set(_schema_settings_staged "${CMAKE_CURRENT_BINARY_DIR}/settings-schema-source")
set(_out_settings_schema_json "${_cg}/generated/settings/render-settings.schemas.json")
set(_settings_codegen_config "${_cg}/settings.codegen.config.json")
set(_out_settings_header "${VIXEN_ROOT}/libraries/RenderGraph/include/Generated/RenderSettings.g.h")
set(_out_settings_cpp "${VIXEN_ROOT}/libraries/RenderGraph/src/Generated/RenderSettings.g.cpp")
# The frame-target GPU composition emits one runner manifest and one GLSL file per
# declared system. The runner reads the manifest; no C++ schedule header is generated.
set(_out_gpu_systems_manifest "${VIXEN_ROOT}/shaders/Generated/GpuSystems.manifest.json")
set(_out_gpu_systems_glsl_dir "${VIXEN_ROOT}/shaders/Generated")
set(_out_render_systems_header "${VIXEN_ROOT}/libraries/RenderGraph/include/Generated/RenderSystems.g.h")
set(_out_render_systems_glsl "${VIXEN_ROOT}/shaders/Generated/RenderSystems.glsl")
set(_out_render_system_types_glsl "${VIXEN_ROOT}/shaders/Generated/RenderSystemTypes.glsl")
set(_out_render_systems_json "${VIXEN_ROOT}/shaders/Generated/RenderSystems.g.json")

# FrameTargets is a renderer-owned schema projection. Its source closure is
# intentionally independent of Undertow's full core/src tree; keep the paired
# consumer path only for diagnostics when its provider pin has moved ahead of
# the VIXEN codegen pin.
set(_frame_targets_undertow_note "")
set(_frame_targets_pin_note "")
if(_undertow_root_cmake AND EXISTS "${_undertow_root_cmake}/toolchain/providers/kernel.pin")
    set(_frame_targets_undertow_note " | paired Undertow source ${_undertow_root_cmake}")
    file(STRINGS "${_undertow_root_cmake}/toolchain/providers/kernel.pin" _undertow_kernel_pin_lines
        REGEX "^sha:[ \\t]*[0-9a-fA-F]{40}")
    if(_undertow_kernel_pin_lines)
        list(GET _undertow_kernel_pin_lines 0 _undertow_kernel_pin_line)
        string(REGEX REPLACE "^sha:[ \\t]*" "" _undertow_kernel_pin "${_undertow_kernel_pin_line}")
        if(NOT _undertow_kernel_pin STREQUAL "${YEROKET_KERNEL_SHA}")
            execute_process(
                COMMAND git -C "${YEROKET_ROOT}" merge-base --is-ancestor
                    "${YEROKET_KERNEL_SHA}" "${_undertow_kernel_pin}"
                RESULT_VARIABLE _vixen_pin_is_older
                OUTPUT_QUIET ERROR_QUIET)
            if(_vixen_pin_is_older EQUAL 0)
                set(_frame_targets_pin_note
                    " | VIXEN kernel pin ${YEROKET_KERNEL_SHA} is older than the Undertow tree pin ${_undertow_kernel_pin} | "
                    "fix by updating VIXEN's tracked pin to ${_undertow_kernel_pin} or pairing Undertow to the VIXEN pin")
            else()
                set(_frame_targets_pin_note
                    " | VIXEN kernel pin ${YEROKET_KERNEL_SHA} does not match the Undertow tree pin ${_undertow_kernel_pin} | "
                    "fix by pairing Undertow to the VIXEN pin or updating VIXEN's tracked pin to the paired tree")
            endif()
        endif()
    endif()
endif()
string(SHA256 _gpu_systems_stack_hash "vixen:frame-targets")
string(SUBSTRING "${_gpu_systems_stack_hash}" 0 16 _gpu_systems_stack_hash)
if(EXISTS "${_yk_tool}/CodegenTool.csproj")
    # All drift guards invoke the same CodegenTool project. Parallel `dotnet run`
    # processes race while MSBuild copies the shared output DLLs, so serialize
    # check targets without constraining the native compile/link pool.
    set_property(GLOBAL APPEND PROPERTY JOB_POOLS vixen_codegen=1)
    # KI-015 (execution half): a Windows configure may explicitly select a WSL-only dotnet
    # reached via a \\wsl$ mount — that lets CMake *see* the path, but ninja's cmd.exe cannot
    # execute a Linux ELF at a UNC path. Bridge through wsl.exe only for that explicit WSL
    # launcher. A provisioned native Windows dotnet runs directly on C:/ paths, even when the
    # pinned source repository itself is visible through a WSL UNC share.
    # Kernel tool restores use only the configured package sources. A machine-wide NuGet
    # fallback folder (the Visual Studio installer writes one, and can leave it behind without
    # the folder) otherwise fails every fresh restore with NU1301. The override names an empty
    # folder owned by this build tree: NuGet reads "clear" from the command line as a path.
    set(_codegen_need_wsl_bridge FALSE)
    if(WIN32 AND (VIXEN_DOTNET MATCHES "wsl" OR VIXEN_DOTNET MATCHES "^/"))
        set(_codegen_need_wsl_bridge TRUE)
    endif()
    set(_codegen_fallback_folder "${CMAKE_CURRENT_BINARY_DIR}/nuget-no-fallback")
    file(MAKE_DIRECTORY "${_codegen_fallback_folder}")
    set(_codegen_restore_args "-p:RestoreFallbackFolders=${_codegen_fallback_folder}")
    set(_frame_targets_campaign_lineage_run "${_frame_targets_campaign_lineage}")
    set(_frame_targets_pending_migrations_run "${_frame_targets_pending_migrations}")

    if(_codegen_need_wsl_bridge)
        find_program(WSL_EXE NAMES wsl wsl.exe)
        if(NOT WSL_EXE)
            message(WARNING "[codegen] KI-015: tool/dotnet resolved to a WSL-only path (${_yk_tool}) "
                "but wsl.exe was not found — codegen regen/golden DRIFT GUARD DISABLED on this "
                "Windows configure; committed generated artifacts are used as-is. Install the "
                "'Windows Subsystem for Linux' feature (wsl.exe on PATH) or run the WSL-side configure.")
            return()
        endif()
        if(WIN32 AND NOT "$ENV{LOCALAPPDATA}" STREQUAL "")
            file(TO_CMAKE_PATH "$ENV{LOCALAPPDATA}" _local_app_data)
            vixen_ninja_visible_launcher("${WSL_EXE}" "${_local_app_data}/Microsoft/WindowsApps" _wsl_exe)
            if(NOT _wsl_exe STREQUAL "${WSL_EXE}")
                message(STATUS "[codegen] using ${_wsl_exe} as the WSL launcher: Ninja cannot stat ${WSL_EXE}")
                set(WSL_EXE "${_wsl_exe}" CACHE FILEPATH "WSL launcher for codegen checks" FORCE)
            endif()
        endif()
        # Resolve the WSL-side dotnet by asking WSL itself, rather than trying to reverse-parse
        # VIXEN_DOTNET's UNC form — deterministic and survives whatever hint matched above.
        execute_process(
            COMMAND ${WSL_EXE} --cd / -e bash -lc "command -v dotnet || echo \$HOME/.dotnet/dotnet"
            OUTPUT_VARIABLE _wsl_dotnet
            OUTPUT_STRIP_TRAILING_WHITESPACE)
        if(NOT _wsl_dotnet)
            message(WARNING "[codegen] KI-015: wsl.exe found but could not resolve a WSL-side dotnet — "
                "codegen regen/golden DRIFT GUARD DISABLED. Run the WSL-side configure to enable it.")
            return()
        endif()
        # ${VIXEN_ROOT}/... args are Windows paths (C:/...) on this configure; the WSL tool
        # needs them as /mnt/c/... — translate once via wslpath and reuse for every target below.
        function(_codegen_to_wsl_path win_path out_var)
            # pushd maps a WSL UNC worktree to a drive so cmd.exe can link native
            # targets. WSL does not know those temporary drive mappings. Expand
            # the drive to its UNC share before asking wslpath to translate it.
            string(REPLACE "\\" "/" _path "${win_path}")
            set(_native_path "${_path}")
            if(_path MATCHES "^([A-Za-z]):/(.*)$")
                set(_drive "${CMAKE_MATCH_1}")
                set(_relative "${CMAKE_MATCH_2}")
                get_property(_queried GLOBAL PROPERTY "_vixen_wsl_drive_${_drive}_queried")
                if(NOT _queried)
                    execute_process(
                        COMMAND powershell -NoProfile -NonInteractive -Command
                            "(Get-PSDrive -Name '${_drive}' -ErrorAction SilentlyContinue).DisplayRoot"
                        OUTPUT_VARIABLE _share OUTPUT_STRIP_TRAILING_WHITESPACE
                        RESULT_VARIABLE _drive_result)
                    if(NOT _drive_result EQUAL 0)
                        message(FATAL_ERROR "[codegen] cannot resolve Windows drive ${_drive} for ${win_path}")
                    endif()
                    string(REPLACE "\\" "/" _share "${_share}")
                    set_property(GLOBAL PROPERTY "_vixen_wsl_drive_${_drive}" "${_share}")
                    set_property(GLOBAL PROPERTY "_vixen_wsl_drive_${_drive}_queried" TRUE)
                endif()
                get_property(_share GLOBAL PROPERTY "_vixen_wsl_drive_${_drive}")
                if(_share)
                    set(_path "${_share}/${_relative}")
                endif()
            endif()
            # All source/output arguments share only a few drive/share roots.
            # Translate those once instead of spawning WSL for every artifact.
            if(NOT _path MATCHES "^(//[^/]+/[^/]+|[A-Za-z]:)(/.*)?$")
                message(FATAL_ERROR "[codegen] expected an absolute Windows path: ${win_path}")
            endif()
            set(_root "${CMAKE_MATCH_1}")
            set(_relative "${CMAKE_MATCH_2}")
            string(SHA256 _root_key "${_root}")
            get_property(_base GLOBAL PROPERTY "_vixen_wsl_root_${_root_key}")
            if(NOT _base)
                execute_process(
                    COMMAND ${WSL_EXE} --cd / -e wslpath -u "${_root}/"
                    OUTPUT_VARIABLE _base OUTPUT_STRIP_TRAILING_WHITESPACE
                    RESULT_VARIABLE _path_result)
                if(NOT _path_result EQUAL 0 OR NOT _base)
                    message(FATAL_ERROR "[codegen] cannot translate ${win_path} (${_path}) to a WSL path")
                endif()
                set_property(GLOBAL PROPERTY "_vixen_wsl_root_${_root_key}" "${_base}")
                message(STATUS "[codegen] WSL path root: ${_root} -> ${_base}")
            endif()
            string(REGEX REPLACE "/+$" "" _base "${_base}")
            string(REGEX REPLACE "^/" "" _relative "${_relative}")
            set(_translated "${_base}/${_relative}")
            string(SHA256 _path_key "${_translated}")
            set_property(GLOBAL PROPERTY "_vixen_codegen_native_path_${_path_key}" "${_native_path}")
            set(${out_var} "${_translated}" PARENT_SCOPE)
        endfunction()
        _codegen_to_wsl_path("${_codegen_fallback_folder}" _codegen_fallback_folder_run)
        set(_codegen_restore_args "-p:RestoreFallbackFolders=${_codegen_fallback_folder_run}")
        _codegen_to_wsl_path("${_yk_tool}" _yk_tool_run)
        _codegen_to_wsl_path("${_channel_kinds}" _channel_kinds_run)
        _codegen_to_wsl_path("${_cg}/config-schemas" _schema_config_run)
        _codegen_to_wsl_path("${_cg}/view-schemas" _schema_view_run)
        _codegen_to_wsl_path("${_schema_gpu_staged}" _schema_gpu_staged_run)
        _codegen_to_wsl_path("${_schema_gpu_systems}" _schema_gpu_systems_run)
        _codegen_to_wsl_path("${_schema_aa_callables}" _schema_aa_callables_run)
        _codegen_to_wsl_path("${_schema_lod_callables}" _schema_lod_callables_run)
        _codegen_to_wsl_path("${_cg}/visibility" _schema_visibility_run)
        _codegen_to_wsl_path("${VIXEN_ROOT}/shaders/Generated/Visibility.glsl" _out_visibility_run)
        _codegen_to_wsl_path("${_schema_recipe_callables}" _schema_recipe_callables_run)
        _codegen_to_wsl_path("${_schema_light_callables}" _schema_light_callables_run)
        _codegen_to_wsl_path("${VIXEN_ROOT}/shaders/Generated/LightFalloff.glsl" _out_light_falloff_glsl_run)
        _codegen_to_wsl_path("${_schema_transport}" _schema_transport_run)
        _codegen_to_wsl_path("${VIXEN_ROOT}/shaders/Generated/MaterialRays.glsl" _out_material_rays_run)
        _codegen_to_wsl_path("${VIXEN_ROOT}/libraries/SVO/include/Generated/LodBand.g.hpp" _out_lod_band_hdr_run)
        _codegen_to_wsl_path("${VIXEN_ROOT}/libraries/SVO/include/Generated/RecipeFrame.g.hpp" _out_recipe_frame_hdr_run)
        _codegen_to_wsl_path("${VIXEN_ROOT}/application/main/include/Generated/TemporalResolve.g.hpp" _out_temporal_resolve_hdr_run)
        _codegen_to_wsl_path("${_schema_gpu_generated}" _schema_gpu_generated_run)
        _codegen_to_wsl_path("${_schema_kernel_runtime}" _schema_kernel_runtime_run)
        _codegen_to_wsl_path("${_schema_kernel_schema}" _schema_kernel_schema_run)
        set(_schema_content_declarations_run "")
        if(_schema_content_declarations)
            _codegen_to_wsl_path("${_schema_content_declarations}" _schema_content_declarations_run)
        endif()
        set(_schema_content_generated_run "")
        if(_schema_content_generated)
            _codegen_to_wsl_path("${_schema_content_generated}" _schema_content_generated_run)
        endif()
        set(_schema_sim_framework_run "")
        if(_undertow_core_src)
            _codegen_to_wsl_path("${_schema_sim_framework}" _schema_sim_framework_run)
        endif()
        set(_frame_targets_campaign_lineage_run "")
        if(_frame_targets_campaign_lineage)
            _codegen_to_wsl_path("${_frame_targets_campaign_lineage}" _frame_targets_campaign_lineage_run)
        endif()
        set(_frame_targets_pending_migrations_run "")
        if(_frame_targets_pending_migrations)
            _codegen_to_wsl_path("${_frame_targets_pending_migrations}" _frame_targets_pending_migrations_run)
        endif()
        _codegen_to_wsl_path("${_out_gpu_schema_json}" _out_gpu_schema_json_run)
        _codegen_to_wsl_path("${_out_gpu_kind_cs}" _out_gpu_kind_cs_run)
        _codegen_to_wsl_path("${_out_gpu_kind_manifest_cs}" _out_gpu_kind_manifest_cs_run)
        _codegen_to_wsl_path("${_schema_settings_staged}" _schema_settings_staged_run)
        _codegen_to_wsl_path("${_out_settings_schema_json}" _out_settings_schema_json_run)
        _codegen_to_wsl_path("${_settings_codegen_config}" _settings_codegen_config_run)
        _codegen_to_wsl_path("${_out_settings_header}" _out_settings_header_run)
        _codegen_to_wsl_path("${_out_settings_cpp}" _out_settings_cpp_run)
        _codegen_to_wsl_path("${_out_gpu_systems_manifest}" _out_gpu_systems_manifest_run)
        _codegen_to_wsl_path("${_out_gpu_systems_glsl_dir}" _out_gpu_systems_glsl_dir_run)
        _codegen_to_wsl_path("${_out_render_systems_header}" _out_render_systems_header_run)
        _codegen_to_wsl_path("${_out_render_systems_glsl}" _out_render_systems_glsl_run)
        _codegen_to_wsl_path("${_out_render_system_types_glsl}" _out_render_system_types_glsl_run)
        _codegen_to_wsl_path("${_out_render_systems_json}" _out_render_systems_json_run)
        _codegen_to_wsl_path("${VIXEN_ROOT}/libraries/SVO/include/Generated/OctreeConfig.g.h" _out_octreeconfig_cpp_run)
        _codegen_to_wsl_path("${VIXEN_ROOT}/shaders/Generated/OctreeConfig.glsl" _out_octreeconfig_glsl_run)
        _codegen_to_wsl_path("${_out_channel_vocabulary_cpp}" _out_channel_vocabulary_cpp_run)
        _codegen_to_wsl_path("${_out_channel_vocabulary_glsl}" _out_channel_vocabulary_glsl_run)
        _codegen_to_wsl_path("${VIXEN_ROOT}/libraries/RenderGraph/include/Generated/LightingConfig.g.h" _out_lightingconfig_cpp_run)
        _codegen_to_wsl_path("${VIXEN_ROOT}/shaders/Generated/LightingConfig.glsl" _out_lightingconfig_glsl_run)
        _codegen_to_wsl_path("${VIXEN_ROOT}/libraries/RenderGraph/include/Generated/ShadowConfig.g.h" _out_shadowconfig_cpp_run)
        _codegen_to_wsl_path("${VIXEN_ROOT}/shaders/Generated/ShadowConfig.glsl" _out_shadowconfig_glsl_run)
        _codegen_to_wsl_path("${VIXEN_ROOT}/libraries/RenderGraph/include/Generated/AccumulationConfig.g.h" _out_accumulationconfig_cpp_run)
        _codegen_to_wsl_path("${VIXEN_ROOT}/shaders/Generated/AccumulationConfig.glsl" _out_accumulationconfig_glsl_run)
        _codegen_to_wsl_path("${VIXEN_ROOT}/libraries/RenderGraph/include/Generated/PrevCameraConfig.g.h" _out_prevcameraconfig_cpp_run)
        _codegen_to_wsl_path("${VIXEN_ROOT}/shaders/Generated/PrevCameraConfig.glsl" _out_prevcameraconfig_glsl_run)
        _codegen_to_wsl_path("${VIXEN_ROOT}/shaders/Generated/BodyInstanceMotion.glsl" _out_bodyinstancemotion_glsl_run)
        _codegen_to_wsl_path("${VIXEN_ROOT}/shaders/Generated/BodyInstance.glsl" _out_bodyinstance_glsl_run)
        _codegen_to_wsl_path("${VIXEN_ROOT}/libraries/SVO/include/Generated/BodyInstanceMotion.g.h" _out_bodyinstancemotion_cpp_run)
        _codegen_to_wsl_path("${VIXEN_ROOT}/libraries/SVO/include/Generated/BodyInstance.g.h" _out_bodyinstance_cpp_run)
        _codegen_to_wsl_path("${VIXEN_ROOT}/libraries/RenderGraph/include/Generated/ReservoirConfig.g.h" _out_reservoirconfig_cpp_run)
        _codegen_to_wsl_path("${VIXEN_ROOT}/shaders/Generated/ReservoirConfig.glsl" _out_reservoirconfig_glsl_run)
        _codegen_to_wsl_path("${VIXEN_ROOT}/libraries/RenderGraph/include/Generated/ProbeGridConfig.g.h" _out_probegridconfig_cpp_run)
        _codegen_to_wsl_path("${VIXEN_ROOT}/shaders/Generated/ProbeGridConfig.glsl" _out_probegridconfig_glsl_run)
        _codegen_to_wsl_path("${VIXEN_ROOT}/libraries/RenderGraph/include/Generated/LightTreeBuffer.g.h" _out_lighttreebuffer_cpp_run)
        _codegen_to_wsl_path("${VIXEN_ROOT}/shaders/Generated/LightTreeBuffer.glsl" _out_lighttreebuffer_glsl_run)
        _codegen_to_wsl_path("${VIXEN_ROOT}/libraries/RenderGraph/include/Generated/MiningBeamBuffer.g.h" _out_miningbeambuffer_cpp_run)
        _codegen_to_wsl_path("${VIXEN_ROOT}/shaders/Generated/MiningBeamBuffer.glsl" _out_miningbeambuffer_glsl_run)
        _codegen_to_wsl_path("${VIXEN_ROOT}/libraries/RenderGraph/include/Generated" _out_tile_binning_generated_dir)
        _codegen_to_wsl_path("${VIXEN_ROOT}/shaders/Generated" _out_tile_binning_shader_dir)
        _codegen_to_wsl_path("${VIXEN_ROOT}/libraries/RenderGraph/include/Generated/ReservoirRecord.g.h" _out_reservoirrecord_cpp_run)
        _codegen_to_wsl_path("${VIXEN_ROOT}/shaders/Generated/ReservoirRecord.glsl" _out_reservoirrecord_glsl_run)
        _codegen_to_wsl_path("${VIXEN_ROOT}/libraries/RenderGraph/include/Generated/EmitterSample.g.h" _out_emittersample_cpp_run)
        _codegen_to_wsl_path("${VIXEN_ROOT}/shaders/Generated/EmitterSample.glsl" _out_emittersample_glsl_run)
        _codegen_to_wsl_path("${VIXEN_ROOT}/libraries/RenderGraph/include/Generated/EmitterTotals.g.h" _out_emittertotals_cpp_run)
        _codegen_to_wsl_path("${VIXEN_ROOT}/shaders/Generated/EmitterTotals.glsl" _out_emittertotals_glsl_run)
        _codegen_to_wsl_path("${VIXEN_ROOT}/libraries/RenderGraph/include/Generated/RecipeEmitterEntry.g.h" _out_recipeemitterentry_cpp_run)
        _codegen_to_wsl_path("${VIXEN_ROOT}/shaders/Generated/RecipeEmitterEntry.glsl" _out_recipeemitterentry_glsl_run)
        _codegen_to_wsl_path("${VIXEN_ROOT}/libraries/RenderGraph/include/Generated/SparseEmitterEntry.g.h" _out_sparseemitterentry_cpp_run)
        _codegen_to_wsl_path("${VIXEN_ROOT}/shaders/Generated/SparseEmitterEntry.glsl" _out_sparseemitterentry_glsl_run)
        # Recipe-Load-Tier-Contract M2 (precision tier): dual full/half layout for the recipe
        # render-param block, via the new --struct-precision emitter.
        _codegen_to_wsl_path("${VIXEN_ROOT}/libraries/SVO/include/Recipe/generated/RecipeParams.g.h" _out_recipeparams_cpp_run)
        _codegen_to_wsl_path("${VIXEN_ROOT}/shaders/Generated/RecipeParams.glsl" _out_recipeparams_glsl_run)
        _codegen_to_wsl_path("${_yk_root}/Packages/com.utility.sdf/Runtime/Kernels" _glyph_outline_schema_run)
        _codegen_to_wsl_path("${VIXEN_ROOT}/libraries/SVO/include/Recipe/generated" _out_glyph_outline_cpp_dir_run)
        _codegen_to_wsl_path("${VIXEN_ROOT}/libraries/SVO/shaders/recipe" _out_glyph_outline_glsl_dir_run)
        _codegen_to_wsl_path("${VIXEN_ROOT}/libraries/SVO/include/Recipe/generated" _out_glyph_outline_layout_dir_run)
        _codegen_to_wsl_path("${_yk_root}/Packages/com.utility.graph-framework/Runtime/VM/SDFInstruction.cs" _recipe_opcode_source_run)
        _codegen_to_wsl_path("${_yk_root}/Packages/com.utility.sdf/Runtime/Kernels/SdfCoreKernels.cs" _recipe_kernel_source_run)
        _codegen_to_wsl_path("${_yk_root}/Packages/com.utility.sdf/Runtime/Kernels/GlyphOutlineSegment.cs" _recipe_glyph_outline_source_run)
        _codegen_to_wsl_path("${_yk_root}/Packages/com.utility.sdf/Runtime/Kernels/DeterministicHashKernels.cs" _recipe_kernel_extra_source_run)
        _codegen_to_wsl_path("${_yk_root}/Packages/com.utility.sdf/Runtime/Kernels/TypedRecipeValueKernels.cs" _recipe_value_kernel_source_run)
        _codegen_to_wsl_path("${_yk_root}/Packages/com.yeroket.utility.kernel-framework/Runtime/Recipe/RecipeElementKinds.cs" _recipe_element_kinds_source_run)
        _codegen_to_wsl_path("${VIXEN_ROOT}/libraries/SVO/include/Recipe/generated/SdfCoreKernels.g.hpp" _out_sdf_core_cpp_run)
        _codegen_to_wsl_path("${VIXEN_ROOT}/libraries/SVO/shaders/recipe/SdfCoreKernels.g.hlsl" _out_sdf_core_hlsl_run)
        _codegen_to_wsl_path("${VIXEN_ROOT}/libraries/SVO/shaders/recipe/SdfCoreKernels.g.glsl" _out_sdf_core_glsl_run)
        _codegen_to_wsl_path("${VIXEN_ROOT}/libraries/SVO/include/Recipe/generated/SdfOpCodes.g.h" _out_sdf_opcodes_run)
        _codegen_to_wsl_path("${_recipe_simd_build_output}" _out_recipe_simd_run)
        _codegen_to_wsl_path("${_recipe_eval_dispatch_build_output}" _out_recipe_eval_dispatch_run)
        _codegen_to_wsl_path("${VIXEN_ROOT}/libraries/SVO/include/Recipe/generated/SdfRecipeCodegenGlslDispatch.g.inc" _out_recipe_glsl_dispatch_run)
        _codegen_to_wsl_path("${_recipe_tape_build_output}" _out_recipe_tape_glsl_run)
        _codegen_to_wsl_path("${_recipe_tape_build_dir}/RecipeSimd.g.hpp" _out_recipe_tape_simd_run)
        _codegen_to_wsl_path("${VIXEN_ROOT}/libraries/SVO/include/Recipe/generated/RecipeGlslLiterals.g.h" _out_recipe_glsl_literals_run)
        _codegen_to_wsl_path("${CMAKE_CURRENT_BINARY_DIR}/recipe-services" _recipe_services_dir_run)
        _codegen_to_wsl_path("${VIXEN_ROOT}/libraries/SVO/include/Recipe/generated/RecipeContainer.g.h" _recipe_container_run)
        _codegen_to_wsl_path("${VIXEN_ROOT}/application/main/include/Generated/Hud.g.h" _out_hud_header_run)
        _codegen_to_wsl_path("${VIXEN_ROOT}/libraries/RenderGraph/assets/ui/Hud.view.rml" _out_hud_rml_run)
        # Inc-A2: EditorLayers [View] schema — the editor layer view's generated data-model header.
        # Lives under application/editor (a CONSUMER artifact, same "engine sees only Ui/IView.h"
        # convention Hud.g.h's comment above documents).
        _codegen_to_wsl_path("${VIXEN_ROOT}/application/editor/include/Generated/EditorLayers.g.h" _out_editor_layers_header_run)
        # R766: the dock's PanelLayout [View] — engine-side (RenderGraph Ui), since every app's dock binds it.
        _codegen_to_wsl_path("${VIXEN_ROOT}/libraries/RenderGraph/include/Ui/PanelLayout.g.h" _out_panel_layout_header_run)
        _codegen_to_wsl_path("${VIXEN_ROOT}/application/main/include/Generated/Hud.blob.g.h" _out_hud_blob_header_run)
        _codegen_to_wsl_path("${VIXEN_ROOT}/libraries/RenderGraph/assets/ui/hud.viewblob" _out_hud_blob_data_run)
        _codegen_to_wsl_path("${VIXEN_ROOT}/application/main/include/Generated/Hud.view.g.cs" _out_hud_writer_cs_run)
        _codegen_to_wsl_path("${_cg}/appflow-schemas" _schema_appflow_run)
        # Each callable namespace is emitted to its own header; --callable-cpp intentionally
        # rejects a mixed-namespace sweep so the C# -> C++ namespace rule remains one-to-one.
        _codegen_to_wsl_path("${_cg}" _schema_all_run)
        # The material colour callable lives beside its C++ consumer, outside the codegen root.
        _codegen_to_wsl_path("${VIXEN_ROOT}/libraries/SVO/schemas" _schema_material_run)
        _codegen_to_wsl_path("${VIXEN_ROOT}/libraries/SVO/include/Generated/MaterialColor.g.hpp" _out_material_color_hdr_run)
        _codegen_to_wsl_path("${VIXEN_ROOT}/shaders/Generated/MaterialColor.glsl" _out_material_color_glsl_run)
        _codegen_to_wsl_path("${VIXEN_ROOT}/libraries/AppFlow/include/generated/AppFlow.g.h" _out_appflow_hdr_run)
        _codegen_to_wsl_path("${VIXEN_ROOT}/libraries/AppFlow/assets/AppFlow.appflow" _out_appflow_data_run)
        # seam M2a: the typed ViewNounId enum, generated from every [View] field in view-schemas/
        # (struct-qualified members). #included by IViewDataProvider.h, replacing the Inc-A hand-stub.
        _codegen_to_wsl_path("${VIXEN_ROOT}/libraries/AppFlow/include/generated/ViewNounId.g.h" _out_view_noun_hdr_run)
        # --callable-cpp's tool-owned outputs are namespace-specific (row-deltas link 2/step-7B):
        # UndertowViewCallables.IdentityString is `string`-typed, and
        # CppMappingTables has no string->C++ mapping (no bare C++ type for it, unlike
        # int/float/bool/uint), so a transpiled `inline string IdentityString(string v)` never
        # compiles -- a genuine tool gap, not fixable from the schema side alone without editing
        # the kernel's CppMappingTables.cs. AppFlowCallables.g.hpp (the well-known umbrella path
        # every generated view accessor includes) remains a small hand-authored shim that includes
        # both namespace-specific headers and adds the one hand-written Rml::String overload.
        _codegen_to_wsl_path("${VIXEN_ROOT}/libraries/AppFlow/include/generated/AppFlowCallables.generated.g.hpp" _out_callables_hdr_run)
        _codegen_to_wsl_path("${VIXEN_ROOT}/libraries/AppFlow/include/generated/UndertowViewCallables.generated.g.hpp" _out_view_callables_hdr_run)
        set(_CODEGEN_RUNNER ${WSL_EXE} --cd / -e "${_wsl_dotnet}")
    else()
        set(_yk_tool_run "${_yk_tool}")
        set(_channel_kinds_run "${_channel_kinds}")
        set(_schema_config_run "${_cg}/config-schemas")
        set(_schema_view_run "${_cg}/view-schemas")
        set(_schema_gpu_staged_run "${_schema_gpu_staged}")
        set(_schema_gpu_systems_run "${_schema_gpu_systems}")
        set(_schema_aa_callables_run "${_schema_aa_callables}")
        set(_schema_lod_callables_run "${_schema_lod_callables}")
        set(_schema_visibility_run "${_cg}/visibility")
        set(_out_visibility_run "${VIXEN_ROOT}/shaders/Generated/Visibility.glsl")
        set(_schema_recipe_callables_run "${_schema_recipe_callables}")
        set(_schema_light_callables_run "${_schema_light_callables}")
        set(_out_light_falloff_glsl_run "${VIXEN_ROOT}/shaders/Generated/LightFalloff.glsl")
        set(_schema_transport_run "${_schema_transport}")
        set(_out_material_rays_run "${VIXEN_ROOT}/shaders/Generated/MaterialRays.glsl")
        set(_out_lod_band_hdr_run "${VIXEN_ROOT}/libraries/SVO/include/Generated/LodBand.g.hpp")
        set(_out_recipe_frame_hdr_run "${VIXEN_ROOT}/libraries/SVO/include/Generated/RecipeFrame.g.hpp")
        set(_out_temporal_resolve_hdr_run "${VIXEN_ROOT}/application/main/include/Generated/TemporalResolve.g.hpp")
        set(_schema_gpu_generated_run "${_schema_gpu_generated}")
        set(_schema_kernel_runtime_run "${_schema_kernel_runtime}")
        set(_schema_kernel_schema_run "${_schema_kernel_schema}")
        set(_schema_content_declarations_run "${_schema_content_declarations}")
        set(_schema_content_generated_run "${_schema_content_generated}")
        set(_schema_sim_framework_run "${_schema_sim_framework}")
        set(_out_gpu_schema_json_run "${_out_gpu_schema_json}")
        set(_out_gpu_kind_cs_run "${_out_gpu_kind_cs}")
        set(_out_gpu_kind_manifest_cs_run "${_out_gpu_kind_manifest_cs}")
        set(_schema_settings_staged_run "${_schema_settings_staged}")
        set(_out_settings_schema_json_run "${_out_settings_schema_json}")
        set(_settings_codegen_config_run "${_settings_codegen_config}")
        set(_out_settings_header_run "${_out_settings_header}")
        set(_out_settings_cpp_run "${_out_settings_cpp}")
        set(_out_gpu_systems_manifest_run "${_out_gpu_systems_manifest}")
        set(_out_gpu_systems_glsl_dir_run "${_out_gpu_systems_glsl_dir}")
        set(_out_render_systems_header_run "${_out_render_systems_header}")
        set(_out_render_systems_glsl_run "${_out_render_systems_glsl}")
        set(_out_render_system_types_glsl_run "${_out_render_system_types_glsl}")
        set(_out_render_systems_json_run "${_out_render_systems_json}")
        set(_out_octreeconfig_cpp_run "${VIXEN_ROOT}/libraries/SVO/include/Generated/OctreeConfig.g.h")
        set(_out_octreeconfig_glsl_run "${VIXEN_ROOT}/shaders/Generated/OctreeConfig.glsl")
        set(_out_channel_vocabulary_cpp_run "${_out_channel_vocabulary_cpp}")
        set(_out_channel_vocabulary_glsl_run "${_out_channel_vocabulary_glsl}")
        set(_out_lightingconfig_cpp_run "${VIXEN_ROOT}/libraries/RenderGraph/include/Generated/LightingConfig.g.h")
        set(_out_lightingconfig_glsl_run "${VIXEN_ROOT}/shaders/Generated/LightingConfig.glsl")
        set(_out_shadowconfig_cpp_run "${VIXEN_ROOT}/libraries/RenderGraph/include/Generated/ShadowConfig.g.h")
        set(_out_shadowconfig_glsl_run "${VIXEN_ROOT}/shaders/Generated/ShadowConfig.glsl")
        set(_out_accumulationconfig_cpp_run "${VIXEN_ROOT}/libraries/RenderGraph/include/Generated/AccumulationConfig.g.h")
        set(_out_accumulationconfig_glsl_run "${VIXEN_ROOT}/shaders/Generated/AccumulationConfig.glsl")
        set(_out_prevcameraconfig_cpp_run "${VIXEN_ROOT}/libraries/RenderGraph/include/Generated/PrevCameraConfig.g.h")
        set(_out_prevcameraconfig_glsl_run "${VIXEN_ROOT}/shaders/Generated/PrevCameraConfig.glsl")
        set(_out_bodyinstancemotion_glsl_run "${VIXEN_ROOT}/shaders/Generated/BodyInstanceMotion.glsl")
        set(_out_bodyinstance_glsl_run "${VIXEN_ROOT}/shaders/Generated/BodyInstance.glsl")
        set(_out_bodyinstancemotion_cpp_run "${VIXEN_ROOT}/libraries/SVO/include/Generated/BodyInstanceMotion.g.h")
        set(_out_bodyinstance_cpp_run "${VIXEN_ROOT}/libraries/SVO/include/Generated/BodyInstance.g.h")
        set(_out_reservoirconfig_cpp_run "${VIXEN_ROOT}/libraries/RenderGraph/include/Generated/ReservoirConfig.g.h")
        set(_out_reservoirconfig_glsl_run "${VIXEN_ROOT}/shaders/Generated/ReservoirConfig.glsl")
        set(_out_probegridconfig_cpp_run "${VIXEN_ROOT}/libraries/RenderGraph/include/Generated/ProbeGridConfig.g.h")
        set(_out_probegridconfig_glsl_run "${VIXEN_ROOT}/shaders/Generated/ProbeGridConfig.glsl")
        set(_out_lighttreebuffer_cpp_run "${VIXEN_ROOT}/libraries/RenderGraph/include/Generated/LightTreeBuffer.g.h")
        set(_out_lighttreebuffer_glsl_run "${VIXEN_ROOT}/shaders/Generated/LightTreeBuffer.glsl")
        set(_out_miningbeambuffer_cpp_run "${VIXEN_ROOT}/libraries/RenderGraph/include/Generated/MiningBeamBuffer.g.h")
        set(_out_miningbeambuffer_glsl_run "${VIXEN_ROOT}/shaders/Generated/MiningBeamBuffer.glsl")
        set(_out_tile_binning_generated_dir "${VIXEN_ROOT}/libraries/RenderGraph/include/Generated")
        set(_out_tile_binning_shader_dir "${VIXEN_ROOT}/shaders/Generated")
        set(_out_reservoirrecord_cpp_run "${VIXEN_ROOT}/libraries/RenderGraph/include/Generated/ReservoirRecord.g.h")
        set(_out_reservoirrecord_glsl_run "${VIXEN_ROOT}/shaders/Generated/ReservoirRecord.glsl")
        set(_out_emittersample_cpp_run "${VIXEN_ROOT}/libraries/RenderGraph/include/Generated/EmitterSample.g.h")
        set(_out_emittersample_glsl_run "${VIXEN_ROOT}/shaders/Generated/EmitterSample.glsl")
        set(_out_emittertotals_cpp_run "${VIXEN_ROOT}/libraries/RenderGraph/include/Generated/EmitterTotals.g.h")
        set(_out_emittertotals_glsl_run "${VIXEN_ROOT}/shaders/Generated/EmitterTotals.glsl")
        set(_out_recipeemitterentry_cpp_run "${VIXEN_ROOT}/libraries/RenderGraph/include/Generated/RecipeEmitterEntry.g.h")
        set(_out_recipeemitterentry_glsl_run "${VIXEN_ROOT}/shaders/Generated/RecipeEmitterEntry.glsl")
        set(_out_sparseemitterentry_cpp_run "${VIXEN_ROOT}/libraries/RenderGraph/include/Generated/SparseEmitterEntry.g.h")
        set(_out_sparseemitterentry_glsl_run "${VIXEN_ROOT}/shaders/Generated/SparseEmitterEntry.glsl")
        set(_out_recipeparams_cpp_run "${VIXEN_ROOT}/libraries/SVO/include/Recipe/generated/RecipeParams.g.h")
        set(_out_recipeparams_glsl_run "${VIXEN_ROOT}/shaders/Generated/RecipeParams.glsl")
        set(_glyph_outline_schema_run "${_yk_root}/Packages/com.utility.sdf/Runtime/Kernels")
        set(_out_glyph_outline_cpp_dir_run "${VIXEN_ROOT}/libraries/SVO/include/Recipe/generated")
        set(_out_glyph_outline_glsl_dir_run "${VIXEN_ROOT}/libraries/SVO/shaders/recipe")
        set(_out_glyph_outline_layout_dir_run "${VIXEN_ROOT}/libraries/SVO/include/Recipe/generated")
        set(_recipe_opcode_source_run "${_yk_root}/Packages/com.utility.graph-framework/Runtime/VM/SDFInstruction.cs")
        set(_recipe_kernel_source_run "${_yk_root}/Packages/com.utility.sdf/Runtime/Kernels/SdfCoreKernels.cs")
        set(_recipe_glyph_outline_source_run "${_yk_root}/Packages/com.utility.sdf/Runtime/Kernels/GlyphOutlineSegment.cs")
        set(_recipe_kernel_extra_source_run "${_yk_root}/Packages/com.utility.sdf/Runtime/Kernels/DeterministicHashKernels.cs")
        set(_recipe_value_kernel_source_run "${_yk_root}/Packages/com.utility.sdf/Runtime/Kernels/TypedRecipeValueKernels.cs")
        set(_recipe_element_kinds_source_run "${_yk_root}/Packages/com.yeroket.utility.kernel-framework/Runtime/Recipe/RecipeElementKinds.cs")
        set(_out_sdf_core_cpp_run "${VIXEN_ROOT}/libraries/SVO/include/Recipe/generated/SdfCoreKernels.g.hpp")
        set(_out_sdf_core_hlsl_run "${VIXEN_ROOT}/libraries/SVO/shaders/recipe/SdfCoreKernels.g.hlsl")
        set(_out_sdf_core_glsl_run "${VIXEN_ROOT}/libraries/SVO/shaders/recipe/SdfCoreKernels.g.glsl")
        set(_out_sdf_opcodes_run "${VIXEN_ROOT}/libraries/SVO/include/Recipe/generated/SdfOpCodes.g.h")
        set(_out_recipe_simd_run "${_recipe_simd_build_output}")
        set(_out_recipe_eval_dispatch_run "${_recipe_eval_dispatch_build_output}")
        set(_out_recipe_glsl_dispatch_run "${VIXEN_ROOT}/libraries/SVO/include/Recipe/generated/SdfRecipeCodegenGlslDispatch.g.inc")
        set(_out_recipe_tape_glsl_run "${_recipe_tape_build_output}")
        set(_out_recipe_tape_simd_run "${_recipe_tape_build_dir}/RecipeSimd.g.hpp")
        set(_out_recipe_glsl_literals_run "${VIXEN_ROOT}/libraries/SVO/include/Recipe/generated/RecipeGlslLiterals.g.h")
        set(_recipe_services_dir_run "${CMAKE_CURRENT_BINARY_DIR}/recipe-services")
        set(_recipe_container_run "${VIXEN_ROOT}/libraries/SVO/include/Recipe/generated/RecipeContainer.g.h")
        set(_out_hud_header_run "${VIXEN_ROOT}/application/main/include/Generated/Hud.g.h")
        set(_out_hud_rml_run "${VIXEN_ROOT}/libraries/RenderGraph/assets/ui/Hud.view.rml")
        set(_out_editor_layers_header_run "${VIXEN_ROOT}/application/editor/include/Generated/EditorLayers.g.h")
        set(_out_panel_layout_header_run "${VIXEN_ROOT}/libraries/RenderGraph/include/Ui/PanelLayout.g.h")
        set(_out_hud_blob_header_run "${VIXEN_ROOT}/application/main/include/Generated/Hud.blob.g.h")
        set(_out_hud_blob_data_run "${VIXEN_ROOT}/libraries/RenderGraph/assets/ui/hud.viewblob")
        set(_out_hud_writer_cs_run "${VIXEN_ROOT}/application/main/include/Generated/Hud.view.g.cs")
        set(_schema_appflow_run "${_cg}/appflow-schemas")
        set(_schema_all_run "${_cg}")
        set(_schema_material_run "${VIXEN_ROOT}/libraries/SVO/schemas")
        set(_out_material_color_hdr_run "${VIXEN_ROOT}/libraries/SVO/include/Generated/MaterialColor.g.hpp")
        set(_out_material_color_glsl_run "${VIXEN_ROOT}/shaders/Generated/MaterialColor.glsl")
        set(_out_appflow_hdr_run "${VIXEN_ROOT}/libraries/AppFlow/include/generated/AppFlow.g.h")
        set(_out_appflow_data_run "${VIXEN_ROOT}/libraries/AppFlow/assets/AppFlow.appflow")
        # seam M2a: the typed ViewNounId enum (native-path mirror of the WSL-bridge block above).
        set(_out_view_noun_hdr_run "${VIXEN_ROOT}/libraries/AppFlow/include/generated/ViewNounId.g.h")
        # Tool-owned outputs are namespace-specific; AppFlowCallables.g.hpp is the hand-authored
        # umbrella shim.
        set(_out_callables_hdr_run "${VIXEN_ROOT}/libraries/AppFlow/include/generated/AppFlowCallables.generated.g.hpp")
        set(_out_view_callables_hdr_run "${VIXEN_ROOT}/libraries/AppFlow/include/generated/UndertowViewCallables.generated.g.hpp")
        set(_CODEGEN_RUNNER ${VIXEN_DOTNET})
    endif()

    # Build the CodegenTool once per pinned snapshot/SDK, then invoke its local dll (task #29,
    # mirroring vixen/codegen/CMakeLists.txt's undertow_codegen_tool pattern). `dotnet run
    # --project` re-enters MSBuild to evaluate + up-to-date-check the tool project on EVERY
    # invocation -- 17 check + 17 regen targets here each paid that toll independently, AND
    # every concurrent pair raced on the SAME project's obj/bin (GenerateDepsFile IOException /
    # MSB4018 on deps.json -- wave-46 composite finals, two failed runs). Building once and
    # invoking the dll directly means these checks never re-enter MSBuild at all, so they can
    # neither race each other nor undertow's own undertow_codegen_tool build.
    # On Linux, the dotnet muxer starts the SDK's dotnet.dll before MSBuild can apply project
    # properties. Give that CLI process an invariant runtimeconfig through `dotnet exec`, then
    # build CodegenTool with InvariantGlobalization=true so its own runtimeconfig carries the
    # same setting. This lets the tool run on hosts without system ICU without a DOTNET_* env
    # override in the build scripts.
    set(_codegen_linux_dotnet_cli_command "")
    if(UNIX AND NOT APPLE)
        execute_process(
            COMMAND "${VIXEN_DOTNET}" --list-sdks
            RESULT_VARIABLE _codegen_dotnet_sdk_list_result
            OUTPUT_VARIABLE _codegen_dotnet_sdk_list
            ERROR_VARIABLE _codegen_dotnet_sdk_list_error
            OUTPUT_STRIP_TRAILING_WHITESPACE)
        if(NOT _codegen_dotnet_sdk_list_result EQUAL 0)
            message(FATAL_ERROR
                "[codegen] cannot query SDKs through the selected .NET launcher ${VIXEN_DOTNET}: "
                "${_codegen_dotnet_sdk_list_error}")
        endif()
        string(REPLACE "\r" "" _codegen_dotnet_sdk_list "${_codegen_dotnet_sdk_list}")
        string(REPLACE "\n" ";" _codegen_dotnet_sdk_entries "${_codegen_dotnet_sdk_list}")
        set(_codegen_dotnet_cli_runtimeconfigs "")
        foreach(_codegen_dotnet_sdk_entry IN LISTS _codegen_dotnet_sdk_entries)
            if(_codegen_dotnet_sdk_entry MATCHES "^([^ ]+) \\[([^]]+)\\]$")
                set(_codegen_dotnet_sdk_version "${CMAKE_MATCH_1}")
                set(_codegen_dotnet_sdk_root "${CMAKE_MATCH_2}")
                set(_codegen_dotnet_sdk_runtimeconfig
                    "${_codegen_dotnet_sdk_root}/${_codegen_dotnet_sdk_version}/dotnet.runtimeconfig.json")
                if(EXISTS "${_codegen_dotnet_sdk_runtimeconfig}")
                    list(APPEND _codegen_dotnet_cli_runtimeconfigs
                        "${_codegen_dotnet_sdk_runtimeconfig}")
                endif()
            endif()
        endforeach()
        list(SORT _codegen_dotnet_cli_runtimeconfigs COMPARE NATURAL ORDER DESCENDING)
        if(NOT _codegen_dotnet_cli_runtimeconfigs)
            message(FATAL_ERROR
                "[codegen] the selected .NET launcher ${VIXEN_DOTNET} reported no SDK runtimeconfig "
                "through --list-sdks; CodegenTool needs an invariant SDK runtimeconfig on Linux "
                "hosts without ICU (reported: ${_codegen_dotnet_sdk_list})")
        endif()
        list(GET _codegen_dotnet_cli_runtimeconfigs 0 _codegen_dotnet_cli_runtimeconfig_source)
        get_filename_component(_codegen_dotnet_sdk_dir "${_codegen_dotnet_cli_runtimeconfig_source}" DIRECTORY)
        set(_codegen_dotnet_cli_dll "${_codegen_dotnet_sdk_dir}/dotnet.dll")
        if(NOT EXISTS "${_codegen_dotnet_cli_dll}")
            message(FATAL_ERROR "[codegen] .NET SDK CLI was not found beside ${_codegen_dotnet_cli_runtimeconfig_source}")
        endif()
        file(READ "${_codegen_dotnet_cli_runtimeconfig_source}" _codegen_dotnet_cli_runtimeconfig)
        string(JSON _codegen_dotnet_cli_runtimeconfig SET
            "${_codegen_dotnet_cli_runtimeconfig}"
            runtimeOptions configProperties System.Globalization.Invariant true)
        set(_codegen_dotnet_cli_runtimeconfig_path
            "${CMAKE_CURRENT_BINARY_DIR}/dotnet-cli-invariant.runtimeconfig.json")
        vixen_write_if_different("${_codegen_dotnet_cli_runtimeconfig_path}" "${_codegen_dotnet_cli_runtimeconfig}\n")
        set(_codegen_linux_dotnet_cli_command
            "${VIXEN_DOTNET}" exec
            --runtimeconfig "${_codegen_dotnet_cli_runtimeconfig_path}"
            "${_codegen_dotnet_cli_dll}" build)
        # Shared direct-run launcher: `dotnet-invariant restore|build <CodegenTool.csproj> ...` outside CMake
        # gets the same invariant CLI runtimeconfig as the target build, without -p: or DOTNET_* overrides.
        set(_codegen_dotnet_wrapper_stage "${CMAKE_CURRENT_BINARY_DIR}/dotnet-invariant.stage")
        vixen_write_if_different("${_codegen_dotnet_wrapper_stage}/dotnet-invariant" "#!/bin/sh
DOTNET_SYSTEM_GLOBALIZATION_INVARIANT=1
export DOTNET_SYSTEM_GLOBALIZATION_INVARIANT
exec \"${VIXEN_DOTNET}\" exec --runtimeconfig \"${_codegen_dotnet_cli_runtimeconfig_path}\" \"${_codegen_dotnet_cli_dll}\" \"$@\"
")
        file(COPY "${_codegen_dotnet_wrapper_stage}/dotnet-invariant"
            DESTINATION "${CMAKE_CURRENT_BINARY_DIR}"
            FILE_PERMISSIONS OWNER_READ OWNER_WRITE OWNER_EXECUTE GROUP_READ GROUP_EXECUTE WORLD_READ WORLD_EXECUTE)
        message(STATUS "[codegen] direct-run dotnet launcher: ${CMAKE_CURRENT_BINARY_DIR}/dotnet-invariant")
        add_test(NAME Codegen.DirectDotnetLauncher
            COMMAND "${CMAKE_CURRENT_BINARY_DIR}/dotnet-invariant" --version)
        set_tests_properties(Codegen.DirectDotnetLauncher PROPERTIES
            LABELS "Codegen;cpu" PASS_REGULAR_EXPRESSION "^[0-9]+\\.[0-9]+\\.[0-9]+")
    endif()
    # Isolate SDK intermediates as well as binaries. The cache key includes the
    # kernel pin, host/SDK identity and build recipe, not the client build path.
    file(READ "${_yk_tool}/CodegenTool.csproj" _yk_csproj)
    if(_yk_csproj MATCHES "<TargetFramework>([^<]+)</TargetFramework>")
        set(_yk_tfm "${CMAKE_MATCH_1}")
    else()
        message(FATAL_ERROR "[codegen] CodegenTool must declare its TargetFramework")
    endif()
    if(_codegen_need_wsl_bridge)
        execute_process(COMMAND ${WSL_EXE} --cd / -e "${_wsl_dotnet}" --list-sdks
            OUTPUT_VARIABLE _codegen_dotnet_sdk_list RESULT_VARIABLE _sdk_result)
    else()
        execute_process(COMMAND "${VIXEN_DOTNET}" --list-sdks
            OUTPUT_VARIABLE _codegen_dotnet_sdk_list RESULT_VARIABLE _sdk_result)
    endif()
    if(NOT _sdk_result EQUAL 0)
        message(FATAL_ERROR "[codegen] cannot identify the SDK for the CodegenTool cache")
    endif()
    file(SHA256 "${VIXEN_ROOT}/cmake/VixenBuildCodegen.cmake" _build_recipe)
    set(_tool_materializer_suffix "")
    if(_codegen_need_wsl_bridge)
        set(_tool_materializer_suffix "|wsl-materializer-v1")
    endif()
    vixen_kernel_codegen_tool_key("${YEROKET_KERNEL_SHA}" "${CMAKE_HOST_SYSTEM_NAME}"
        "${CMAKE_HOST_SYSTEM_PROCESSOR}" "${_codegen_need_wsl_bridge}" "${VIXEN_DOTNET}"
        "${_codegen_dotnet_sdk_list}" "${_yk_tfm}" "${_build_recipe}" _tool_key
        "${_tool_materializer_suffix}")
    vixen_kernel_codegen_tool_key("${_vixen_tracked_yeroket_kernel_sha}" "${CMAKE_HOST_SYSTEM_NAME}"
        "${CMAKE_HOST_SYSTEM_PROCESSOR}" "${_codegen_need_wsl_bridge}" "${VIXEN_DOTNET}"
        "${_codegen_dotnet_sdk_list}" "${_yk_tfm}" "${_build_recipe}" _tracked_tool_key
        "${_tool_materializer_suffix}")
    set(_tool_cache "${VIXEN_KERNEL_CACHE_DIR}/tools/${_tool_key}")
    set(_tool_cached_bin "${_tool_cache}/bin")
    set(_tool_local_bin "${CMAKE_CURRENT_BINARY_DIR}/tool")
    set(_tool_stamp "${_tool_local_bin}/.complete")
    set(_tool_config "${CMAKE_CURRENT_BINARY_DIR}/tool-build.cmake")
    if(EXISTS "${_tool_cache}/.build-complete" AND EXISTS "${_tool_cached_bin}/CodegenTool.dll"
            AND EXISTS "${_tool_cached_bin}/CodegenTool.deps.json"
            AND EXISTS "${_tool_cached_bin}/CodegenTool.runtimeconfig.json")
        file(TOUCH_NOCREATE "${_tool_cache}/.build-complete")
    endif()
    vixen_kernel_cache_prune_tools("${_tool_key}" "${_tracked_tool_key}")
    if(_codegen_need_wsl_bridge)
        _codegen_to_wsl_path("${_tool_cached_bin}" _tool_cached_bin_run)
        _codegen_to_wsl_path("${_tool_cache}" _tool_cache_run)
        _codegen_to_wsl_path("${_tool_local_bin}" _tool_local_bin_run)
        _codegen_to_wsl_path("${_tool_stamp}" _tool_stamp_run)
        _codegen_to_wsl_path("${_tool_config}" _tool_config_run)
        _codegen_to_wsl_path("${VIXEN_ROOT}/cmake/VixenBuildCodegen.cmake" _tool_script_run)
        _codegen_to_wsl_path("${_tool_cache}/artifacts" _tool_artifacts_run)
        execute_process(COMMAND ${WSL_EXE} --cd / -e sh -lc "command -v cmake"
            RESULT_VARIABLE _cmake_result OUTPUT_VARIABLE _wsl_cmake OUTPUT_STRIP_TRAILING_WHITESPACE)
        if(NOT _cmake_result EQUAL 0 OR NOT _wsl_cmake)
            message(FATAL_ERROR "[codegen] WSL CodegenTool materialization requires cmake in WSL")
        endif()
        set(_tool_build_command "${_wsl_dotnet}" build "${_yk_tool_run}/CodegenTool.csproj")
        set(_tool_materialize_command ${WSL_EXE} --cd / -e "${_wsl_cmake}"
            "-DVIXEN_CODEGEN_BUILD_CONFIG=${_tool_config_run}" -P "${_tool_script_run}")
    elseif(UNIX AND NOT APPLE)
        set(_tool_cached_bin_run "${_tool_cached_bin}")
        set(_tool_artifacts_run "${_tool_cache}/artifacts")
        set(_tool_build_command ${_codegen_linux_dotnet_cli_command} "${_yk_tool}/CodegenTool.csproj")
    else()
        set(_tool_cached_bin_run "${_tool_cached_bin}")
        set(_tool_artifacts_run "${_tool_cache}/artifacts")
        set(_tool_build_command "${VIXEN_DOTNET}" build "${_yk_tool}/CodegenTool.csproj")
        # The Windows kernel snapshot is an immutable source materialization. Its
        # ignored Roslyn analyzer cache/stamp is not part of the snapshot, and the
        # native consumer build must not try to deploy that analyzer back into it.
        # Analyzer deployment is build plumbing only; CodegenTool's compiled
        # assembly and generated output remain the same as the WSL build.
        list(APPEND _tool_build_command -p:DisableUnityAnalyzerAutoDeploy=true)
    endif()
    # NETSDK1188 is the SDK complaining that Microsoft.CodeAnalysis 4.8.0 ships
    # resource folders with locales .NET does not recognise (26 warnings per pin
    # materialization, T-4740). Only that code is silenced; project warnings stay.
    list(APPEND _tool_build_command -c Release -m:1 -nodeReuse:false ${_codegen_restore_args}
        -p:InvariantGlobalization=true -nowarn:NETSDK1188 --artifacts-path "${_tool_artifacts_run}"
        --output "${_tool_cached_bin_run}/")
    # The trailing '/' is load-bearing: project files that build "$(OutDir)Name.dll" by
    # concatenation otherwise write <cache>/binName.dll (T-6427).
    # SourceGenerator~'s analyzer deployment concatenates $(OutputPath) with
    # the assembly name; retain the separator when dotnet's --output value
    # is passed through the cached CodegenTool materializer.
    if(_codegen_need_wsl_bridge)
        vixen_codegen_build_config("${_tool_config}" "${_tool_cache_run}"
            "${_tool_cached_bin_run}" "${_tool_local_bin_run}" "${_tool_stamp_run}" ${_tool_build_command})
    else()
        vixen_codegen_build_config("${_tool_config}" "${_tool_cache}"
            "${_tool_cached_bin}" "${_tool_local_bin}" "${_tool_stamp}" ${_tool_build_command})
        set(_tool_materialize_command "${CMAKE_COMMAND}" "-DVIXEN_CODEGEN_BUILD_CONFIG=${_tool_config}"
            -P "${VIXEN_ROOT}/cmake/VixenBuildCodegen.cmake")
    endif()
    set(_yk_dll "${_tool_local_bin}/CodegenTool.dll")
    # The DLL is a direct dependency of the tool/check targets, so declare it as
    # an OUTPUT alongside the completion stamp. Makefiles do not infer a rule for
    # a file that is only listed as another command's BYPRODUCT.
    add_custom_command(OUTPUT "${_tool_stamp}" "${_yk_dll}"
        BYPRODUCTS "${_tool_local_bin}/CodegenTool.deps.json"
            "${_tool_local_bin}/CodegenTool.runtimeconfig.json"
        COMMAND ${_tool_materialize_command}
        DEPENDS "${_tool_config}" "${VIXEN_ROOT}/cmake/VixenBuildCodegen.cmake"
            "${_yk_root}/.archive-complete"
        COMMENT "[codegen] materializing cached kernel CodegenTool"
        JOB_POOL msbuild VERBATIM)
    # engine_codegen_tool is the single declared tool step. Its stamp (${_tool_stamp}) names the
    # immutable cache entry it was copied from; that entry is keyed by kernel pin / host RID / SDK /
    # TFM / materializer recipe (vixen_kernel_codegen_tool_key), so a pin or tool change is the only
    # thing that rebuilds it. Checks and regen targets depend on this target and run the staged DLL;
    # none of them restores or builds the managed tool. Regeneration stays its own *_regen step.
    add_custom_target(engine_codegen_tool DEPENDS "${_tool_stamp}" "${_yk_dll}")

    # Font import (R892.14, R892.18): build the kernel's glyph-bake tool from the same pinned
    # snapshot as the CodegenTool, then bake every declared font once per exact band. Outputs are
    # named by cmake/VixenGlyphBake.cmake. `samples` writes walk results of the kernel tool that
    # the C++ face must reproduce bit for bit (test_glyph_bake_stream).
    set(_glyph_bake_project
        "${_yk_root}/Packages/com.yeroket.utility.kernel-framework/GlyphBake~/Yeroket.KernelFramework.GlyphBake.csproj")
    if(_codegen_need_wsl_bridge)
        message(WARNING "[glyph-bake] fonts are not baked through the WSL dotnet bridge; "
            "GlyphOutline recipes will fail registration. Fix: provision a native dotnet (build.bat provision).")
    elseif(NOT EXISTS "${_glyph_bake_project}")
        message(FATAL_ERROR "[glyph-bake] the pinned kernel ${YEROKET_KERNEL_SHA} has no GlyphBake~ project; "
            "the tracked pin must contain the font import tool (kernel lane-glyph5 or later)")
    else()
        # The tool directory is named by the pin: a pin change is the only thing that rebuilds the
        # tool (the snapshot stamp is touched at every configure, so it cannot be a dependency).
        set(_glyph_bake_bin "${CMAKE_CURRENT_BINARY_DIR}/glyph-bake-tool-${YEROKET_KERNEL_SHA}")
        set(_glyph_bake_dll "${_glyph_bake_bin}/Yeroket.KernelFramework.GlyphBake.dll")
        if(UNIX AND NOT APPLE)
            set(_glyph_bake_build ${_codegen_linux_dotnet_cli_command} "${_glyph_bake_project}")
        else()
            set(_glyph_bake_build "${VIXEN_DOTNET}" build "${_glyph_bake_project}")
        endif()
        add_custom_command(OUTPUT "${_glyph_bake_dll}"
            COMMAND ${_glyph_bake_build} -c Release -m:1 -nodeReuse:false -nologo -v q ${_codegen_restore_args}
                --artifacts-path "${CMAKE_CURRENT_BINARY_DIR}/glyph-bake-artifacts"
                --output "${_glyph_bake_bin}/"
            COMMENT "[glyph-bake] building the kernel font import tool"
            JOB_POOL msbuild VERBATIM)
        set(_glyph_bake_outputs "")
        set(_glyph_bake_images "")
        set(_glyph_bake_manifest_lines "")
        foreach(_font IN LISTS VIXEN_GLYPH_BAKE_FONT_NAMES)
            foreach(_band IN LISTS VIXEN_GLYPH_BAKE_BANDS_EM)
                vixen_glyph_bake_file(_baked "${_font}" "${_band}" glyphbake)
                vixen_glyph_bake_file(_image "${_font}" "${_band}" glyphimage)
                vixen_glyph_bake_file(_samples "${_font}" "${_band}" glyphsamples)
                add_custom_command(OUTPUT "${_baked}" "${_image}" "${_samples}"
                    COMMAND "${CMAKE_COMMAND}" -E make_directory "${VIXEN_GLYPH_BAKE_DIR}"
                    COMMAND "${VIXEN_DOTNET}" "${_glyph_bake_dll}" bake
                        --font "${VIXEN_GLYPH_BAKE_FONT_${_font}}" --out "${_baked}" --image "${_image}"
                        --exact-band-em "${_band}"
                    COMMAND "${VIXEN_DOTNET}" "${_glyph_bake_dll}" samples
                        --baked "${_baked}" --out "${_samples}" --per-glyph 64
                    DEPENDS "${_glyph_bake_dll}" "${VIXEN_GLYPH_BAKE_FONT_${_font}}"
                    COMMENT "[glyph-bake] ${_font} (exact band ${_band} em)"
                    VERBATIM)
                list(APPEND _glyph_bake_outputs "${_baked}" "${_image}" "${_samples}")
                list(APPEND _glyph_bake_images "${_image}")
                string(APPEND _glyph_bake_manifest_lines
                    "${_font}\t${_band}\t${_font}.band${_band}.glyphimage\t${_font}.band${_band}.glyphbake\n")
            endforeach()
        endforeach()
        # The manifest names the content key of every image; the runtime finds the image in the
        # shared cache by that key and imports it from here on a miss (Recipe/GlyphBakeCache.h).
        set(_glyph_bake_manifest_script "${VIXEN_ROOT}/cmake/VixenGlyphBakeManifest.cmake")
        file(CONFIGURE OUTPUT "${VIXEN_GLYPH_BAKE_DIR}/manifest.in" CONTENT "${_glyph_bake_manifest_lines}" @ONLY)
        add_custom_command(OUTPUT "${VIXEN_GLYPH_BAKE_MANIFEST}"
            COMMAND "${CMAKE_COMMAND}" "-DIN=${VIXEN_GLYPH_BAKE_DIR}/manifest.in"
                "-DOUT=${VIXEN_GLYPH_BAKE_MANIFEST}" -P "${_glyph_bake_manifest_script}"
            DEPENDS ${_glyph_bake_images} "${VIXEN_GLYPH_BAKE_DIR}/manifest.in" "${_glyph_bake_manifest_script}"
            COMMENT "[glyph-bake] manifest"
            VERBATIM)
        list(APPEND _glyph_bake_outputs "${VIXEN_GLYPH_BAKE_MANIFEST}")
        add_custom_target(vixen_glyph_bake_files DEPENDS ${_glyph_bake_outputs})
        add_dependencies(vixen_glyph_bake vixen_glyph_bake_files)
    endif()

    # Recipe texts: build the kernel's recipe program from the same pinned snapshot, then compile the declared texts.
    # Names and outputs are in cmake/VixenRecipeText.cmake.
    set(_recipe_tool_project
        "${_yk_root}/Packages/com.yeroket.utility.kernel-framework/Recipe~/Tool/Yeroket.KernelFramework.Recipe.Tool.csproj")
    if(_codegen_need_wsl_bridge)
        message(WARNING "[recipe-text] recipes are not compiled through the WSL dotnet bridge; the editor cannot open "
            "text recipes. Fix: provision a native dotnet (build.bat provision).")
    elseif(NOT EXISTS "${_recipe_tool_project}")
        message(FATAL_ERROR "[recipe-text] the pinned kernel ${YEROKET_KERNEL_SHA} has no Recipe~ project; "
            "the tracked pin must contain the recipe text compiler")
    else()
        # The program has one fixed place, so the pin in this file is what says that it must be built again.
        set(_recipe_tool_pin "${CMAKE_CURRENT_BINARY_DIR}/recipe-tool.pin")
        set(_recipe_tool_built "${CMAKE_CURRENT_BINARY_DIR}/recipe-tool.built")
        vixen_write_if_different("${_recipe_tool_pin}" "${YEROKET_KERNEL_SHA}\n")
        if(UNIX AND NOT APPLE)
            # A .NET program file finds only a system-wide runtime; this one uses the dotnet that built it.
            set(_recipe_tool_build ${_codegen_linux_dotnet_cli_command} "${_recipe_tool_project}" -p:UseAppHost=false)
            file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/recipe-tool.stage/yeroket-recipe"
                "#!/bin/sh\nexec \"${VIXEN_DOTNET}\" \"${VIXEN_RECIPE_TOOL_DIR}/yeroket-recipe.dll\" \"$@\"\n")
            file(COPY "${CMAKE_CURRENT_BINARY_DIR}/recipe-tool.stage/yeroket-recipe" DESTINATION "${VIXEN_RECIPE_TOOL_DIR}"
                FILE_PERMISSIONS OWNER_READ OWNER_WRITE OWNER_EXECUTE GROUP_READ GROUP_EXECUTE WORLD_READ WORLD_EXECUTE)
        else()
            set(_recipe_tool_build "${VIXEN_DOTNET}" build "${_recipe_tool_project}")
        endif()
        add_custom_command(OUTPUT "${_recipe_tool_built}"
            COMMAND ${_recipe_tool_build} -c Release -m:1 -nodeReuse:false -nologo -v q ${_codegen_restore_args}
                --artifacts-path "${CMAKE_CURRENT_BINARY_DIR}/recipe-tool-artifacts"
                --output "${VIXEN_RECIPE_TOOL_DIR}/"
            COMMAND "${CMAKE_COMMAND}" -E touch "${_recipe_tool_built}"
            DEPENDS "${_recipe_tool_pin}"
            COMMENT "[recipe-text] building the kernel recipe program"
            JOB_POOL msbuild VERBATIM)
        add_custom_target(vixen_recipe_tool_files DEPENDS "${_recipe_tool_built}")
        add_dependencies(vixen_recipe_tool vixen_recipe_tool_files)
        set(_recipe_documents "")
        foreach(_recipe_text IN LISTS VIXEN_RECIPE_TEXTS)
            get_filename_component(_recipe_name "${_recipe_text}" NAME_WE)
            vixen_recipe_document(_recipe_document "${_recipe_name}")
            add_custom_command(OUTPUT "${_recipe_document}"
                COMMAND "${CMAKE_COMMAND}" -E make_directory "${VIXEN_RECIPE_DOCUMENT_DIR}"
                COMMAND "${VIXEN_DOTNET}" "${VIXEN_RECIPE_TOOL_DIR}/yeroket-recipe.dll"
                    import "${_recipe_text}" -o "${_recipe_document}" --no-comments
                DEPENDS "${_recipe_text}" "${_recipe_tool_built}"
                COMMENT "[recipe-text] ${_recipe_name}"
                VERBATIM)
            list(APPEND _recipe_documents "${_recipe_document}")
        endforeach()
        add_custom_target(vixen_recipe_document_files DEPENDS ${_recipe_documents})
        add_dependencies(vixen_recipe_documents vixen_recipe_document_files)
    endif()
    if(_codegen_need_wsl_bridge)
        _codegen_to_wsl_path("${_yk_dll}" _yk_dll_run)
    else()
        set(_yk_dll_run "${_yk_dll}")
    endif()

    # R841: one pinned-kernel job emits the native recipe services and their private
    # support face. The public ABI is deliberately limited to these fixed headers; the
    # generated implementation stays in the build tree behind the provider targets below.
    set(_recipe_services_dir "${CMAKE_CURRENT_BINARY_DIR}/recipe-services")
    set(_recipe_services_outputs
        "${_recipe_services_dir}/GlyphOutlineInstance.g.hpp"
        "${_recipe_services_dir}/PathInstance.g.hpp"
        "${_recipe_services_dir}/PathPoint.g.hpp"
        "${_recipe_services_dir}/PathSegment.g.hpp"
        "${_recipe_services_dir}/RecipeAnalysisService.g.cpp"
        "${_recipe_services_dir}/RecipeAnalysisService.impl.g.hpp"
        "${_recipe_services_dir}/RecipeAnalysisService.manifest.json"
        "${_recipe_services_dir}/RecipeContainer.g.h"
        "${_recipe_services_dir}/RecipeCpuService.g.cpp"
        "${_recipe_services_dir}/RecipeCpuService.impl.g.hpp"
        "${_recipe_services_dir}/RecipeCpuService.manifest.json"
        "${_recipe_services_dir}/RecipeGpuService.g.cpp"
        "${_recipe_services_dir}/RecipeGpuService.impl.g.hpp"
        "${_recipe_services_dir}/RecipeGpuService.manifest.json"
        "${_recipe_services_dir}/RecipeGpuServiceGlslDispatch.g.inc"
        "${_recipe_services_dir}/RecipeGpuServiceHlslDispatch.g.inc"
        "${_recipe_services_dir}/RecipeGpuServiceModules.g.hpp"
        "${_recipe_services_dir}/RecipePlanService.g.cpp"
        "${_recipe_services_dir}/RecipePlanService.impl.g.hpp"
        "${_recipe_services_dir}/RecipePlanService.manifest.json"
        "${_recipe_services_dir}/RecipeSetLayouts.g.glsl"
        "${_recipe_services_dir}/RecipeSetLayouts.g.hlsl"
        "${_recipe_services_dir}/RecipeSetLayouts.g.hpp"
        "${_recipe_services_dir}/RecipeSetLayouts.manifest.json"
        "${_recipe_services_dir}/RecipeLowering.impl.g.hpp"
        "${_recipe_services_dir}/RecipeScalarDispatch.g.inc"
        "${_recipe_services_dir}/SdfCoreKernels.g.hpp"
        "${_recipe_services_dir}/SdfOpCodes.g.h"
        "${_recipe_services_dir}/YkRecipeAnalysis.h"
        "${_recipe_services_dir}/YkRecipeGpuLowering.h"
        "${_recipe_services_dir}/YkRecipePlan.h"
        "${_recipe_services_dir}/YkRecipeRuntime.h")
    set(_recipe_services_args
        "${_yk_dll_run}" --recipe-services
        --namespace Vixen::SVO::Recipe
        --recipe-opcodes "${_recipe_opcode_source_run}"
        --recipe-kernels "${_recipe_kernel_source_run}"
        --recipe-kernels-extra "${_recipe_glyph_outline_source_run}"
        --recipe-kernels-extra "${_recipe_kernel_extra_source_run}"
        --recipe-kernels-extra "${_recipe_value_kernel_source_run}"
        --recipe-kernels-extra "${_recipe_element_kinds_source_run}"
        --recipe-container "${_recipe_container_run}"
        --out-dir "${_recipe_services_dir_run}")
    # The command above intentionally receives WSL paths. Native Ninja needs the
    # corresponding Windows spelling for every source/input prerequisite instead;
    # use the shared bridge helper rather than declaring a WSL path in DEPENDS.
    set(_recipe_services_dependency_inputs
        "${_recipe_opcode_source_run}"
        "${_recipe_kernel_source_run}"
        "${_recipe_glyph_outline_source_run}"
        "${_recipe_kernel_extra_source_run}"
        "${_recipe_value_kernel_source_run}"
        "${_recipe_element_kinds_source_run}"
        "${_recipe_container_run}")
    set(_recipe_services_native_dependencies)
    foreach(_recipe_services_input IN LISTS _recipe_services_dependency_inputs)
        vixen_codegen_native_dependency_path("${_recipe_services_input}" _recipe_services_input_native)
        list(APPEND _recipe_services_native_dependencies "${_recipe_services_input_native}")
    endforeach()
    add_custom_command(OUTPUT ${_recipe_services_outputs}
        COMMAND "${CMAKE_COMMAND}" -E make_directory "${_recipe_services_dir}"
        COMMAND ${_CODEGEN_RUNNER} ${_recipe_services_args}
        DEPENDS "${_yk_dll}" "${_tool_stamp}" "${VIXEN_ROOT}/libraries/SVO/include/Recipe/generated/RecipeContainer.g.h"
            ${_recipe_simd_input_files} ${_recipe_services_native_dependencies}
        COMMENT "[codegen] emitting pinned-kernel recipe CPU/GPU/analysis services"
        VERBATIM)
    add_custom_target(recipe_services_codegen DEPENDS ${_recipe_services_outputs})

    add_library(recipe_cpu_service STATIC "${_recipe_services_dir}/RecipeCpuService.g.cpp")
    add_library(recipe_gpu_service STATIC "${_recipe_services_dir}/RecipeGpuService.g.cpp")
    add_library(recipe_analysis_service STATIC "${_recipe_services_dir}/RecipeAnalysisService.g.cpp")
    add_library(recipe_plan_service STATIC "${_recipe_services_dir}/RecipePlanService.g.cpp")
    foreach(_recipe_service IN ITEMS recipe_cpu_service recipe_gpu_service recipe_analysis_service recipe_plan_service)
        add_dependencies(${_recipe_service} recipe_services_codegen)
        target_compile_features(${_recipe_service} PRIVATE cxx_std_23)
        target_include_directories(${_recipe_service} PUBLIC "${_recipe_services_dir}")
        target_link_libraries(${_recipe_service} PRIVATE glm)
        target_compile_definitions(${_recipe_service} PUBLIC YK_RECIPE_RUNTIME_BUILD=1)
        if(MSVC)
            target_compile_options(${_recipe_service} PRIVATE /fp:strict /arch:AVX2)
        else()
            target_compile_options(${_recipe_service} PRIVATE -fno-fast-math -ffp-contract=off
                -fvisibility=hidden -fvisibility-inlines-hidden)
        endif()
    endforeach()
    if(TARGET SVO)
        target_include_directories(SVO PUBLIC "${_recipe_services_dir}")
        target_link_libraries(SVO PUBLIC recipe_cpu_service recipe_gpu_service recipe_analysis_service recipe_plan_service)
        add_dependencies(SVO recipe_services_codegen)
    endif()

    set(_oc_args
        "${_yk_dll_run}"
        --schema "${_schema_config_run}" --struct OctreeConfig
        --out-cpp  "${_out_octreeconfig_cpp_run}"
        --out-glsl "${_out_octreeconfig_glsl_run}")
    vixen_add_codegen_check(octreeconfig_check ALL
        COMMAND ${_CODEGEN_RUNNER} ${_oc_args} --check
        COMMENT "[codegen] golden check: OctreeConfig.g.h/.glsl match canonical (Yeroket tool)"
        VERBATIM)
    add_custom_target(octreeconfig_regen
        COMMAND ${_CODEGEN_RUNNER} ${_oc_args}
        COMMENT "[codegen] regenerate OctreeConfig.g.h/.glsl (Yeroket tool)"
        JOB_POOL msbuild
        VERBATIM)

    # --- Channel/material vocabulary (R872.9/R872.10): the pinned kernel owns the channel
    # declarations and the row layout. Runtime mode deliberately emits no pack rows: VIXEN's
    # build carries only the reusable material-id channel and MaterialPackRow shape; pack data is
    # loaded by the editor/look-dev runtime from the selected baked pack.
    set(_channel_vocabulary_args
        "${_yk_dll_run}"
        --channel-vocabulary
        --channels "${_channel_kinds_run}"
        --material-source runtime
        --out-header "${_out_channel_vocabulary_cpp_run}"
        --out-glsl "${_out_channel_vocabulary_glsl_run}")
    vixen_add_codegen_check(channel_vocabulary_check ALL
        COMMAND ${_CODEGEN_RUNNER} ${_channel_vocabulary_args} --check
        COMMENT "[codegen] golden check: runtime channel/material vocabulary matches pinned kernel"
        VERBATIM)
    add_custom_target(channel_vocabulary_regen
        COMMAND ${_CODEGEN_RUNNER} ${_channel_vocabulary_args}
        COMMENT "[codegen] regenerate runtime channel/material vocabulary"
        JOB_POOL msbuild
        VERBATIM)

    # --- RecipeParams via --struct-precision (Recipe-Load-Tier-Contract M2, precision tier):
    # emits BOTH the full-precision RecipeParams struct and a half-precision RecipeParamsHalf
    # packed layout (packHalf2x16) from the SAME [PrecisionEligible]-annotated schema, so the
    # two can never drift apart. Not ALL (unlike the other config structs above) -- this is a
    # milestone prototype, gated the same opt-in way the rest of this file already gates
    # WSL-bridge-vs-native, so a build without dotnet reachable degrades to WARNING like every
    # other target here, never a hard configure failure.
    set(_rp_args
        "${_yk_dll_run}"
        --schema "${_schema_config_run}" --struct-precision RecipeParams
        --out-cpp  "${_out_recipeparams_cpp_run}"
        --out-glsl "${_out_recipeparams_glsl_run}")
    vixen_add_codegen_check(recipeparams_check ALL
        COMMAND ${_CODEGEN_RUNNER} ${_rp_args} --check
        COMMENT "[codegen] golden check: RecipeParams.g.h/.glsl match canonical (Yeroket tool, --struct-precision)"
        VERBATIM)
    add_custom_target(recipeparams_regen
        COMMAND ${_CODEGEN_RUNNER} ${_rp_args}
        COMMENT "[codegen] regenerate RecipeParams.g.h/.glsl (Yeroket tool, --struct-precision)"
        JOB_POOL msbuild
        VERBATIM)

    # The text and path recipes carry fixed-width contour buckets in typed
    # instances that share PathPoint and PathSegment. One run emits one header per
    # type, so the shared types are defined once and included.
    set(_glyph_outline_args
        "${_yk_dll_run}"
        --schema "${_glyph_outline_schema_run}"
        --recipe-parameter-block GlyphOutlineInstance --recipe-parameter-block PathInstance
        --out-cpp-dir "${_out_glyph_outline_cpp_dir_run}"
        --out-glsl-dir "${_out_glyph_outline_glsl_dir_run}"
        --out-layout-hash-dir "${_out_glyph_outline_layout_dir_run}")
    vixen_add_codegen_check(glyph_outline_instance_check ALL
        COMMAND ${_CODEGEN_RUNNER} ${_glyph_outline_args} --check
        COMMENT "[codegen] golden check: GlyphOutlineInstance and PathInstance bucket layouts and std430 fingerprints"
        VERBATIM)
    add_custom_target(glyph_outline_instance_regen
        COMMAND ${_CODEGEN_RUNNER} ${_glyph_outline_args}
        COMMENT "[codegen] regenerate GlyphOutlineInstance and PathInstance C++/GLSL faces and layout fingerprints"
        JOB_POOL msbuild
        VERBATIM)

    # RecipeSimd.g.hpp and SdfRecipeEvalDispatch.g.inc are compiled, so materialize both in the build tree from the
    # pinned kernel snapshot. This target writes nothing into the source tree.
    set(_recipe_simd_build_args
        "${_yk_dll_run}"
        --recipe-simd-cpp
        --carry-output MaterialId
        --carry-output Emission
        --namespace Vixen::SVO::Recipe
        --include <glm/glm.hpp>
        --include Recipe/RecipeRegistry.h
        --include Recipe/RecipeStack.h
        --include Recipe/generated/RecipeContainer.g.h
        --include Recipe/generated/SdfCoreKernels.g.hpp
        --include Recipe/generated/VoxelDocument.g.h
        --recipe-opcodes "${_recipe_opcode_source_run}"
        --recipe-kernels "${_recipe_kernel_source_run}"
        --recipe-kernels-extra "${_recipe_kernel_extra_source_run}"
        --recipe-kernels-extra "${_recipe_glyph_outline_source_run}"
        --recipe-kernels-extra "${_recipe_value_kernel_source_run}"
        --out-header "${_out_recipe_simd_run}"
        --out-eval-dispatch "${_out_recipe_eval_dispatch_run}")
    add_custom_command(
        OUTPUT "${_recipe_simd_build_output}"
        BYPRODUCTS "${_recipe_eval_dispatch_build_output}"
        COMMAND "${CMAKE_COMMAND}" -E make_directory
            "${CMAKE_BINARY_DIR}/generated/include/Recipe/generated"
        COMMAND ${_CODEGEN_RUNNER} ${_recipe_simd_build_args}
        DEPENDS engine_codegen_tool
            "${_yk_root}/.archive-complete"
            ${_recipe_simd_input_files}
        COMMENT "[codegen] generate build-tree RecipeSimd.g.hpp and SdfRecipeEvalDispatch.g.inc from pinned kernel"
        JOB_POOL vixen_codegen
        VERBATIM)
    add_custom_target(recipe_simd_codegen DEPENDS "${_recipe_simd_build_output}")
    # libraries/ is configured before codegen/, so SVO (and everything linking it) is ordered here.
    if(TARGET SVO)
        add_dependencies(SVO recipe_simd_codegen)
    endif()
    add_custom_target(recipe_simd_regen DEPENDS recipe_simd_codegen)

    # The GPU tape evaluator is committed, because UberShaderSplice includes it as a shader source. It carries MaterialId
    # but not Emission: no VIXEN shader calls the emission functions, and they make the file 1.7 times as long. The tool
    # always writes a SIMD header too. That header has no emission, so it stays in this directory and nothing includes it.
    add_custom_command(
        OUTPUT "${_recipe_tape_build_output}"
        COMMAND "${CMAKE_COMMAND}" -E make_directory "${_recipe_tape_build_dir}"
        COMMAND ${_CODEGEN_RUNNER} "${_yk_dll_run}"
            --recipe-simd-cpp
            --carry-output MaterialId
            --namespace Vixen::SVO::Recipe
            --recipe-opcodes "${_recipe_opcode_source_run}"
            --recipe-kernels "${_recipe_kernel_source_run}"
            --recipe-kernels-extra "${_recipe_kernel_extra_source_run}"
            --recipe-kernels-extra "${_recipe_glyph_outline_source_run}"
            --recipe-kernels-extra "${_recipe_value_kernel_source_run}"
            --out-header "${_out_recipe_tape_simd_run}"
            --out-tape-glsl "${_out_recipe_tape_glsl_run}"
        COMMAND "${CMAKE_COMMAND}" -E touch "${_recipe_tape_build_output}"
        DEPENDS engine_codegen_tool
            "${_yk_root}/.archive-complete"
            ${_recipe_simd_input_files}
        COMMENT "[codegen] generate RecipeTapeEval.g.glsl from pinned kernel"
        JOB_POOL vixen_codegen
        VERBATIM)
    vixen_add_checked_target(recipe_tape_eval_check ALL
        COMMAND "${CMAKE_COMMAND}" -E compare_files
            "${_recipe_tape_build_output}" "${_recipe_tape_committed}"
        DEPENDS "${_recipe_tape_build_output}" "${_recipe_tape_committed}"
        COMMENT "[codegen] golden check: RecipeTapeEval.g.glsl matches the pinned kernel (if not: build recipe_tape_eval_regen)"
        VERBATIM)
    add_custom_target(recipe_tape_eval_regen
        COMMAND "${CMAKE_COMMAND}" -E copy_if_different
            "${_recipe_tape_build_output}" "${_recipe_tape_committed}"
        DEPENDS "${_recipe_tape_build_output}"
        COMMENT "[codegen] regenerate RecipeTapeEval.g.glsl from pinned kernel"
        VERBATIM)

    set(_sdf_core_kernel_args
        "${_yk_dll_run}"
        --recipe-kernels-cpp
        --recipe-kernels "${_recipe_kernel_source_run}"
        --recipe-kernels-extra "${_recipe_kernel_extra_source_run}"
        --recipe-kernels-extra "${_recipe_glyph_outline_source_run}"
        --recipe-kernels-extra "${_recipe_value_kernel_source_run}"
        --out-header "${_out_sdf_core_cpp_run}"
        --out-hlsl "${_out_sdf_core_hlsl_run}"
        --out-glsl "${_out_sdf_core_glsl_run}")
    vixen_add_codegen_check(sdf_core_kernels_check ALL
        COMMAND ${_CODEGEN_RUNNER} ${_sdf_core_kernel_args} --check
        COMMENT "[codegen] golden check: SdfCoreKernels C++/HLSL/GLSL match canonical kernels"
        VERBATIM)
    add_custom_target(sdf_core_kernels_regen
        COMMAND ${_CODEGEN_RUNNER} ${_sdf_core_kernel_args}
        COMMENT "[codegen] regenerate SdfCoreKernels C++/HLSL/GLSL from canonical kernels"
        VERBATIM)

    set(_recipe_opcode_mirror_args
        "${_yk_dll_run}"
        --recipe-opcode-mirror
        --recipe-opcodes "${_recipe_opcode_source_run}"
        --recipe-kernels "${_recipe_kernel_source_run}"
        --recipe-kernels-extra "${_recipe_kernel_extra_source_run}"
        --recipe-kernels-extra "${_recipe_glyph_outline_source_run}"
        --recipe-kernels-extra "${_recipe_value_kernel_source_run}"
        --recipe-kernels-extra "${_recipe_element_kinds_source_run}"
        --out-header "${_out_sdf_opcodes_run}")
    vixen_add_codegen_check(recipe_opcode_mirror_check ALL
        COMMAND ${_CODEGEN_RUNNER} ${_recipe_opcode_mirror_args} --check
        COMMENT "[codegen] golden check: SdfOpCodes.g.h matches canonical recipe opcodes"
        VERBATIM)
    add_custom_target(recipe_opcode_mirror_regen
        COMMAND ${_CODEGEN_RUNNER} ${_recipe_opcode_mirror_args}
        COMMENT "[codegen] regenerate SdfOpCodes.g.h from canonical recipe opcodes"
        VERBATIM)

    # --- LightingConfig via the same Yeroket tool (Sampled Lighting Inc0 M1: lights
    # become generated, drift-guarded data types). Generated header lives beside
    # RenderGraph — the future Lighting.glsl/BodyInstanceRayMarch.comp consumer's
    # library — mirroring OctreeConfig's "config lives with its consuming library"
    # convention (SVO owns OctreeConfig because the octree is SVO's core data type).
    set(_lc_args
        "${_yk_dll_run}"
        --schema "${_schema_config_run}" --struct LightingConfig
        --out-cpp  "${_out_lightingconfig_cpp_run}"
        --out-glsl "${_out_lightingconfig_glsl_run}")
    vixen_add_codegen_check(lightingconfig_check ALL
        COMMAND ${_CODEGEN_RUNNER} ${_lc_args} --check
        COMMENT "[codegen] golden check: LightingConfig.g.h/.glsl match canonical (Yeroket tool)"
        VERBATIM)
    add_custom_target(lightingconfig_regen
        COMMAND ${_CODEGEN_RUNNER} ${_lc_args}
        COMMENT "[codegen] regenerate LightingConfig.g.h/.glsl (Yeroket tool)"
        JOB_POOL msbuild
        VERBATIM)

    # GB1 (R857): the native host-side tile resource node consumes the same
    # schema-owned records as the generated scatter/sort systems. Keep these
    # four POD headers drift-guarded beside the other config structs; the GLSL
    # headers are also included by the primary march's generated list bindings.
    set(_tile_binning_struct_regen)
    foreach(_tile_struct IN ITEMS InstanceBound TileBinView TileRankWord InstanceOrder TileBinStats)
        set(_tile_struct_args
            "${_yk_dll_run}"
            --schema "${_schema_config_run}" --struct "${_tile_struct}"
            --out-cpp "${_out_tile_binning_generated_dir}/${_tile_struct}.g.h"
            --out-glsl "${_out_tile_binning_shader_dir}/${_tile_struct}.glsl")
        string(TOLOWER "${_tile_struct}" _tile_struct_lc)
        vixen_add_codegen_check(tile_${_tile_struct_lc}_check ALL
            COMMAND ${_CODEGEN_RUNNER} ${_tile_struct_args} --check
            COMMENT "[codegen] golden check: ${_tile_struct}.g.h/.glsl match canonical tile-binning schema"
            VERBATIM)
        add_custom_target(tile_${_tile_struct_lc}_regen
            COMMAND ${_CODEGEN_RUNNER} ${_tile_struct_args}
            COMMENT "[codegen] regenerate ${_tile_struct}.g.h/.glsl"
            JOB_POOL msbuild
            VERBATIM)
        list(APPEND _tile_binning_struct_regen tile_${_tile_struct_lc}_regen)
    endforeach()
    add_custom_target(tile_binning_structs_regen)
    add_dependencies(tile_binning_structs_regen ${_tile_binning_struct_regen})

    # The GPU-domain [KernelSystem]s form one generated composition consumed by
    # GeneratedSystemStages, so the build derives every system in one pass.
    if(EXISTS "${_schema_sim_framework}/SystemDeclarations.cs"
        AND EXISTS "${_schema_kernel_schema}/SchemaTypes.cs")
        set(_gpu_schema_source_files)
        file(GLOB_RECURSE _vixen_gpu_schema_sources CONFIGURE_DEPENDS
            "${_schema_gpu_source}/*.cs"
            "${_schema_gpu_source}/*.json")
        list(APPEND _gpu_schema_source_files ${_vixen_gpu_schema_sources})

        # Keep the FrameTargets source closure independent of Undertow's full core/src tree, but
        # make the paired campaign inputs explicit. If a future closure adds a runtime-state row,
        # this check must consume the same generated campaign lineage and pending R418 claims as
        # Undertow's source gate; relying on a staged-source default silently drops those sidecars.
        set(_frame_targets_lineage_inputs)
        if(_frame_targets_campaign_lineage)
            list(APPEND _frame_targets_lineage_inputs "${_frame_targets_campaign_lineage}")
        endif()
        if(_frame_targets_pending_migrations)
            file(GLOB_RECURSE _frame_targets_pending_sources CONFIGURE_DEPENDS
                "${_frame_targets_pending_migrations}/*.cs")
            list(APPEND _frame_targets_lineage_inputs ${_frame_targets_pending_sources})
        endif()

        set(_gpu_schema_stage_script "${_cg}/StageGpuSchemaSource.cmake")
        add_custom_target(frame_targets_schema_source_stage
            COMMAND "${CMAKE_COMMAND}"
                "-DSOURCE_ROOT=${_schema_gpu_source}"
                "-DOUTPUT_ROOT=${_schema_gpu_staged}"
                -P "${_gpu_schema_stage_script}"
            DEPENDS ${_gpu_schema_source_files}
                "${_gpu_schema_stage_script}"
            COMMENT "[codegen] stage VIXEN FrameTargets schema source from ${_schema_gpu_source}"
            VERBATIM)

        # This list is the renderer-owned schema surface. Each declared root contributes its
        # typed-reference closure, so future vixen:* kinds join the same canonical schema artifact.
        set(_frame_targets_schema_args
            "${_yk_dll_run}" --schema-json-source
            --schema-source "${_schema_gpu_staged_run}"
            --schema-kernel-source "${_schema_kernel_schema_run}"
            --out-json "${_out_gpu_schema_json_run}")
        foreach(_schema_closure_root IN LISTS _gpu_schema_closure_roots)
            list(APPEND _frame_targets_schema_args --schema-closure-root "${_schema_closure_root}")
        endforeach()
        if(_frame_targets_campaign_lineage_run)
            list(APPEND _frame_targets_schema_args
                --campaign-save-lineage "${_frame_targets_campaign_lineage_run}")
        endif()
        if(_frame_targets_pending_migrations_run)
            list(APPEND _frame_targets_schema_args
                --pending-migrations "${_frame_targets_pending_migrations_run}")
        endif()
        vixen_add_checked_target(frame_targets_schema_check ALL
            COMMAND ${_CODEGEN_RUNNER} ${_frame_targets_schema_args} --check
            DEPENDS "${_yk_dll}" "${_tool_stamp}" engine_codegen_tool
                ${_gpu_schema_source_files} ${_frame_targets_lineage_inputs}
            COMMENT "[frame_targets_schema_check] FrameTargets schema JSON matches ${_schema_gpu_source}${_frame_targets_undertow_note}${_frame_targets_pin_note} (on drift: cmake --build <build-dir> --target frame_targets_refresh regenerates schema JSON, typed refs, composition outputs and UI SPIR-V together)"
            JOB_POOL vixen_codegen
            VERBATIM)
        add_dependencies(frame_targets_schema_check frame_targets_schema_source_stage)
        add_custom_target(frame_targets_schema_regen
            COMMAND ${_CODEGEN_RUNNER} ${_frame_targets_schema_args}
            COMMENT "[codegen] regenerate FrameTargets schema JSON"
            JOB_POOL msbuild
            VERBATIM)
        add_dependencies(frame_targets_schema_regen engine_codegen_tool frame_targets_schema_source_stage)

        set(_frame_targets_ref_args
            "${_yk_dll_run}" --gaia-kind-cs
            --schema-json "${_out_gpu_schema_json_run}"
            --out-cs "${_out_gpu_kind_cs_run}"
            --namespace Vixen.Codegen.Gpu)
        vixen_add_codegen_check(frame_targets_ref_check ALL
            COMMAND ${_CODEGEN_RUNNER} ${_frame_targets_ref_args} --check
            COMMENT "[codegen] golden check: FrameTargetsRef matches the canonical schema (on drift: cmake --build <build-dir> --target frame_targets_refresh regenerates schema JSON, typed refs, composition outputs and UI SPIR-V together)"
            VERBATIM)
        add_dependencies(frame_targets_ref_check frame_targets_schema_check)
        add_custom_target(frame_targets_ref_regen
            COMMAND ${_CODEGEN_RUNNER} ${_frame_targets_ref_args}
            COMMENT "[codegen] regenerate FrameTargetsRef"
            JOB_POOL msbuild
            VERBATIM)
        add_dependencies(frame_targets_ref_regen frame_targets_schema_regen)

        # R879.4: the kind manifest beside the generated rows, and the C++/GLSL faces of the RL0 band
        # rows derived from their kinds (no [GpuStruct], no hand struct).
        set(_gpu_kind_manifest_args
            "${_yk_dll_run}" --schema-type-manifest-cs gpu
            --schema-json "${_out_gpu_schema_json_run}"
            --kind-namespace Vixen.Codegen.Gpu
            --manifest-namespace Vixen.Codegen.Gpu.Generated
            --out-cs "${_out_gpu_kind_manifest_cs_run}")
        vixen_add_codegen_check(gpu_kind_manifest_check ALL
            COMMAND ${_CODEGEN_RUNNER} ${_gpu_kind_manifest_args} --check
            COMMENT "[codegen] golden check: the vixen: kind manifest matches the GPU schema document"
            VERBATIM)
        add_dependencies(gpu_kind_manifest_check frame_targets_schema_check)
        add_custom_target(gpu_kind_manifest_regen
            COMMAND ${_CODEGEN_RUNNER} ${_gpu_kind_manifest_args}
            COMMENT "[codegen] regenerate the vixen: kind manifest"
            JOB_POOL msbuild
            VERBATIM)
        add_dependencies(gpu_kind_manifest_regen frame_targets_schema_regen)
        set(_gpu_kind_face_regen)
        foreach(_kind_face IN ITEMS InstanceRecipe RecipeLodBand InstanceBand)
            set(_kind_face_args
                "${_yk_dll_run}"
                --schema "${_schema_gpu_generated_run}" --struct "Vixen.Codegen.Gpu.${_kind_face}"
                --out-cpp "${_out_tile_binning_generated_dir}/${_kind_face}.g.h"
                --out-glsl "${_out_tile_binning_shader_dir}/${_kind_face}.glsl")
            string(TOLOWER "${_kind_face}" _kind_face_lc)
            vixen_add_codegen_check(kind_${_kind_face_lc}_check ALL
                COMMAND ${_CODEGEN_RUNNER} ${_kind_face_args} --check
                COMMENT "[codegen] golden check: ${_kind_face}.g.h/.glsl match the vixen: kind's derived facet"
                VERBATIM)
            add_dependencies(kind_${_kind_face_lc}_check gpu_kind_manifest_check frame_targets_ref_check)
            add_custom_target(kind_${_kind_face_lc}_regen
                COMMAND ${_CODEGEN_RUNNER} ${_kind_face_args}
                COMMENT "[codegen] regenerate ${_kind_face}.g.h/.glsl from its kind"
                JOB_POOL msbuild
                VERBATIM)
            add_dependencies(kind_${_kind_face_lc}_regen gpu_kind_manifest_regen frame_targets_ref_regen)
            list(APPEND _gpu_kind_face_regen kind_${_kind_face_lc}_regen)
        endforeach()
        set(_gpu_systems_inputs
            "${_yk_dll_run}"
            --schema "${_schema_gpu_systems_run}"
            --schema "${_schema_aa_callables_run}"
            --schema "${_schema_lod_callables_run}"
            --schema "${_schema_light_callables_run}"
            --schema "${_schema_gpu_generated_run}"
            --schema "${_schema_kernel_runtime_run}"
            --schema "${_schema_kernel_runtime_run}/Channels"
            --schema "${_schema_kernel_runtime_run}/RenderChannels"
            --schema "${_schema_sim_framework_run}"
            --schema "${_schema_config_run}"
            --schema-json "${_out_gpu_schema_json_run}")
        set(_gpu_systems_args ${_gpu_systems_inputs}
            --gaia-gpu-schedule --stack-hash "${_gpu_systems_stack_hash}"
            --out-manifest "${_out_gpu_systems_manifest_run}"
            --out-glsl-dir "${_out_gpu_systems_glsl_dir_run}")
        vixen_add_codegen_check(gpu_systems_check ALL
            COMMAND ${_CODEGEN_RUNNER} ${_gpu_systems_args} --check
            COMMENT "[codegen] golden check: GPU system manifest, shaders and schedule match their systems"
            VERBATIM)
        add_dependencies(gpu_systems_check frame_targets_schema_check frame_targets_ref_check gpu_kind_manifest_check)
        add_custom_target(gpu_systems_regen
            COMMAND ${_CODEGEN_RUNNER} ${_gpu_systems_args}
            COMMENT "[codegen] regenerate GPU system manifest, shaders and schedule"
            JOB_POOL msbuild
            VERBATIM)
        add_dependencies(gpu_systems_regen frame_targets_ref_regen gpu_kind_manifest_regen)

        set(_render_system_support_kind_args)
        if(_schema_content_declarations_run)
            list(APPEND _render_system_support_kind_args
                --support-kinds "${_schema_content_declarations_run}")
        endif()
        if(_schema_content_generated_run)
            list(APPEND _render_system_support_kind_args
                --support-kinds "${_schema_content_generated_run}")
        endif()
        set(_render_systems_args
            "${_yk_dll_run}"
            --schema "${_schema_gpu_systems_run}"
            --schema "${_schema_light_callables_run}"
            --schema "${_schema_gpu_generated_run}"
            --schema "${_schema_kernel_runtime_run}"
            --schema "${_schema_sim_framework_run}"
            --schema "${_schema_config_run}"
            --channels "${_schema_kernel_runtime_run}/Channels"
            --channels "${_schema_kernel_runtime_run}/RenderChannels"
            ${_render_system_support_kind_args}
            --out-header "${_out_render_systems_header_run}"
            --out-glsl "${_out_render_systems_glsl_run}"
            --out-support-glsl "${_out_render_system_types_glsl_run}"
            --out-json "${_out_render_systems_json_run}"
            --render-systems)
        vixen_add_codegen_check(render_systems_check ALL
            COMMAND ${_CODEGEN_RUNNER} ${_render_systems_args} --check
            COMMENT "[codegen] golden check: render-system vocabulary and image binding plan match its systems"
            VERBATIM)
        add_dependencies(render_systems_check engine_codegen_tool)
        add_custom_target(render_systems_regen
            COMMAND ${_CODEGEN_RUNNER} ${_render_systems_args}
            COMMENT "[codegen] regenerate render-system vocabulary and image binding plan"
            JOB_POOL msbuild
            VERBATIM)
        add_dependencies(render_systems_regen engine_codegen_tool)
        # One supported refresh: schema, typed refs, composition outputs and UI SPIR-V.
        if(TARGET ui_shader_spirv_regen)
            add_custom_target(frame_targets_refresh)
            add_dependencies(frame_targets_refresh gpu_systems_regen render_systems_regen ui_shader_spirv_regen
                tile_binning_structs_regen ${_gpu_kind_face_regen})
            # Merged SDI headers derive from the shaders just regenerated; without this step
            # runtime keeps stale layouts (T-5477, T-5585). A separate target, ordered after
            # the regens, so the standalone sdi_merged_regen keeps no codegen prerequisites.
            if(TARGET sdi_tool)
                add_custom_target(frame_targets_sdi_regen
                    COMMAND sdi_tool merge-variants "${CMAKE_CURRENT_SOURCE_DIR}/../shaders/sdi-variants.json"
                    WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/.."
                    COMMENT "[codegen] regenerate merged SDI headers after shader regeneration"
                    VERBATIM)
                add_dependencies(frame_targets_sdi_regen sdi_tool gpu_systems_regen render_systems_regen
                    ui_shader_spirv_regen tile_binning_structs_regen ${_gpu_kind_face_regen})
                add_dependencies(frame_targets_refresh frame_targets_sdi_regen)
            endif()
        endif()
    else()
        message(WARNING
            "[codegen] GPU-system drift guard DISABLED: "
            "the pinned kernel schema or Undertow.Sim.Framework/SystemDeclarations.cs is unavailable")
    endif()

    # --- R859 (QC2): render settings store. Closure over the module declarations (the one root
    # pulls the profile kind and, with attachers, every options kind), then the kernel settings
    # module emits the native rows, descriptor table and record reader.
    file(GLOB_RECURSE _settings_schema_sources CONFIGURE_DEPENDS "${_schema_settings_source}/*.cs")
    set(_settings_stage_script "${_cg}/StageGpuSchemaSource.cmake")
    add_custom_target(render_settings_schema_source_stage
        COMMAND "${CMAKE_COMMAND}"
            "-DSOURCE_ROOT=${_schema_settings_source}"
            "-DOUTPUT_ROOT=${_schema_settings_staged}"
            -P "${_settings_stage_script}"
        DEPENDS ${_settings_schema_sources} "${_settings_stage_script}"
        COMMENT "[codegen] stage render settings schema source from ${_schema_settings_source}"
        VERBATIM)
    set(_render_settings_schema_args
        "${_yk_dll_run}" --schema-json-source
        --schema-source "${_schema_settings_staged_run}"
        --schema-kernel-source "${_schema_kernel_schema_run}"
        --schema-closure-root RenderPathSettings --schema-closure-attachers
        --out-json "${_out_settings_schema_json_run}")
    vixen_add_checked_target(render_settings_schema_check ALL
        COMMAND ${_CODEGEN_RUNNER} ${_render_settings_schema_args} --check
        DEPENDS "${_yk_dll}" "${_tool_stamp}" engine_codegen_tool ${_settings_schema_sources}
        COMMENT "[render_settings_schema_check] render settings schema JSON matches ${_schema_settings_source} (on drift: --target render_settings_regen)"
        JOB_POOL vixen_codegen
        VERBATIM)
    add_dependencies(render_settings_schema_check render_settings_schema_source_stage)
    add_custom_target(render_settings_schema_regen
        COMMAND ${_CODEGEN_RUNNER} ${_render_settings_schema_args}
        COMMENT "[codegen] regenerate render settings schema JSON"
        JOB_POOL msbuild
        VERBATIM)
    add_dependencies(render_settings_schema_regen engine_codegen_tool render_settings_schema_source_stage)

    set(_render_settings_args
        "${_yk_dll_run}" --settings-config
        --schema-json "${_out_settings_schema_json_run}"
        --codegen-config "${_settings_codegen_config_run}"
        --out-header "${_out_settings_header_run}"
        --out-cpp "${_out_settings_cpp_run}"
        --namespace Vixen::Settings)
    vixen_add_codegen_check(render_settings_check ALL
        COMMAND ${_CODEGEN_RUNNER} ${_render_settings_args} --check
        COMMENT "[codegen] golden check: render settings store matches its schema (on drift: --target render_settings_regen)"
        VERBATIM)
    add_dependencies(render_settings_check render_settings_schema_check)
    add_custom_target(render_settings_regen
        COMMAND ${_CODEGEN_RUNNER} ${_render_settings_args}
        COMMENT "[codegen] regenerate render settings store"
        JOB_POOL msbuild
        VERBATIM)
    add_dependencies(render_settings_regen render_settings_schema_regen)

    # --- ShadowConfig via the same Yeroket tool (Sampled Lighting Inc1 M4: shadow-pass
    # compute budget as drift-guarded data). Generated header lives beside RenderGraph,
    # mirroring LightingConfig's own "config lives with its consuming library" convention.
    set(_sc_args
        "${_yk_dll_run}"
        --schema "${_schema_config_run}" --struct ShadowConfig
        --out-cpp  "${_out_shadowconfig_cpp_run}"
        --out-glsl "${_out_shadowconfig_glsl_run}")
    vixen_add_codegen_check(shadowconfig_check ALL
        COMMAND ${_CODEGEN_RUNNER} ${_sc_args} --check
        COMMENT "[codegen] golden check: ShadowConfig.g.h/.glsl match canonical (Yeroket tool)"
        VERBATIM)
    add_custom_target(shadowconfig_regen
        COMMAND ${_CODEGEN_RUNNER} ${_sc_args}
        COMMENT "[codegen] regenerate ShadowConfig.g.h/.glsl (Yeroket tool)"
        JOB_POOL msbuild
        VERBATIM)

    # --- AccumulationConfig via the same Yeroket tool (Sampled Lighting Inc2 M1: temporal-
    # accumulation compute budget as drift-guarded data). Generated header lives beside
    # RenderGraph, mirroring ShadowConfig's own "config lives with its consuming library" convention.
    set(_ac_args
        "${_yk_dll_run}"
        --schema "${_schema_config_run}" --struct AccumulationConfig
        --out-cpp  "${_out_accumulationconfig_cpp_run}"
        --out-glsl "${_out_accumulationconfig_glsl_run}")
    vixen_add_codegen_check(accumulationconfig_check ALL
        COMMAND ${_CODEGEN_RUNNER} ${_ac_args} --check
        COMMENT "[codegen] golden check: AccumulationConfig.g.h/.glsl match canonical (Yeroket tool)"
        VERBATIM)
    add_custom_target(accumulationconfig_regen
        COMMAND ${_CODEGEN_RUNNER} ${_ac_args}
        COMMENT "[codegen] regenerate AccumulationConfig.g.h/.glsl (Yeroket tool)"
        JOB_POOL msbuild
        VERBATIM)

    # --- PrevCameraConfig via the same Yeroket tool (Sampled Lighting Inc2 M3: prev-frame
    # camera matrix plumbing for M4's reprojection). Generated header lives beside RenderGraph,
    # mirroring AccumulationConfig's own "config lives with its consuming library" convention.
    set(_pcc_args
        "${_yk_dll_run}"
        --schema "${_schema_config_run}" --struct PrevCameraConfig
        --out-cpp  "${_out_prevcameraconfig_cpp_run}"
        --out-glsl "${_out_prevcameraconfig_glsl_run}")
    vixen_add_codegen_check(prevcameraconfig_check ALL
        COMMAND ${_CODEGEN_RUNNER} ${_pcc_args} --check
        COMMENT "[codegen] golden check: PrevCameraConfig.g.h/.glsl match canonical (Yeroket tool)"
        VERBATIM)
    add_custom_target(prevcameraconfig_regen
        COMMAND ${_CODEGEN_RUNNER} ${_pcc_args}
        COMMENT "[codegen] regenerate PrevCameraConfig.g.h/.glsl (Yeroket tool)"
        JOB_POOL msbuild
        VERBATIM)

    # R494 instance correspondence shares the pinned GPU POD declaration route.
    set(_bim_args "${_yk_dll_run}"
        --schema "${_schema_config_run}" --struct BodyInstanceMotion
        --out-cpp "${_out_bodyinstancemotion_cpp_run}"
        --out-glsl "${_out_bodyinstancemotion_glsl_run}")
    vixen_add_codegen_check(bodyinstancemotion_check ALL
        COMMAND ${_CODEGEN_RUNNER} ${_bim_args} --check
        COMMENT "[codegen] golden check: BodyInstanceMotion shared layout"
        VERBATIM)
    add_custom_target(bodyinstancemotion_regen
        COMMAND ${_CODEGEN_RUNNER} ${_bim_args}
        JOB_POOL msbuild VERBATIM)

    set(_body_instance_args "${_yk_dll_run}"
        --schema "${_schema_config_run}" --struct BodyInstance
        --out-cpp "${_out_bodyinstance_cpp_run}"
        --out-glsl "${_out_bodyinstance_glsl_run}")
    vixen_add_codegen_check(bodyinstance_check ALL
        COMMAND ${_CODEGEN_RUNNER} ${_body_instance_args} --check
        COMMENT "[codegen] golden check: BodyInstance shared layout"
        VERBATIM)
    if(TARGET SVO)
        add_dependencies(SVO bodyinstance_check)
    endif()
    add_custom_target(bodyinstance_regen
        COMMAND ${_CODEGEN_RUNNER} ${_body_instance_args}
        JOB_POOL msbuild VERBATIM)

    # --- ReservoirConfig via the same Yeroket tool (Sampled Lighting Inc3 M3: ReSTIR
    # reservoir-sampling compute budget as drift-guarded data). Generated header lives
    # beside RenderGraph, mirroring PrevCameraConfig's own "config lives with its
    # consuming library" convention. Scaffolding for M4/M5 — see ReservoirConfig.cs's
    # file header for the M3-scope note (reservoirEnabled + lightTreeCutThreshold are
    # the only fields consumed this milestone).
    set(_rc_args
        "${_yk_dll_run}"
        --schema "${_schema_config_run}" --struct ReservoirConfig
        --out-cpp  "${_out_reservoirconfig_cpp_run}"
        --out-glsl "${_out_reservoirconfig_glsl_run}")
    vixen_add_codegen_check(reservoirconfig_check ALL
        COMMAND ${_CODEGEN_RUNNER} ${_rc_args} --check
        COMMENT "[codegen] golden check: ReservoirConfig.g.h/.glsl match canonical (Yeroket tool)"
        VERBATIM)
    add_custom_target(reservoirconfig_regen
        COMMAND ${_CODEGEN_RUNNER} ${_rc_args}
        COMMENT "[codegen] regenerate ReservoirConfig.g.h/.glsl (Yeroket tool)"
        JOB_POOL msbuild
        VERBATIM)

    # --- ProbeGridConfig via the same Yeroket tool (Sampled Lighting Inc4 M2: DDGI
    # probe-grid placement + compute budget as drift-guarded data). Generated header
    # lives beside RenderGraph, mirroring ReservoirConfig's own "config lives with its
    # consuming library" convention. Scaffolding for M3-M6 — see ProbeGridConfig.cs's
    # file header for the M2-scope note (no probe-update shader reads it yet).
    set(_pgc_args
        "${_yk_dll_run}"
        --schema "${_schema_config_run}" --struct ProbeGridConfig
        --out-cpp  "${_out_probegridconfig_cpp_run}"
        --out-glsl "${_out_probegridconfig_glsl_run}")
    vixen_add_codegen_check(probegridconfig_check ALL
        COMMAND ${_CODEGEN_RUNNER} ${_pgc_args} --check
        COMMENT "[codegen] golden check: ProbeGridConfig.g.h/.glsl match canonical (Yeroket tool)"
        VERBATIM)
    add_custom_target(probegridconfig_regen
        COMMAND ${_CODEGEN_RUNNER} ${_pgc_args}
        COMMENT "[codegen] regenerate ProbeGridConfig.g.h/.glsl (Yeroket tool)"
        JOB_POOL msbuild
        VERBATIM)

    # --- LightTreeBuffer via the same Yeroket tool (Sampled Lighting Inc3 M4: GPU-side
    # mirror of LightTree.h's CPU LightTreeNode, uploaded per-body so RIS candidate
    # generation can sample the SAME mip-cut light-tree the M3 brute-force reference
    # validates against). Generated header lives beside RenderGraph, mirroring
    # ReservoirConfig's own "config lives with its consuming library" convention.
    set(_ltb_args
        "${_yk_dll_run}"
        --schema "${_schema_config_run}" --struct LightTreeBuffer
        --out-cpp  "${_out_lighttreebuffer_cpp_run}"
        --out-glsl "${_out_lighttreebuffer_glsl_run}")
    vixen_add_codegen_check(lighttreebuffer_check ALL
        COMMAND ${_CODEGEN_RUNNER} ${_ltb_args} --check
        COMMENT "[codegen] golden check: LightTreeBuffer.g.h/.glsl match canonical (Yeroket tool)"
        VERBATIM)
    add_custom_target(lighttreebuffer_regen
        COMMAND ${_CODEGEN_RUNNER} ${_ltb_args}
        COMMENT "[codegen] regenerate LightTreeBuffer.g.h/.glsl (Yeroket tool)"
        JOB_POOL msbuild
        VERBATIM)

    set(_mb_args
        "${_yk_dll_run}"
        --schema "${_schema_config_run}" --struct MiningBeamBuffer
        --out-cpp  "${_out_miningbeambuffer_cpp_run}"
        --out-glsl "${_out_miningbeambuffer_glsl_run}")
    vixen_add_codegen_check(miningbeambuffer_check ALL
        COMMAND ${_CODEGEN_RUNNER} ${_mb_args} --check
        COMMENT "[codegen] golden check: MiningBeamBuffer.g.h/.glsl match canonical schema"
        VERBATIM)
    add_custom_target(miningbeambuffer_regen
        COMMAND ${_CODEGEN_RUNNER} ${_mb_args}
        COMMENT "[codegen] regenerate MiningBeamBuffer.g.h/.glsl from canonical schema"
        JOB_POOL msbuild
        VERBATIM)

    # --- ReservoirRecord via the same Yeroket tool (Sampled Lighting Inc3 M4: per-pixel
    # RIS/ReSTIR reservoir record — ping-ponged CURRENT/PREVIOUS SSBOs, one record per
    # pixel). Generated header lives beside RenderGraph, mirroring LightTreeBuffer's own
    # "config lives with its consuming library" convention.
    set(_rr_args
        "${_yk_dll_run}"
        --schema "${_schema_config_run}" --struct ReservoirRecord
        --out-cpp  "${_out_reservoirrecord_cpp_run}"
        --out-glsl "${_out_reservoirrecord_glsl_run}")
    vixen_add_codegen_check(reservoirrecord_check ALL
        COMMAND ${_CODEGEN_RUNNER} ${_rr_args} --check
        COMMENT "[codegen] golden check: ReservoirRecord.g.h/.glsl match canonical (Yeroket tool)"
        VERBATIM)
    add_custom_target(reservoirrecord_regen
        COMMAND ${_CODEGEN_RUNNER} ${_rr_args}
        COMMENT "[codegen] regenerate ReservoirRecord.g.h/.glsl (Yeroket tool)"
        JOB_POOL msbuild
        VERBATIM)

    # --- EmitterSample via the same Yeroket tool (R502 count-agnostic lighting S0: emitter data records).
    set(_emittersample_args
        "${_yk_dll_run}"
        --schema "${_schema_config_run}" --struct EmitterSample
        --out-cpp  "${_out_emittersample_cpp_run}"
        --out-glsl "${_out_emittersample_glsl_run}")
    vixen_add_codegen_check(emittersample_check ALL
        COMMAND ${_CODEGEN_RUNNER} ${_emittersample_args} --check
        COMMENT "[codegen] golden check: EmitterSample.g.h/.glsl match canonical (Yeroket tool)"
        VERBATIM)
    add_custom_target(emittersample_regen
        COMMAND ${_CODEGEN_RUNNER} ${_emittersample_args}
        COMMENT "[codegen] regenerate EmitterSample.g.h/.glsl (Yeroket tool)"
        JOB_POOL msbuild
        VERBATIM)

    # --- EmitterTotals via the same Yeroket tool (R502 count-agnostic lighting S0: emitter data records).
    set(_emittertotals_args
        "${_yk_dll_run}"
        --schema "${_schema_config_run}" --struct EmitterTotals
        --out-cpp  "${_out_emittertotals_cpp_run}"
        --out-glsl "${_out_emittertotals_glsl_run}")
    vixen_add_codegen_check(emittertotals_check ALL
        COMMAND ${_CODEGEN_RUNNER} ${_emittertotals_args} --check
        COMMENT "[codegen] golden check: EmitterTotals.g.h/.glsl match canonical (Yeroket tool)"
        VERBATIM)
    add_custom_target(emittertotals_regen
        COMMAND ${_CODEGEN_RUNNER} ${_emittertotals_args}
        COMMENT "[codegen] regenerate EmitterTotals.g.h/.glsl (Yeroket tool)"
        JOB_POOL msbuild
        VERBATIM)

    # --- RecipeEmitterEntry via the same Yeroket tool (R502 count-agnostic lighting S0: emitter data records).
    set(_recipeemitterentry_args
        "${_yk_dll_run}"
        --schema "${_schema_config_run}" --struct RecipeEmitterEntry
        --out-cpp  "${_out_recipeemitterentry_cpp_run}"
        --out-glsl "${_out_recipeemitterentry_glsl_run}")
    vixen_add_codegen_check(recipeemitterentry_check ALL
        COMMAND ${_CODEGEN_RUNNER} ${_recipeemitterentry_args} --check
        COMMENT "[codegen] golden check: RecipeEmitterEntry.g.h/.glsl match canonical (Yeroket tool)"
        VERBATIM)
    add_custom_target(recipeemitterentry_regen
        COMMAND ${_CODEGEN_RUNNER} ${_recipeemitterentry_args}
        COMMENT "[codegen] regenerate RecipeEmitterEntry.g.h/.glsl (Yeroket tool)"
        JOB_POOL msbuild
        VERBATIM)

    # --- SparseEmitterEntry via the same Yeroket tool (R502 count-agnostic lighting S0: emitter data records).
    set(_sparseemitterentry_args
        "${_yk_dll_run}"
        --schema "${_schema_config_run}" --struct SparseEmitterEntry
        --out-cpp  "${_out_sparseemitterentry_cpp_run}"
        --out-glsl "${_out_sparseemitterentry_glsl_run}")
    vixen_add_codegen_check(sparseemitterentry_check ALL
        COMMAND ${_CODEGEN_RUNNER} ${_sparseemitterentry_args} --check
        COMMENT "[codegen] golden check: SparseEmitterEntry.g.h/.glsl match canonical (Yeroket tool)"
        VERBATIM)
    add_custom_target(sparseemitterentry_regen
        COMMAND ${_CODEGEN_RUNNER} ${_sparseemitterentry_args}
        COMMENT "[codegen] regenerate SparseEmitterEntry.g.h/.glsl (Yeroket tool)"
        JOB_POOL msbuild
        VERBATIM)

    # --- Hud [View] schema via the same Yeroket tool (View Contract Inc-2: renamed from EditorHud).
    # The generated header lives under application/main — it is a CONSUMER artifact (the native
    # HudView), not an engine one; the engine only sees the generic Ui/IView.h seam.
    set(_view_args
        "${_yk_dll_run}"
        --schema "${_schema_view_run}" --view Hud
        --out-header "${_out_hud_header_run}")
    vixen_add_codegen_check(view_hud_check ALL
        COMMAND ${_CODEGEN_RUNNER} ${_view_args} --check
        COMMENT "[codegen] golden check: Hud.g.h matches canonical [View] schema (Yeroket tool)"
        VERBATIM)
    add_custom_target(view_hud_regen
        COMMAND ${_CODEGEN_RUNNER} ${_view_args}
        COMMENT "[codegen] regenerate Hud.g.h (Yeroket tool)"
        JOB_POOL msbuild
        VERBATIM)

    # --- EditorLayers [View] schema (Inc-A2): the editor layer view's data-model, giving the
    # editor a real DirtyVariable target for the first time (View-Model-Binding-Inc-A2-Plan-
    # 2026-07.md). Only --view is needed here (no markup/blob/writer sibling) — the editor panel documents are
    # hand-authored data-bound markup, not composed from a generated RML fragment like hud.rml.
    set(_view_editor_layers_args
        "${_yk_dll_run}"
        --schema "${_schema_all_run}" --view EditorLayers
        --out-header "${_out_editor_layers_header_run}")
    vixen_add_codegen_check(view_editor_layers_check ALL
        COMMAND ${_CODEGEN_RUNNER} ${_view_editor_layers_args} --check
        COMMENT "[codegen] golden check: EditorLayers.g.h matches canonical [View] schema (Yeroket tool)"
        VERBATIM)
    add_custom_target(view_editor_layers_regen
        COMMAND ${_CODEGEN_RUNNER} ${_view_editor_layers_args}
        COMMENT "[codegen] regenerate EditorLayers.g.h (Yeroket tool)"
        JOB_POOL msbuild
        VERBATIM)

    # --- PanelLayout [View] schema (R766): the panel dock's layout state, bound by the dock chrome
    # (assets/ui/dock.rml) and read back by agents over the AppFlow channel.
    set(_view_panel_layout_args
        "${_yk_dll_run}"
        --schema "${_schema_view_run}" --view PanelLayout
        --out-header "${_out_panel_layout_header_run}")
    vixen_add_codegen_check(view_panel_layout_check ALL
        COMMAND ${_CODEGEN_RUNNER} ${_view_panel_layout_args} --check
        COMMENT "[codegen] golden check: PanelLayout.g.h matches canonical [View] schema (Yeroket tool)"
        VERBATIM)
    add_custom_target(view_panel_layout_regen
        COMMAND ${_CODEGEN_RUNNER} ${_view_panel_layout_args}
        COMMENT "[codegen] regenerate PanelLayout.g.h (Yeroket tool)"
        JOB_POOL msbuild
        VERBATIM)

    # --- Hud RML data-binding partial (View Contract Inc-2, Task 8: RmlMarkupEmitter's --view-markup
    # sibling of --view above). Hud.view.rml is a committed, generated FRAGMENT (not a full document)
    # composed by hand into hud.rml's marked GEN:hud-bindings region — this target only guards the
    # fragment itself against schema drift; the composed hud.rml is proven live by
    # test_hud_render_capture (the real-GPU byte-exact gate), not a second textual diff here.
    set(_view_markup_args
        "${_yk_dll_run}"
        --schema "${_schema_view_run}" --view-markup Hud
        --out-rml "${_out_hud_rml_run}")
    vixen_add_codegen_check(view_hud_markup_check ALL
        COMMAND ${_CODEGEN_RUNNER} ${_view_markup_args} --check
        COMMENT "[codegen] golden check: Hud.view.rml matches canonical [View] schema (Yeroket tool)"
        VERBATIM)
    add_custom_target(view_hud_markup_regen
        COMMAND ${_CODEGEN_RUNNER} ${_view_markup_args}
        COMMENT "[codegen] regenerate Hud.view.rml (Yeroket tool)"
        JOB_POOL msbuild
        VERBATIM)

    # --- Hud reflection blob (View Contract Inc-2b): --view-blob emits a constexpr C++ header
    # (the generic BlobView's compile-time delivery) AND a runtime .viewblob data file. Both are
    # committed + drift-guarded against the canonical [View] schema, like every other generated artifact.
    set(_view_blob_args
        "${_yk_dll_run}"
        --schema "${_schema_view_run}" --view-blob Hud
        --out-header  "${_out_hud_blob_header_run}"
        --out-datafile "${_out_hud_blob_data_run}")
    vixen_add_codegen_check(view_hud_blob_check ALL
        COMMAND ${_CODEGEN_RUNNER} ${_view_blob_args} --check
        COMMENT "[codegen] golden check: Hud.blob.g.h + hud.viewblob match canonical [View] schema"
        VERBATIM)
    add_custom_target(view_hud_blob_regen
        COMMAND ${_CODEGEN_RUNNER} ${_view_blob_args}
        COMMENT "[codegen] regenerate Hud.blob.g.h + hud.viewblob"
        JOB_POOL msbuild
        VERBATIM)

    # --- Hud C# data-upload writer (View Contract Inc-3): --view-writer emits the typed
    # HudViewWriter (Hud.view.g.cs) — the C# upload face. Committed + drift-guarded like every
    # other generated artifact. NOT compiled in VIXEN (no C# build here); exercised by the
    # Yeroket NUnit tests. The C++ round-trip proof (test_view_wire_roundtrip) consumes the same
    # UTVA wire this writer emits.
    set(_view_writer_args
        "${_yk_dll_run}"
        --schema "${_schema_view_run}" --view-writer Hud
        --out-cs "${_out_hud_writer_cs_run}")
    vixen_add_codegen_check(view_hud_writer_check ALL
        COMMAND ${_CODEGEN_RUNNER} ${_view_writer_args} --check
        COMMENT "[codegen] golden check: Hud.view.g.cs matches canonical [View] schema (Yeroket tool)"
        VERBATIM)
    add_custom_target(view_hud_writer_regen
        COMMAND ${_CODEGEN_RUNNER} ${_view_writer_args}
        COMMENT "[codegen] regenerate Hud.view.g.cs (Yeroket tool)"
        JOB_POOL msbuild
        VERBATIM)

    # --- AppFlow schema (View Contract Inc-4, M1): --appflow generates AppFlow.g.h from
    # AppFlowReference.cs's [Flow*]-attributed enums/classes — retires the Inc-1 hand-authored
    # mirror (TODO(appflow-codegen)). Committed + drift-guarded like every other generated artifact.
    # AppFlow resolves [FlowDataTarget] names against the same complete ordered noun model as
    # ViewNounId: VIXEN-native [View] schemas only; Underset catalogue nouns arrive as data.
    set(_appflow_args
        "${_yk_dll_run}"
        --schema "${_schema_appflow_run}" --appflow
        --view-schema "${_schema_view_run}"
        --exclude VectorProof
        # HudSections.cs supplies VIXEN's native per-section decode faces. Their names mirror
        # pack-supplied sections, so exclude them from noun/AppFlow enumeration to avoid
        # duplicate enumerators.
        --exclude UndertowHud
        --exclude UndertowHudFactions
        --exclude UndertowHudEvents
        --exclude UndertowHudInspect
        --exclude UndertowBuildingFacets
        --exclude UndertowBuildingPower
        --exclude UndertowBuildingLabor
        --out-header "${_out_appflow_hdr_run}"
        --out-datafile "${_out_appflow_data_run}")
    vixen_add_codegen_check(appflow_check ALL
        COMMAND ${_CODEGEN_RUNNER} ${_appflow_args} --check
        COMMENT "[codegen] golden check: AppFlow.g.h + AppFlow.appflow match canonical AppFlowReference schema"
        VERBATIM)
    add_custom_target(appflow_regen
        COMMAND ${_CODEGEN_RUNNER} ${_appflow_args}
        COMMENT "[codegen] regenerate AppFlow.g.h + AppFlow.appflow"
        JOB_POOL msbuild
        VERBATIM)

    # --- ViewNounId enum: one ordered noun space. Native [View] fields retain the prefix in native
    # schema order. No Undertow catalogue input.
    # AppFlow above consumes this identical model.
    set(_view_noun_args
        "${_yk_dll_run}"
        --view-noun-enum --schema "${_schema_view_run}"
        --exclude VectorProof
        # Exclude HudSections.cs native decode faces (see appflow_check above); they are not nouns.
        --exclude UndertowHud
        --exclude UndertowHudFactions
        --exclude UndertowHudEvents
        --exclude UndertowHudInspect
        --exclude UndertowBuildingFacets
        --exclude UndertowBuildingPower
        --exclude UndertowBuildingLabor
        --out-header "${_out_view_noun_hdr_run}")
    vixen_add_codegen_check(view_noun_enum_check ALL
        COMMAND ${_CODEGEN_RUNNER} ${_view_noun_args} --check
        COMMENT "[codegen] golden check: ViewNounId.g.h matches the [View] schema nouns"
        VERBATIM)
    add_custom_target(view_noun_enum_regen
        COMMAND ${_CODEGEN_RUNNER} ${_view_noun_args}
        COMMENT "[codegen] regenerate ViewNounId.g.h"
        JOB_POOL msbuild
        VERBATIM)
    # --- Kernel callables (Inc-4 reframe R4, design D12/D13): --callable-cpp transplants each
    # C# namespace to its matching C++ namespace. The kernel contract is one native namespace per
    # invocation, so AppFlow.Reference and ViewSchemas are separate generated headers; the
    # hand-authored AppFlowCallables.g.hpp umbrella keeps the historical include path stable.
    set(_appflow_callables_args
        "${_yk_dll_run}"
        --schema "${_schema_appflow_run}" --callable-cpp
        --out-header "${_out_callables_hdr_run}")
    set(_view_callables_args
        "${_yk_dll_run}"
        --schema "${_schema_view_run}" --callable-cpp
        --out-header "${_out_view_callables_hdr_run}")
    vixen_add_codegen_check(callables_appflow_check ALL
        COMMAND ${_CODEGEN_RUNNER} ${_appflow_callables_args} --check
        COMMENT "[codegen] golden check: AppFlow callable namespace header matches canonical schema"
        VERBATIM)
    vixen_add_codegen_check(callables_view_check ALL
        COMMAND ${_CODEGEN_RUNNER} ${_view_callables_args} --check
        COMMENT "[codegen] golden check: View callable namespace header matches canonical schema"
        VERBATIM)
    add_custom_target(callables_check ALL DEPENDS callables_appflow_check callables_view_check)
    add_custom_target(callables_regen
        COMMAND ${_CODEGEN_RUNNER} ${_appflow_callables_args}
        COMMAND ${_CODEGEN_RUNNER} ${_view_callables_args}
        COMMENT "[codegen] regenerate callable namespace headers"
        JOB_POOL msbuild
        VERBATIM)

    set(_visibility_args "${_yk_dll_run}" --callable-glsl
        --schema "${_schema_visibility_run}" --out-glsl "${_out_visibility_run}")
    vixen_add_codegen_check(visibility_check ALL
        COMMAND ${_CODEGEN_RUNNER} ${_visibility_args} --check
        COMMENT "[codegen] check the compiled field visibility query"
        VERBATIM)
    add_custom_target(visibility_regen
        COMMAND ${_CODEGEN_RUNNER} ${_visibility_args}
        COMMENT "[codegen] lower field visibility to GLSL"
        JOB_POOL msbuild VERBATIM)
    if(TARGET SVO)
        add_dependencies(SVO visibility_check)
    endif()

    # --- Material colour table (R619.1): one [KernelCallable] in libraries/SVO/schemas/ generates the
    # C++ face (SVORebuild's DXT colour derivation) and the GLSL face (Materials.glsl).
    set(_material_color_cpp_args
        "${_yk_dll_run}"
        --schema "${_schema_material_run}" --callable-cpp
        --out-header "${_out_material_color_hdr_run}")
    set(_material_color_glsl_args
        "${_yk_dll_run}"
        --callable-glsl --schema "${_schema_material_run}"
        --out-glsl "${_out_material_color_glsl_run}")
    vixen_add_codegen_check(material_color_cpp_check ALL
        COMMAND ${_CODEGEN_RUNNER} ${_material_color_cpp_args} --check
        COMMENT "[codegen] golden check: MaterialColor.g.hpp matches the material colour callable"
        VERBATIM)
    vixen_add_codegen_check(material_color_glsl_check ALL
        COMMAND ${_CODEGEN_RUNNER} ${_material_color_glsl_args} --check
        COMMENT "[codegen] golden check: MaterialColor.glsl matches the material colour callable"
        VERBATIM)
    if(TARGET SVO)
        add_dependencies(SVO material_color_cpp_check)
    endif()
    add_custom_target(material_color_regen
        COMMAND ${_CODEGEN_RUNNER} ${_material_color_cpp_args}
        COMMAND ${_CODEGEN_RUNNER} ${_material_color_glsl_args}
        COMMENT "[codegen] regenerate MaterialColor.g.hpp/.glsl"
        JOB_POOL msbuild
        VERBATIM)

    # --- Recipe LOD band choice (R860 RL0, R619.1): the [KernelCallable] in codegen/lod-callables/ is
    # inlined into TileBinPrepareSystem.comp by the GPU-system emitter above; this is the C++ face
    # SVO's SelectLodBand calls, so the CPU ladder and the GPU per-instance band cannot drift.
    set(_lod_band_cpp_args
        "${_yk_dll_run}"
        --schema "${_schema_lod_callables_run}" --callable-cpp
        --out-header "${_out_lod_band_hdr_run}")
    vixen_add_codegen_check(lod_band_cpp_check ALL
        COMMAND ${_CODEGEN_RUNNER} ${_lod_band_cpp_args} --check
        COMMENT "[codegen] golden check: LodBand.g.hpp matches the LOD band callable"
        VERBATIM)
    if(TARGET SVO)
        add_dependencies(SVO lod_band_cpp_check)
    endif()
    add_custom_target(lod_band_regen
        COMMAND ${_CODEGEN_RUNNER} ${_lod_band_cpp_args}
        COMMENT "[codegen] regenerate LodBand.g.hpp"
        JOB_POOL msbuild
        VERBATIM)

    set(_recipe_frame_cpp_args
        "${_yk_dll_run}"
        --schema "${_schema_recipe_callables_run}" --callable-cpp
        --out-header "${_out_recipe_frame_hdr_run}")
    vixen_add_codegen_check(recipe_frame_cpp_check ALL
        COMMAND ${_CODEGEN_RUNNER} ${_recipe_frame_cpp_args} --check
        COMMENT "[codegen] golden check: RecipeFrame.g.hpp matches the frame argument callable"
        VERBATIM)
    if(TARGET SVO)
        add_dependencies(SVO recipe_frame_cpp_check)
    endif()
    add_custom_target(recipe_frame_regen
        COMMAND ${_CODEGEN_RUNNER} ${_recipe_frame_cpp_args}
        COMMENT "[codegen] regenerate RecipeFrame.g.hpp"
        JOB_POOL msbuild
        VERBATIM)

    # The shared tile record and continuation requests are part of the shader contract.
    set(_material_rays_args "${_yk_dll_run}" --callable-glsl --schema "${_schema_transport_run}"
        --out-glsl "${_out_material_rays_run}")
    vixen_add_codegen_check(material_rays_check ALL
        COMMAND ${_CODEGEN_RUNNER} ${_material_rays_args} --check
        COMMENT "[codegen] check material ray callables" VERBATIM)
    add_custom_target(material_rays_regen
        COMMAND ${_CODEGEN_RUNNER} ${_material_rays_args} JOB_POOL msbuild VERBATIM)
    vixen_add_checked_target(tile_programs_check ALL
        DEPENDS "${_cg}/TilePrograms.cmake" "${_cg}/TilePolicy.glsl.in"
            "${VIXEN_ROOT}/shaders/Generated/RenderSystems.g.json"
            "${VIXEN_ROOT}/shaders/Generated/TilePolicy.glsl"
            "${VIXEN_ROOT}/shaders/Generated/TilePrograms.glsl"
            "${VIXEN_ROOT}/libraries/RenderGraph/include/Nodes/WorldTileDispatch.h"
        COMMAND "${CMAKE_COMMAND}" -DCHECK=ON -P "${_cg}/TilePrograms.cmake"
        COMMENT "[codegen] check world tile shaders against material channels" VERBATIM)
    add_custom_target(tile_programs_regen
        COMMAND "${CMAKE_COMMAND}" -P "${_cg}/TilePrograms.cmake" VERBATIM)
    add_dependencies(material_rays_regen engine_codegen_tool)
    if(TARGET render_systems_check)
        add_dependencies(tile_programs_check render_systems_check)
        add_dependencies(tile_programs_regen render_systems_regen)
    endif()
    foreach(_refresh frame_targets_sdi_regen frame_targets_refresh)
        if(TARGET ${_refresh})
            add_dependencies(${_refresh} material_rays_regen tile_programs_regen)
        endif()
    endforeach()

    # --- Light falloff (R619.1): the [KernelCallable]s in codegen/light-callables/ are inlined into the shade systems by the
    # emitters above, and RenderSystems.g.h carries their C++ face; this is the GLSL face that LightEvaluation.glsl includes.
    set(_light_falloff_glsl_args
        "${_yk_dll_run}"
        --callable-glsl --schema "${_schema_light_callables_run}"
        --out-glsl "${_out_light_falloff_glsl_run}")
    vixen_add_codegen_check(light_falloff_glsl_check ALL
        COMMAND ${_CODEGEN_RUNNER} ${_light_falloff_glsl_args} --check
        COMMENT "[codegen] golden check: LightFalloff.glsl matches the light falloff callables"
        VERBATIM)
    add_custom_target(light_falloff_regen
        COMMAND ${_CODEGEN_RUNNER} ${_light_falloff_glsl_args}
        COMMENT "[codegen] regenerate LightFalloff.glsl"
        JOB_POOL msbuild
        VERBATIM)

    # --- TAA resolve feedback (R619.1): the [KernelCallable]s in codegen/aa-callables/ are inlined
    # into TemporalAntiAliasingSystem.comp by the GPU-system emitter above; this is their C++ face.
    set(_temporal_resolve_cpp_args
        "${_yk_dll_run}"
        --schema "${_schema_aa_callables_run}" --callable-cpp
        --out-header "${_out_temporal_resolve_hdr_run}")
    vixen_add_codegen_check(temporal_resolve_cpp_check ALL
        COMMAND ${_CODEGEN_RUNNER} ${_temporal_resolve_cpp_args} --check
        COMMENT "[codegen] golden check: TemporalResolve.g.hpp matches the TAA resolve callables"
        VERBATIM)
    add_custom_target(temporal_resolve_regen
        COMMAND ${_CODEGEN_RUNNER} ${_temporal_resolve_cpp_args}
        COMMENT "[codegen] regenerate TemporalResolve.g.hpp"
        JOB_POOL msbuild
        VERBATIM)

    # Every check/regen target above invokes ${_yk_dll_run}, so each needs engine_codegen_tool
    # built first. Derived from this directory's own target list (undertow's identical pattern,
    # vixen/codegen/CMakeLists.txt) rather than a hand-maintained name list — a new emitter
    # target picks the dependency up for free.
    get_property(_engine_codegen_targets DIRECTORY PROPERTY BUILDSYSTEM_TARGETS)
    foreach(_t IN LISTS _engine_codegen_targets)
        if(NOT _t STREQUAL "engine_codegen_tool")
            add_dependencies(${_t} engine_codegen_tool)
        endif()
    endforeach()

    # One supported refresh for a kernel-pin bump or provider schema change: every *_regen
    # target (schema JSON -> typed refs -> composition outputs, recipe SIMD, structs, views...)
    # in dependency order, so stale outputs do not surface one failing *_check at a time.
    # Follow with `--target vixen_codegen_checks` to verify every golden gate.
    add_custom_target(vixen_codegen_regen
        COMMENT "[codegen] regenerated every pinned-kernel artifact; now run target vixen_codegen_checks")
    foreach(_t IN LISTS _engine_codegen_targets)
        if(_t MATCHES "_regen$")
            add_dependencies(vixen_codegen_regen ${_t})
        endif()
    endforeach()

else()
    message(WARNING "[codegen] KI-015: Yeroket kernel-codegen tool not found at ${_yk_tool} — "
        "OctreeConfig/LightingConfig/ShadowConfig/AccumulationConfig/PrevCameraConfig/ReservoirConfig/ProbeGridConfig/LightTreeBuffer/ReservoirRecord/EmitterSample/EmitterTotals/RecipeEmitterEntry/SparseEmitterEntry/Hud/EditorLayers/AppFlow/ViewNounId golden DRIFT GUARDS DISABLED; the committed generated artifacts "
        "are used as-is and will NOT be checked against "
        "their canonical schemas this configure. The Yeroket repo is WSL-only on this machine, so a "
        "Windows-side configure cannot reach it — run the WSL-side configure, mount \\\\wsl$, or pass "
        "-DYEROKET_ROOT=<path> to enable the guard.")
endif()
