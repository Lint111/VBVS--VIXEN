#pragma once

#include <cctype>
#include <cstdlib>

// R889 diagnostic controls are compile-time absent from Release.  Keep the
// benchmark/debug build path source-compatible while ensuring a Release TU
// has neither a getenv call nor the control's string literal.
#ifndef UNDERSET_NATIVE_BENCHMARK
#define UNDERSET_NATIVE_BENCHMARK 0
#endif

#if UNDERSET_NATIVE_BENCHMARK
#define VIXEN_DIAGNOSTIC_ENV(name) std::getenv(name)
#define VIXEN_DIAGNOSTIC_ENABLED(name) ::Vixen::Core::Env::Enabled(name)
#else
#define VIXEN_DIAGNOSTIC_ENV(name) nullptr
#define VIXEN_DIAGNOSTIC_ENABLED(name) false
#endif

namespace Vixen::Core::Env {

inline bool Present(const char* name) {
    return std::getenv(name) != nullptr;
}

// Environment flags have historically treated any non-whitespace value as enabled.  Keep the
// explicit 0/1 parser separate so callers can distinguish an unset flag from an explicit value.
inline bool Enabled(const char* name) {
    const char* value = std::getenv(name);
    if (value == nullptr) return false;
    for (; *value != '\0'; ++value) {
        if (!std::isspace(static_cast<unsigned char>(*value))) return true;
    }
    return false;
}

inline bool IsSet(const char* name, bool& value) {
    const char* raw = std::getenv(name);
    if (raw == nullptr) return false;
    while (*raw != '\0' && std::isspace(static_cast<unsigned char>(*raw))) ++raw;
    if (*raw == '0') {
        value = false;
        return true;
    }
    if (*raw == '1') {
        value = true;
        return true;
    }
    return false;
}

inline bool EnabledOrDefault(const char* name, bool defaultValue) {
    const char* raw = std::getenv(name);
    if (raw == nullptr) return defaultValue;

    bool explicitValue = false;
    if (IsSet(name, explicitValue)) return explicitValue;
    return Enabled(name);
}

}  // namespace Vixen::Core::Env
