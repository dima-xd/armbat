cmake_minimum_required(VERSION 3.22)
project(armbat LANGUAGES C CXX ASM)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# CMake's Debug flags are "-g" alone, and this project is an emulator: with -O0
# the JIT, the ELF loader and the inflate of the guest libraries run ten to
# twenty times slower, so a debug build reads as a hang instead of a build with
# symbols. Keep the symbols, keep the optimisation.
if(CMAKE_BUILD_TYPE STREQUAL "Debug")
    set(CMAKE_C_FLAGS_DEBUG "-O2 -g")
    set(CMAKE_CXX_FLAGS_DEBUG "-O2 -g")
endif()

if(NOT ANDROID)
    message(FATAL_ERROR "armbat targets Android arm64 only; configure with the NDK toolchain file.")
endif()

# --- Compiler cache ----------------------------------------------------------
# The container's own sources compile in seconds; Dynarmic is the build. A
# compiler cache is what makes a clean rebuild, a branch switch or a CI run pay
# for Dynarmic once. It is detected rather than required: a machine without one
# builds exactly as before, and a machine with one uses it without a flag.
option(ARMBAT_COMPILER_CACHE "Reuse object files through ccache or sccache" ON)
set(ARMBAT_COMPILER_CACHE_PROGRAM "" CACHE STRING
    "Compiler cache to use; empty means detect ccache, then sccache")
if(ARMBAT_COMPILER_CACHE AND NOT CMAKE_CXX_COMPILER_LAUNCHER)
    if(ARMBAT_COMPILER_CACHE_PROGRAM)
        set(_armbat_cache "${ARMBAT_COMPILER_CACHE_PROGRAM}")
    else()
        find_program(_armbat_cache NAMES ccache sccache)
    endif()
    if(_armbat_cache)
        # Both compiler launchers, and before any target exists: the launcher is
        # read when a target is created, so setting it later would silently do
        # nothing for the targets above it.
        set(CMAKE_C_COMPILER_LAUNCHER "${_armbat_cache}")
        set(CMAKE_CXX_COMPILER_LAUNCHER "${_armbat_cache}")
        message(STATUS "Compiler cache: ${_armbat_cache}")
    else()
        message(STATUS "Compiler cache: not found, building without one")
    endif()
    unset(_armbat_cache)
endif()

# --- Shared warning set ------------------------------------------------------
# Only the project's own targets: the vendored Dynarmic builds with its own flags.
add_library(armbat_warnings INTERFACE)
target_compile_options(armbat_warnings INTERFACE -Wall -Wextra -Wno-unused-parameter)

# A warning in this tree is a defect, but the flag is a gate for CI rather than
# a local obstacle: a local build keeps warnings visible and moves on.
option(ARMBAT_WERROR "Treat warnings in the project's own targets as errors" OFF)
if(ARMBAT_WERROR)
    target_compile_options(armbat_warnings INTERFACE -Werror)
endif()

# --- Dynarmic (pinned fork, A32 frontend, arm64 backend) ---------------------
# Revival: Jit::TakeNewBlocks / Jit::Precompile, used to translate at start-up
# what earlier launches needed. Applied once to the pinned submodule.
# Revival: UserConfig::revival_fast, faster translated code (dynarmic-fast), and native hash lookups and sorting on top
# of it (dynarmic-lookups), then memcpy and skinning (dynarmic-native), then the far city (dynarmic-city) and the culler (dynarmic-cull), what stands behind walls (dynarmic-hidden), and a steady order of what is see-through (dynarmic-order). The patches build on each other, so only the last one can be recognised as applied.
set(rio_patches dynarmic-warm-start dynarmic-fast dynarmic-lookups dynarmic-native dynarmic-city dynarmic-cull dynarmic-hidden dynarmic-order)
set(rio_patch_dir "${CMAKE_CURRENT_SOURCE_DIR}/third_party/patches")
set(rio_patch_left ${rio_patches})
list(REVERSE rio_patches)
foreach(patch IN LISTS rio_patches)  # newest first: everything up to the one that comes off cleanly is there
    execute_process(
        COMMAND git apply --check -R "${rio_patch_dir}/${patch}.patch"
        WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/third_party/dynarmic"
        RESULT_VARIABLE rio_applied OUTPUT_QUIET ERROR_QUIET)
    if(rio_applied EQUAL 0)
        list(FIND rio_patch_left ${patch} rio_index)
        math(EXPR rio_index "${rio_index} + 1")
        list(LENGTH rio_patch_left rio_count)
        if(rio_index LESS rio_count)
            list(SUBLIST rio_patch_left ${rio_index} -1 rio_patch_left)
        else()
            set(rio_patch_left)
        endif()
        break()
    endif()
endforeach()
foreach(patch IN LISTS rio_patch_left)
    execute_process(
        COMMAND git apply "${rio_patch_dir}/${patch}.patch"
        WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/third_party/dynarmic"
        RESULT_VARIABLE rio_applied)
    if(NOT rio_applied EQUAL 0)
        message(FATAL_ERROR "${patch}.patch does not fit third_party/dynarmic, which probably holds another version of it: "
                            "run 'git -C third_party/dynarmic checkout .' and configure again")
    endif()
endforeach()
set(DYNARMIC_FRONTENDS "A32" CACHE STRING "" FORCE)
set(DYNARMIC_TESTS OFF CACHE BOOL "" FORCE)
set(DYNARMIC_USE_BUNDLED_EXTERNALS ON CACHE BOOL "" FORCE)
set(DYNARMIC_USE_PRECOMPILED_HEADERS OFF CACHE BOOL "" FORCE)
set(DYNARMIC_WARNINGS_AS_ERRORS OFF CACHE BOOL "" FORCE)
set(Boost_INCLUDE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/third_party/boost" CACHE PATH "" FORCE)
set(Boost_NO_SYSTEM_PATHS ON CACHE BOOL "" FORCE)
add_subdirectory(third_party/dynarmic EXCLUDE_FROM_ALL)

# The selftest binary is cross-compiled for the device, so CTest cannot run it;
# the suites are driven by the CLI over adb (see README). Keep the targets, drop
# the testing machinery that would only ever report "exec format error".
add_subdirectory(runtime)
add_subdirectory(tests)
