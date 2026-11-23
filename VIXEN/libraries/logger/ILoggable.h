#pragma once

#include <string>
#include "Logger.h"

namespace Vixen::Log {

/**
 * @brief Interface for graph subsystems that support logging
 *
 * Provides standardized logger registration, access, and management
 * for non-node graph components like GraphTopology, GraphLifecycleHooks, etc.
 *
 * Usage pattern:
 * @code
 * class GraphTopology : public ILoggable {
 * public:
 *     GraphTopology() { InitializeLogger("Topology"); }
 *
 *     void AddEdge(const GraphEdge& edge) {
 *         LOG_DEBUG("Adding edge...");
 *     }
 * };
 * @endcode
 */

/**
 * @brief Logging macros for ILoggable-derived classes
 *
 * These macros automatically check if logger exists before calling.
 * Use these instead of manual GetLogger() checks for cleaner code.
 *
 * Available macros:
 * - LOG_TRACE(msg)   - Trace-level logging
 * - LOG_DEBUG(msg)   - Debug-level logging
 * - LOG_INFO(msg)    - Info-level logging
 * - LOG_WARNING(msg) - Warning-level logging
 * - LOG_ERROR(msg)   - Error-level logging
 */
#define LOG_TRACE(msg)   do { } while(0)
#define LOG_DEBUG(msg)   VIXEN_LOG_DEBUG(GetLogger(), msg)
#define LOG_INFO(msg)    VIXEN_LOG_INFO(GetLogger(), msg)
#define LOG_WARNING(msg) VIXEN_LOG_WARNING(GetLogger(), msg)
#define LOG_ERROR(msg)   VIXEN_LOG_ERROR(GetLogger(), msg)

#if VIXEN_LOG_OUTPUT
class ILoggable {
public:
    virtual ~ILoggable() = default;

    /**
     * @brief Get the subsystem's logger
     * @return Logger pointer (may be nullptr if not initialized)
     */
    Logger* GetLogger() const { return logger.get(); }

    /**
     * @brief Register this subsystem's logger as a child of a parent logger
     * @param parentLogger Parent logger (typically RenderGraph main logger)
     */
    void RegisterToParentLogger(Logger* parentLogger);

    /**
     * @brief Deregister this subsystem's logger from its parent
     * @param parentLogger Parent logger to deregister from
     */
    void DeregisterFromParentLogger(Logger* parentLogger);

    /**
     * @brief Enable/disable logging for this subsystem
     * @param enabled True to enable logging
     */
    void SetLoggerEnabled(bool enabled);

    /**
     * @brief Enable/disable terminal output for this subsystem's logger
     * @param enabled True to print logs to console in real-time
     */
    void SetLoggerTerminalOutput(bool enabled);

protected:
    /**
     * @brief Initialize the logger with a subsystem name
     * @param subsystemName Name for this subsystem's logger (e.g., "Topology", "LifecycleHooks")
     * @param enabled Initial enabled state (default: false)
     *
     * Call this in the derived class constructor
     */
    void InitializeLogger(const std::string& subsystemName, bool enabled = false);

private:
    std::shared_ptr<Logger> logger;  // Shared ownership for lifecycle management
};
#else
class ILoggable {
public:
    ~ILoggable() = default;
    Logger* GetLogger() const { return nullptr; }
    void RegisterToParentLogger(Logger*) {}
    void DeregisterFromParentLogger(Logger*) {}
    void SetLoggerEnabled(bool) {}
    void SetLoggerTerminalOutput(bool) {}

protected:
    void InitializeLogger(const std::string&, bool = false) {}
};
#endif

} // namespace Vixen::Log

// Backward compatibility: expose at global scope
using Vixen::Log::ILoggable;
