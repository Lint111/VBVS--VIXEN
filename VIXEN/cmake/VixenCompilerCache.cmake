include_guard(GLOBAL)

# USE_CCACHE=OFF must mean "no compiler cache launcher", including one a previous configure left in
# CMakeCache.txt (-DCMAKE_<LANG>_COMPILER_LAUNCHER=ccache, or the environment variable of the same
# name, both of which persist in the cache). Only ccache/sccache launchers are cleared; any other
# launcher (distcc, a PCH wrapper) is the caller's explicit choice and is left alone.
function(vixen_clear_cached_compiler_cache_launchers)
    foreach(_language C CXX)
        set(_var CMAKE_${_language}_COMPILER_LAUNCHER)
        if(NOT DEFINED CACHE{${_var}})
            continue()
        endif()
        get_property(_value CACHE ${_var} PROPERTY VALUE)
        if(_value MATCHES "(^|[;/\\\\])(ccache|sccache)(\\.exe)?(;|$)")
            message(STATUS "USE_CCACHE=OFF: clearing cached ${_var} (was '${_value}')")
            set(${_var} "" CACHE STRING "Compiler launcher (cleared: USE_CCACHE=OFF)" FORCE)
            set(${_var} "" PARENT_SCOPE)
        endif()
    endforeach()
endfunction()

# ---------------------------------------------------------------------------------------------
# Windows shared compiler cache (R873: the Windows-native side mirrors the WSL one).
#
# Every native tree (C:\vixen-native\<lane>) used to compile against its own
# <build>/_cache/compiler/ccache, so a fresh tree was always cold (measured 11-12: 53 per-tree
# caches, 32 GB, 0.4-1.7 GB each, the same objects over and over). One cache for all trees:
#   - the data dir is an explicit -DVIXEN_COMPILER_CACHE_DIR=<dir> (old layout <dir>/ccache),
#     else the caller's CCACHE_DIR / SCCACHE_DIR (build.bat sets C:\ccache), else <SystemDrive>\ccache;
#   - base_dir is the parent of the checkout root (C:/vixen-native for C:/vixen-native/<lane>/VIXEN)
#     and ccache runs in DEPEND mode. The two are one setting; neither is sound or useful alone:
#       * base_dir makes the paths on the command line relative to the build directory, which is the
#         same relative path in every tree, so two trees compute the same manifest key;
#       * a manifest hit is only as good as the include list it is checked against. In ccache 4.13
#         with MSVC the default (preprocessor) mode takes that list from the `#line` directives of
#         cl /E, where a path is written "C:\\vixen-native\\<lane>\\..." with doubled backslashes.
#         ccache stores that text as it is, so it never matches base_dir, stays the absolute path of
#         the tree that compiled first, and a second tree validated the manifest against the FIRST
#         tree's headers: a tree whose header had changed received the other tree's object
#         (base-reds 141, 2026-11-22: RecipeEntry layout change, EditorDocumentModel.cpp.obj stale).
#       * depend mode takes the list from /showIncludes ("Note: including file: C:\vixen-native\..."),
#         which ccache does make relative. The manifest then names `..\..\VIXEN\...`, and a lookup
#         hashes the CONTENT of those files in the tree that is compiling. A changed header is a miss
#         whatever its timestamp; an identical tree at another path is a hit.
#     Measured on ws with the real EditorDocumentModel.cpp command and an isolated cache
#     (fb-vixenvel1, 2026-11-22): tree A miss; tree B with the changed header miss, its own object;
#     tree C (third path, A's content) direct hit with A's object; B again hit with B's object.
#     Native.CompilerCacheCrossTreeHazard runs the same matrix with the real compiler on every build.
#   - a namespace keeps these keys apart from entries written before this setting: manifests of the
#     common-base_dir period carry the absolute include lists and must never be matched again.
#   - hash_dir is off: ccache otherwise hashes the working directory into the key, and the working
#     directory is the per-tree build directory.
#   - __FILE__ is the relative path the compiler is given. Code must not locate files through it
#     (a cached object carries the string of whichever tree compiled it; it is the same string in
#     every tree, but it is not a path a test can open).
#   - what this does not share: a command line that carries a tree path in a define
#     (-DX="C:/vixen-native/<lane>/...") keeps a per-tree key. That is sound, only cold.
# A cached VIXEN_COMPILER_CACHE_DIR equal to the legacy per-tree default (what every existing tree
# has in its CMakeCache.txt) counts as unset, so existing trees switch on their next configure.
# ---------------------------------------------------------------------------------------------

# vixen_resolve_windows_compiler_cache_dir(<kind: ccache|sccache> <out> <requested> <legacy_default>
#                                          <env_dir> <system_drive>)
function(vixen_resolve_windows_compiler_cache_dir kind out requested legacy_default env_dir system_drive)
    string(REPLACE "\\" "/" _requested "${requested}")
    string(REPLACE "\\" "/" _legacy "${legacy_default}")
    string(REPLACE "\\" "/" _env "${env_dir}")
    if(NOT _requested STREQUAL "" AND NOT _requested STREQUAL _legacy)
        set(_dir "${_requested}/${kind}")
    elseif(NOT _env STREQUAL "")
        set(_dir "${_env}")
    else()
        if(system_drive STREQUAL "")
            set(system_drive "C:")
        endif()
        string(REPLACE "\\" "/" _drive "${system_drive}")
        set(_dir "${_drive}/${kind}")
    endif()
    if(_dir MATCHES "^//wsl(\\.localhost|\\$)?/")
        message(FATAL_ERROR "VIXEN compiler cache: '${_dir}' is inside WSL; the Windows-native cache must live on a Windows drive "
                            "(set -DVIXEN_COMPILER_CACHE_DIR or CCACHE_DIR to a C:/ path).")
    endif()
    set(${out} "${_dir}" PARENT_SCOPE)
endfunction()

# vixen_compiler_cache_base_dir(<out> <vixen_root> <env_base_dir>): the common root of the trees.
function(vixen_compiler_cache_base_dir out vixen_root env_base_dir)
    string(REPLACE "\\" "/" _env "${env_base_dir}")
    if(NOT _env STREQUAL "")
        set(${out} "${_env}" PARENT_SCOPE)
        return()
    endif()
    get_filename_component(_checkout "${vixen_root}/.." ABSOLUTE)
    get_filename_component(_base "${_checkout}/.." ABSOLUTE)
    get_filename_component(_above "${_base}/.." ABSOLUTE)
    if(_above STREQUAL _base)
        set(_base "${_checkout}") # never make a drive root the base_dir
    endif()
    set(${out} "${_base}" PARENT_SCOPE)
endfunction()

# The key namespace of the depend-mode cross-tree cache. Change it when the launcher settings below
# change in a way that makes older entries unsafe to match.
set(VIXEN_COMPILER_CACHE_NAMESPACE "vixen-msvc-depend-1")

# vixen_compiler_cache_launcher_env(<out> <kind> <cache_dir> <base_dir> <max_size_env> <sloppiness>)
# -> the NAME=value list for `cmake -E env`. A size the caller already set in the environment is
# left alone (build.bat exports CCACHE_MAXSIZE); otherwise the cap is 60G. The environment wins over
# ccache.conf, and the earlier 20G kept the shared cache full (20.0 GB, 984 cleanups, 44% misses, ws
# 2026-12-21) although ccache.conf there already said 60G.
function(vixen_compiler_cache_launcher_env out kind cache_dir base_dir max_size_env sloppiness)
    if(kind STREQUAL "sccache")
        set(${out} "SCCACHE_DIR=${cache_dir}" PARENT_SCOPE)
        return()
    endif()
    # CCACHE_BASEDIR and CCACHE_DEPEND are set together or not at all (see the header comment): a
    # base_dir without depend mode hands one tree another tree's object. The negating variables
    # are removed from the launcher's environment so a caller cannot switch depend or direct mode
    # off underneath the base_dir.
    if(base_dir STREQUAL "")
        set(_env "CCACHE_DIR=${cache_dir}" "CCACHE_BASEDIR=" "CCACHE_NOHASHDIR=1")
    else()
        set(_env "--unset=CCACHE_NODEPEND" "--unset=CCACHE_NODIRECT"
                 "CCACHE_DIR=${cache_dir}" "CCACHE_BASEDIR=${base_dir}" "CCACHE_DEPEND=1" "CCACHE_DIRECT=1"
                 "CCACHE_NAMESPACE=${VIXEN_COMPILER_CACHE_NAMESPACE}" "CCACHE_NOHASHDIR=1")
    endif()
    if(max_size_env STREQUAL "")
        list(APPEND _env "CCACHE_MAXSIZE=60G")
    endif()
    if(NOT sloppiness STREQUAL "")
        list(APPEND _env "CCACHE_SLOPPINESS=${sloppiness}")
    endif()
    set(${out} "${_env}" PARENT_SCOPE)
endfunction()
