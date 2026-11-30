#pragma once

#include <type_traits>

// The logging call seam is deliberately preprocessor-based.  A disabled build must not even
// parse the message expression: formatting, string literals, and side effects in a log argument
// must all disappear from the translation unit.
#ifndef VIXEN_LOG_OUTPUT
#define VIXEN_LOG_OUTPUT 1
#endif

#ifndef VIXEN_LOG_MIN_LEVEL
#define VIXEN_LOG_MIN_LEVEL 0
#endif

#define VIXEN_LOG_LEVEL_DEBUG 0
#define VIXEN_LOG_LEVEL_INFO 1
#define VIXEN_LOG_LEVEL_WARNING 2
#define VIXEN_LOG_LEVEL_ERROR 3
#define VIXEN_LOG_LEVEL_CRITICAL 4

#if VIXEN_LOG_OUTPUT
#define VIXEN_LOGGER_CREATE(handle, name, enabled) \
    do { (handle) = std::make_shared<Logger>((name), (enabled)); } while (0)
#define VIXEN_LOGGER_RAW(handle) ((handle).get())
#define VIXEN_LOGGER_DESTROY(handle) do { (handle).reset(); } while (0)
#define VIXEN_LOGGER_SET_TERMINAL(handle, enabled) do { (handle)->SetTerminalOutput(enabled); } while (0)
#define VIXEN_LOGGER_APPLY_ENV_LEVEL(fallback) \
    do { ::Vixen::Log::Logger::ApplyLevelFromEnvironment((fallback)); } while (0)
#else
#define VIXEN_LOGGER_CREATE(handle, name, enabled) do { } while (0)
#define VIXEN_LOGGER_RAW(handle) (nullptr)
#define VIXEN_LOGGER_DESTROY(handle) do { } while (0)
#define VIXEN_LOGGER_SET_TERMINAL(handle, enabled) do { } while (0)
#define VIXEN_LOGGER_APPLY_ENV_LEVEL(fallback) do { } while (0)
#endif

#if VIXEN_LOG_OUTPUT
#define VIXEN_LOGGER_SOURCE(source) ::Vixen::Log::Detail::LoggerSource((source))
#endif

#if VIXEN_LOG_OUTPUT && VIXEN_LOG_MIN_LEVEL <= VIXEN_LOG_LEVEL_DEBUG
#define VIXEN_LOG_DEBUG(logger, message) \
    do { if (auto* _vixen_log = VIXEN_LOGGER_SOURCE(logger); _vixen_log && _vixen_log->IsEnabled() && \
             ::Vixen::Log::Logger::GetGlobalMinLevel() <= ::Vixen::Log::LogLevel::LOG_DEBUG) \
             _vixen_log->Debug(message); } while (0)
#else
#define VIXEN_LOG_DEBUG(logger, message) do { } while (0)
#endif

#if VIXEN_LOG_OUTPUT && VIXEN_LOG_MIN_LEVEL <= VIXEN_LOG_LEVEL_INFO
#define VIXEN_LOG_INFO(logger, message) \
    do { if (auto* _vixen_log = VIXEN_LOGGER_SOURCE(logger); _vixen_log && _vixen_log->IsEnabled() && \
             ::Vixen::Log::Logger::GetGlobalMinLevel() <= ::Vixen::Log::LogLevel::LOG_INFO) \
             _vixen_log->Info(message); } while (0)
#else
#define VIXEN_LOG_INFO(logger, message) do { } while (0)
#endif

#if VIXEN_LOG_OUTPUT && VIXEN_LOG_MIN_LEVEL <= VIXEN_LOG_LEVEL_WARNING
#define VIXEN_LOG_WARNING(logger, message) \
    do { if (auto* _vixen_log = VIXEN_LOGGER_SOURCE(logger); _vixen_log && _vixen_log->IsEnabled() && \
             ::Vixen::Log::Logger::GetGlobalMinLevel() <= ::Vixen::Log::LogLevel::LOG_WARNING) \
             _vixen_log->Warning(message); } while (0)
#else
#define VIXEN_LOG_WARNING(logger, message) do { } while (0)
#endif

#if VIXEN_LOG_OUTPUT && VIXEN_LOG_MIN_LEVEL <= VIXEN_LOG_LEVEL_ERROR
#define VIXEN_LOG_ERROR(logger, message) \
    do { if (auto* _vixen_log = VIXEN_LOGGER_SOURCE(logger); _vixen_log && \
             ::Vixen::Log::Logger::GetGlobalMinLevel() <= ::Vixen::Log::LogLevel::LOG_ERROR) \
             _vixen_log->Error(message); } while (0)
#else
#define VIXEN_LOG_ERROR(logger, message) do { } while (0)
#endif

#if VIXEN_LOG_OUTPUT && VIXEN_LOG_MIN_LEVEL <= VIXEN_LOG_LEVEL_CRITICAL
#define VIXEN_LOG_CRITICAL(logger, message) \
    do { if (auto* _vixen_log = VIXEN_LOGGER_SOURCE(logger); _vixen_log && \
             ::Vixen::Log::Logger::GetGlobalMinLevel() <= ::Vixen::Log::LogLevel::LOG_CRITICAL) \
             _vixen_log->Critical(message); } while (0)
#else
#define VIXEN_LOG_CRITICAL(logger, message) do { } while (0)
#endif
