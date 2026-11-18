#pragma once

#include <string>
#include <vector>
#include <memory>
#include <fstream>
#include <chrono>
#include <sstream>
#include <iomanip>
#include <atomic>
#include "LoggerMacros.h"

namespace Vixen::Log {

enum class LogLevel {
    LOG_DEBUG,
    LOG_INFO,
    LOG_WARNING,
    LOG_ERROR,
    LOG_CRITICAL
};

#if VIXEN_LOG_OUTPUT
class Logger {
public:
    explicit Logger(const std::string& name, bool enabled = false);
    virtual ~Logger();

    // Enable/disable logging
    void SetEnabled(bool enabled) { this->enabled = enabled; }
    bool IsEnabled() const { return enabled; }

    // Enable/disable terminal output (prints to console in addition to storing)
    void SetTerminalOutput(bool enable) { terminalOutput = enable; }
    bool HasTerminalOutput() const { return terminalOutput; }

    // Hierarchical logging (shared ownership model)
    void AddChild(std::shared_ptr<Logger> child);
    void RemoveChild(Logger* child);  // Remove by raw pointer (for backward compat)
    const std::vector<std::shared_ptr<Logger>>& GetChildren() const { return children; }

    // Logging methods
    void Log(LogLevel level, const std::string& message);
    void Debug(const std::string& message);
    void Info(const std::string& message);
    void Warning(const std::string& message);
    void Error(const std::string& message);
    void Critical(const std::string& message);

    // Process-wide minimum log level. Messages below this are dropped for ALL loggers (every
    // instance), so a consumer can silence chatty low-severity output without touching call sites.
    // Default LOG_DEBUG = no filtering (every level prints, the historical behaviour). Raise it (e.g.
    // to LOG_INFO) to drop per-frame DEBUG diagnostics.
    static void SetGlobalMinLevel(LogLevel level) { globalMinLevel = level; }
    static LogLevel GetGlobalMinLevel() { return globalMinLevel; }

    // Set the process-wide minimum level from VIXEN_LOG_LEVEL (DEBUG | INFO | WARNING | WARN | ERROR |
    // CRITICAL), or to `fallback` when the variable is unset or unrecognised. Test and capture
    // executables call this with LOG_INFO (R851.7) so they do not pay for per-frame DEBUG logging.
    static void ApplyLevelFromEnvironment(LogLevel fallback);

    // Process-wide opt-in: when true, every instance prints to the terminal regardless of its
    // own SetTerminalOutput/SetEnabled state (still subject to SetGlobalMinLevel). Off by default.
    static void SetGlobalTerminalOutput(bool enable) { globalTerminalOutput = enable; }
    static bool GetGlobalTerminalOutput() { return globalTerminalOutput; }

    // VIXEN_NODE_LOG=<comma-list-of-names|all>: true if `name` is opted into logging by the env
    // knob. Exposed so every construction path (this ctor included) shares ONE parser instead of
    // each caller re-implementing the same comma-split (batch-3 review finding).
    static bool IsNodeLogEnvEnabled(const std::string& name);

    // Extract logs recursively
    std::string ExtractLogs(int indentLevel = 0) const;

    // Clear logs
    void Clear();
    void ClearAll(); // Clear this logger and all children
    void ClearChildren(); // Clear child logger pointers without deleting entries

    // Getters
    const std::string& GetName() const { return name; }

protected:
    static std::atomic<LogLevel> globalMinLevel;  // process-wide threshold; see SetGlobalMinLevel
    static std::atomic<bool> globalTerminalOutput;  // process-wide opt-in; see SetGlobalTerminalOutput
    std::string name;
    bool enabled;
    bool terminalOutput = false;
    // True when `enabled` came from VIXEN_NODE_LOG rather than the caller's own `enabled` arg.
    // The knob exists to make an otherwise-silent (SetEnabled never called) logger visible, so
    // Log() also treats it as satisfying the terminal-output gate — see Log().
    bool envForcedEnabled = false;
    std::vector<std::shared_ptr<Logger>> children; // Shared ownership of child loggers
    std::vector<std::string> logEntries;

    std::string GetTimestamp() const;
    std::string LogLevelToString(LogLevel level) const;
    std::string GetIndent(int level) const;
};
#else
// Keep the source-level type available to non-logging APIs, but give it no data, out-of-line
// functions, or sink dependencies. All logging calls are erased by LoggerMacros.h before their
// arguments are parsed, so this type is never instantiated in an output-off build.
class Logger {
public:
    explicit Logger(const std::string&, bool = false) {}
    ~Logger() = default;

    void SetEnabled(bool) {}
    bool IsEnabled() const { return false; }
    void SetTerminalOutput(bool) {}
    bool HasTerminalOutput() const { return false; }
    void AddChild(std::shared_ptr<Logger>) {}
    void RemoveChild(Logger*) {}
    const std::vector<std::shared_ptr<Logger>>& GetChildren() const {
        static const std::vector<std::shared_ptr<Logger>> empty;
        return empty;
    }
    void Log(LogLevel, const std::string&) {}
    void Debug(const std::string&) {}
    void Info(const std::string&) {}
    void Warning(const std::string&) {}
    void Error(const std::string&) {}
    void Critical(const std::string&) {}

    static void SetGlobalMinLevel(LogLevel) {}
    static LogLevel GetGlobalMinLevel() { return LogLevel::LOG_DEBUG; }
    static void ApplyLevelFromEnvironment(LogLevel) {}
    static void SetGlobalTerminalOutput(bool) {}
    static bool GetGlobalTerminalOutput() { return false; }
    static bool IsNodeLogEnvEnabled(const std::string&) { return false; }
    std::string ExtractLogs(int = 0) const { return {}; }
    void Clear() {}
    void ClearAll() {}
    void ClearChildren() {}
    const std::string& GetName() const {
        static const std::string empty;
        return empty;
    }
};
#endif

namespace Detail {
inline Logger* LoggerSource(Logger* source) { return source; }

template <typename T>
Logger* LoggerSource(T* source) { return source; }

template <typename T>
Logger* LoggerSource(const std::shared_ptr<T>& source) { return source.get(); }

template <typename T, typename Deleter>
Logger* LoggerSource(const std::unique_ptr<T, Deleter>& source) { return source.get(); }
}

} // namespace Vixen::Log

// Backward compatibility: expose commonly-used types at global scope
using Vixen::Log::Logger;
using Vixen::Log::LogLevel;
