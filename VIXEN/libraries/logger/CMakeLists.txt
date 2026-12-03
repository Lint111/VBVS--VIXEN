cmake_minimum_required(VERSION 3.20...4.2)

project(Logger VERSION 1.0.0 LANGUAGES CXX)

# ============================================================================
# Logger Static Library
# ============================================================================

# Collect all source and header files in logger directory
file(GLOB LOGGER_SOURCES
    ${CMAKE_CURRENT_SOURCE_DIR}/*.cpp
)

file(GLOB LOGGER_HEADERS
    ${CMAKE_CURRENT_SOURCE_DIR}/*.h
)

# Create static library
add_library(Logger STATIC
    ${LOGGER_SOURCES}
    ${LOGGER_HEADERS}
)

# Public include directory - consumers can #include "Logger.h" directly
target_include_directories(Logger
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}>
        $<INSTALL_INTERFACE:include>
)

# C++23 standard
target_compile_features(Logger PUBLIC cxx_std_23)

# R889.1: VIXEN_LOG_OUTPUT is part of the ABI, not a private build flag. It selects which ILoggable/
# Logger definitions the headers declare (ILoggable is empty when output is compiled out), so every
# class holding one (VulkanInstance, hence VulkanApplicationBase/VulkanGraphApplication) changes
# size with it. The root CMakeLists' add_compile_definitions reaches only targets under VIXEN's own
# directory; publish the same values as Logger usage requirements so an external consumer (KFR, the
# undertow composition, an installed package) compiles the libraries' layout instead of
# LoggerMacros.h's fallback of 1.
if(DEFINED VIXEN_LOG_OUTPUT)
    if(VIXEN_LOG_OUTPUT)
        set(_vixen_logger_output 1)
    else()
        set(_vixen_logger_output 0)
    endif()
    target_compile_definitions(Logger PUBLIC
        VIXEN_LOG_OUTPUT=${_vixen_logger_output}
        VIXEN_LOG_MIN_LEVEL=${VIXEN_LOG_MIN_LEVEL})
endif()

# Visual Studio solution folder organization
set_target_properties(Logger PROPERTIES FOLDER "Libraries")

# ============================================================================
# Precompiled Headers (Optional)
# ============================================================================

if(USE_PRECOMPILED_HEADERS)
    target_precompile_headers(Logger PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/LoggerHeaders.h"
    )
    message(STATUS "Logger: Precompiled headers enabled")
endif()

# ============================================================================
# IDE Support - Group files
# ============================================================================

source_group("Header Files" FILES ${LOGGER_HEADERS})
source_group("Source Files" FILES ${LOGGER_SOURCES})

# Install/export is handled centrally for all VIXEN libraries — see cmake/VixenInstall.cmake (AR#2).

# ============================================================================
# Tests
# ============================================================================

if(BUILD_TESTS)
    add_subdirectory(tests)
endif()
