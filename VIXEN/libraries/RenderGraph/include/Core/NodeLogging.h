#pragma once

#include "Logger.h"

/**
 * @file NodeLogging.h
 * @brief Unconditional logging macros for render graph nodes
 *
 * Loggers are always available but disabled by default (enabled=false).
 * Enable logging per-node in VulkanGraphApplication for debugging.
 * Use SetTerminalOutput(true) to also print logs to console in real-time.
 *
 * Each macro delegates to the logger library's single compile-time seam. When
 * VIXEN_LOG_OUTPUT is OFF, `msg` is not parsed or evaluated.
 */

/**
 * @brief Log debug message (verbose)
 * Usage: NODE_LOG_DEBUG("Enumerating devices...");
 */
#define NODE_LOG_DEBUG(msg) VIXEN_LOG_DEBUG(nodeLogger, msg)

/**
 * @brief Log info message (important events)
 * Usage: NODE_LOG_INFO("Device created successfully");
 */
#define NODE_LOG_INFO(msg) VIXEN_LOG_INFO(nodeLogger, msg)

/**
 * @brief Log warning message (recoverable issues)
 * Usage: NODE_LOG_WARNING("GPU index out of range, using default");
 */
#define NODE_LOG_WARNING(msg) VIXEN_LOG_WARNING(nodeLogger, msg)

/**
 * @brief Log error message (failures)
 * Usage: NODE_LOG_ERROR("Failed to create device");
 * Not gated on IsEnabled(): Logger::Log() itself makes Error terminal-visible regardless of the
 * per-instance enabled flag (audit V-M26) — gating here would defeat that bypass before it runs.
 */
#define NODE_LOG_ERROR(msg) VIXEN_LOG_ERROR(nodeLogger, msg)

/**
 * @brief Log critical message (fatal errors)
 * Usage: NODE_LOG_CRITICAL("No Vulkan-capable GPUs found");
 * Not gated on IsEnabled(): see NODE_LOG_ERROR above.
 */
#define NODE_LOG_CRITICAL(msg) VIXEN_LOG_CRITICAL(nodeLogger, msg)

// Object-aware variants for static contexts; usage: NODE_LOG_INFO_OBJ(objPtr, "message")
// Keep the historical null-object guard while retaining complete argument erasure when OFF.
#if VIXEN_LOG_OUTPUT
#define NODE_LOG_DEBUG_OBJ(obj, msg) \
    do { auto* _vixen_log_obj = (obj); if (_vixen_log_obj) VIXEN_LOG_DEBUG(_vixen_log_obj->GetLogger(), msg); } while (0)
#define NODE_LOG_INFO_OBJ(obj, msg) \
    do { auto* _vixen_log_obj = (obj); if (_vixen_log_obj) VIXEN_LOG_INFO(_vixen_log_obj->GetLogger(), msg); } while (0)
#define NODE_LOG_WARNING_OBJ(obj, msg) \
    do { auto* _vixen_log_obj = (obj); if (_vixen_log_obj) VIXEN_LOG_WARNING(_vixen_log_obj->GetLogger(), msg); } while (0)
// Not gated on IsEnabled(): see NODE_LOG_ERROR above.
#define NODE_LOG_ERROR_OBJ(obj, msg) \
    do { auto* _vixen_log_obj = (obj); if (_vixen_log_obj) VIXEN_LOG_ERROR(_vixen_log_obj->GetLogger(), msg); } while (0)
#define NODE_LOG_CRITICAL_OBJ(obj, msg) \
    do { auto* _vixen_log_obj = (obj); if (_vixen_log_obj) VIXEN_LOG_CRITICAL(_vixen_log_obj->GetLogger(), msg); } while (0)
#else
#define NODE_LOG_DEBUG_OBJ(obj, msg) do { } while (0)
#define NODE_LOG_INFO_OBJ(obj, msg) do { } while (0)
#define NODE_LOG_WARNING_OBJ(obj, msg) do { } while (0)
#define NODE_LOG_ERROR_OBJ(obj, msg) do { } while (0)
#define NODE_LOG_CRITICAL_OBJ(obj, msg) do { } while (0)
#endif

/**
 * @brief Helper macro to format strings for logging
 * Usage: NODE_LOG_INFO(NODE_FORMAT("Selected GPU: {}", gpuName));
 */
#define NODE_FORMAT(fmt, ...) \
    (std::ostringstream() << fmt).str()

// Example usage in node code:
//
// void DeviceNode::Setup() {
//     NODE_LOG_INFO("Setup: Preparing device creation");
//
//     NODE_LOG_DEBUG("Reading gpu_index parameter");
//     uint32_t index = GetParameterValue<uint32_t>("gpu_index", 0);
//
//     if (index >= availableGPUs.size()) {
//         NODE_LOG_WARNING("GPU index out of range, using default");
//     }
//
//     NODE_LOG_INFO("Setup complete");
// }
