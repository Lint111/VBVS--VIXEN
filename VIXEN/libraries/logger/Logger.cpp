#include "Logger.h"
#include <iostream>
#include <cstdlib>
#include <vector>

#if VIXEN_LOG_OUTPUT
namespace Vixen::Log {

// Process-wide minimum log level (see Logger::SetGlobalMinLevel). Default LOG_DEBUG = no filtering,
// preserving the historical "every level prints" behaviour until a consumer raises it.
std::atomic<LogLevel> Logger::globalMinLevel{LogLevel::LOG_DEBUG};

// Process-wide terminal-output opt-in (see Logger::SetGlobalTerminalOutput). Off by default.
std::atomic<bool> Logger::globalTerminalOutput{false};

// VIXEN_NODE_LOG=<comma-list-of-names|all>: opt a logger into enabled by NAME at construction.
// Lives HERE (the one ctor every Logger — NodeInstance's, GPUPerformanceLogger's,
// ILoggable::InitializeLogger's, any independently-constructed one — routes through) rather than
// duplicated per call site (batch-3 review: the original hook lived only in NodeInstance.cpp's
// file-local NodeLogEnabledForName and missed every other construction path). Read once, at first
// use; unset/empty leaves every logger exactly as its caller's `enabled` argument already said.
bool Logger::IsNodeLogEnvEnabled(const std::string& name) {
    static const std::vector<std::string> enabledNames = [] {
        std::vector<std::string> names;
        const char* env = std::getenv("VIXEN_NODE_LOG");
        if (!env) return names;
        std::string value(env);
        size_t start = 0;
        while (start <= value.size()) {
            size_t comma = value.find(',', start);
            std::string tok = value.substr(start, comma == std::string::npos ? std::string::npos : comma - start);
            if (!tok.empty()) names.push_back(tok);
            if (comma == std::string::npos) break;
            start = comma + 1;
        }
        return names;
    }();

    if (enabledNames.empty()) return false;
    for (const auto& n : enabledNames) {
        if (n == "all" || n == name) return true;
    }
    return false;
}

Logger::Logger(const std::string& name, bool enabled)
    : name(name), enabled(enabled || IsNodeLogEnvEnabled(name))
    , envForcedEnabled(!enabled && IsNodeLogEnvEnabled(name))
{
}

Logger::~Logger()
{
}

void Logger::AddChild(std::shared_ptr<Logger> child)
{
    if (!child) {
        return;
    }
    children.push_back(child);
}

void Logger::RemoveChild(Logger *child)
{
    if(!child) {
        return;
    }
    // Remove by comparing raw pointers
    auto it = std::find_if(children.begin(), children.end(),
        [child](const std::shared_ptr<Logger>& ptr) {
            return ptr.get() == child;
        });
    if (it != children.end()) {
        children.erase(it);
    }
}

void Logger::ApplyLevelFromEnvironment(LogLevel fallback)
{
    LogLevel level = fallback;
    if (const char* env = std::getenv("VIXEN_LOG_LEVEL")) {
        const std::string value(env);
        if (value == "DEBUG") level = LogLevel::LOG_DEBUG;
        else if (value == "INFO") level = LogLevel::LOG_INFO;
        else if (value == "WARNING" || value == "WARN") level = LogLevel::LOG_WARNING;
        else if (value == "ERROR") level = LogLevel::LOG_ERROR;
        else if (value == "CRITICAL") level = LogLevel::LOG_CRITICAL;
    }
    SetGlobalMinLevel(level);
}

void Logger::Log(LogLevel level, const std::string& message)
{
    // Error/Critical bypass the per-instance enabled/terminalOutput gates so an engine-detected
    // misconfiguration can't vanish silently just because this instance wasn't wired up for
    // output (audit V-M26). SetGlobalTerminalOutput is the same bypass for every level, opt-in.
    // SetGlobalMinLevel is still the sanctioned way to silence everything deliberately.
    const bool isErrorOrAbove = level >= LogLevel::LOG_ERROR;
    const bool bypassEnabledGate = isErrorOrAbove || globalTerminalOutput;

    if (!enabled && !bypassEnabledGate) {
        return;
    }
    if (level < globalMinLevel) {  // process-wide verbosity threshold
        return;
    }

    std::ostringstream oss;
    oss << "[" << GetTimestamp() << "] "
        << "[" << name << "] "
        << "[" << LogLevelToString(level) << "] "
        << message;

    std::string logEntry = oss.str();
    logEntries.push_back(logEntry);

    // Print to terminal if this instance opted in, the process-wide opt-in is set, this message is
    // Error/Critical (see above), or VIXEN_NODE_LOG is what enabled this instance — a logger the
    // knob resurrects is dead-by-default (SetEnabled(true)/SetTerminalOutput(true) never called),
    // so satisfying only `enabled` would still print nothing; the knob's whole purpose is visibility.
    if (terminalOutput || globalTerminalOutput || isErrorOrAbove || envForcedEnabled) {
        std::cout << logEntry << std::endl;
    }
}

void Logger::Debug(const std::string& message)
{
    Log(LogLevel::LOG_DEBUG, message);
}

void Logger::Info(const std::string& message)
{
    Log(LogLevel::LOG_INFO, message);
}

void Logger::Warning(const std::string& message)
{
    Log(LogLevel::LOG_WARNING, message);
}

void Logger::Error(const std::string& message)
{
    Log(LogLevel::LOG_ERROR, message);
}

void Logger::Critical(const std::string& message)
{
    Log(LogLevel::LOG_CRITICAL, message);
}

std::string Logger::ExtractLogs(int indentLevel) const
{
    std::ostringstream result;
    std::string indent = GetIndent(indentLevel);

    // Add separator for this logger
    result << indent << "=== Logger: " << name << " ===" << "\n";

    // Add all log entries for this logger
    for (const auto& entry : logEntries) {
        result << indent << entry << "\n";
    }

    // Recursively add children logs (shared_ptr guarantees validity)
    for (const auto& child : children) {
        if (child) {
            result << "\n";
            result << child->ExtractLogs(indentLevel + 1);
        }
    }

    return result.str();
}

void Logger::Clear()
{
    logEntries.clear();
}

void Logger::ClearAll()
{
    Clear();
    for (auto& child : children) {
        if (child) {
            child->ClearAll();
        }
    }
}

void Logger::ClearChildren()
{
    children.clear();
}

std::string Logger::GetTimestamp() const
{
    auto now = std::chrono::system_clock::now();
    auto time = std::chrono::system_clock::to_time_t(now);
    auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        now.time_since_epoch()
    ) % 1000;

    std::ostringstream oss;
    std::tm tm_buf;
#ifdef _WIN32
    localtime_s(&tm_buf, &time);
#else
    localtime_r(&time, &tm_buf);
#endif
    oss << std::put_time(&tm_buf, "%H:%M:%S")
        << '.' << std::setfill('0') << std::setw(3) << ms.count();

    return oss.str();
}

std::string Logger::LogLevelToString(LogLevel level) const
{
    switch (level) {
        case LogLevel::LOG_DEBUG:    return "DEBUG";
        case LogLevel::LOG_INFO:     return "INFO";
        case LogLevel::LOG_WARNING:  return "WARNING";
        case LogLevel::LOG_ERROR:    return "ERROR";
        case LogLevel::LOG_CRITICAL: return "CRITICAL";
        default:                     return "UNKNOWN";
    }
}

std::string Logger::GetIndent(int level) const
{
    return std::string(level * 2, ' ');
}

} // namespace Vixen::Log
#endif
