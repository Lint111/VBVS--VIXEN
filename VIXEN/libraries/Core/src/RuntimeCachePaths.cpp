#include "RuntimeCachePaths.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cctype>
#include <cerrno>
#include <csignal>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <limits>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#ifdef _WIN32
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

#ifdef _WIN32
#include <process.h>
#else
#include <sys/types.h>
#include <unistd.h>
#endif

namespace Vixen {

namespace {

constexpr auto kStaleTemporaryDirectoryAge = std::chrono::hours(24);

bool IsProcessAliveImpl(std::uint64_t processId) noexcept {
    if (processId == 0) return false;

#ifdef _WIN32
    if (processId > std::numeric_limits<DWORD>::max()) return false;
    HANDLE process = ::OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE,
                                   static_cast<DWORD>(processId));
    if (!process) {
        return ::GetLastError() == ERROR_ACCESS_DENIED;
    }

    DWORD exitCode = 0;
    const bool queried = ::GetExitCodeProcess(process, &exitCode) != FALSE;
    ::CloseHandle(process);
    return queried && exitCode == STILL_ACTIVE;
#else
    if (processId > static_cast<std::uint64_t>(std::numeric_limits<pid_t>::max())) {
        return false;
    }
    if (::kill(static_cast<pid_t>(processId), 0) == 0) return true;
    return errno == EPERM;
#endif
}

bool ParseTemporaryDirectoryName(
    const std::filesystem::path& path,
    std::uint64_t& processId
) {
    const std::string name = path.filename().string();
    constexpr std::string_view prefix = "vixen_";
    if (name.size() <= prefix.size() || name.compare(0, prefix.size(), prefix) != 0) {
        return false;
    }

    const std::size_t separator = name.rfind('_');
    if (separator <= prefix.size() || separator + 1 >= name.size()) return false;

    const std::string_view processIdText(name.data() + separator + 1,
                                         name.size() - separator - 1);
    for (const char digit : processIdText) {
        if (!std::isdigit(static_cast<unsigned char>(digit))) return false;
    }

    try {
        processId = std::stoull(std::string(processIdText));
    } catch (...) {
        return false;
    }
    return processId != 0;
}

void SweepStaleTemporaryDirectories() noexcept {
    std::error_code ec;
    const auto temporaryRoot = std::filesystem::temp_directory_path(ec);
    if (ec) return;

    const auto now = std::filesystem::file_time_type::clock::now();
    std::filesystem::directory_iterator entries(temporaryRoot, ec);
    const std::filesystem::directory_iterator end;
    for (; !ec && entries != end; entries.increment(ec)) {
        const auto& entry = *entries;
        std::error_code entryError;
        if (entry.is_symlink(entryError) || entryError || !entry.is_directory(entryError) || entryError) {
            continue;
        }

        const auto modifiedAt = entry.last_write_time(entryError);
        if (entryError || now - modifiedAt < kStaleTemporaryDirectoryAge) continue;

        std::uint64_t processId = 0;
        if (!ParseTemporaryDirectoryName(entry.path(), processId) || IsProcessAliveImpl(processId)) {
            continue;
        }

        std::filesystem::remove_all(entry.path(), entryError);
    }
}

const char* ExplicitTemporaryRoot(std::string_view applicationName) noexcept {
    const char* environmentName = nullptr;
    if (applicationName == "main") {
        environmentName = "VIXEN_HUD_CAPTURE_DIR";
    } else if (applicationName == "editor") {
        environmentName = "VIXEN_EDITOR_CAPTURE_DIR";
    }
    if (!environmentName) return nullptr;

    const char* root = std::getenv(environmentName);
    return root && *root ? root : nullptr;
}

class TemporaryDirectoryLifetime {
public:
    TemporaryDirectoryLifetime() noexcept {
        SweepStaleTemporaryDirectories();
    }

    ~TemporaryDirectoryLifetime() noexcept {
        for (const auto& directory : ownedDirectories_) {
            std::error_code ec;
            std::filesystem::remove_all(directory, ec);
        }
    }

    std::filesystem::path Acquire(std::string_view applicationName) {
        if (const char* explicitRoot = ExplicitTemporaryRoot(applicationName)) {
            return std::filesystem::path(explicitRoot);
        }

        const auto directory = std::filesystem::temp_directory_path() /
            ("vixen_" + std::string(applicationName) + "_" + std::to_string(CurrentProcessId()));
        std::error_code createError;
        std::filesystem::create_directories(directory, createError);
        if (std::find(ownedDirectories_.begin(), ownedDirectories_.end(), directory) ==
            ownedDirectories_.end()) {
            ownedDirectories_.push_back(directory);
        }
        return directory;
    }

private:
    std::vector<std::filesystem::path> ownedDirectories_;
};

TemporaryDirectoryLifetime& ProcessTemporaryDirectoryLifetime() {
    static TemporaryDirectoryLifetime lifetime;
    return lifetime;
}

std::filesystem::path ExecutableDirectory() {
    std::error_code ec;
#ifdef _WIN32
    std::vector<wchar_t> buffer(32768);
    const DWORD length = ::GetModuleFileNameW(nullptr, buffer.data(),
                                               static_cast<DWORD>(buffer.size()));
    if (length == 0 || length >= buffer.size()) return {};
    return std::filesystem::path(std::wstring(buffer.data(), length)).parent_path();
#else
    const auto executable = std::filesystem::read_symlink("/proc/self/exe", ec);
    return ec ? std::filesystem::path{} : executable.parent_path();
#endif
}

std::filesystem::path ResolveRuntimeCachePath(const std::filesystem::path& configuredPath) {
    if (configuredPath.is_absolute()) return configuredPath;

    if (const auto executableDirectory = ExecutableDirectory(); !executableDirectory.empty()) {
        return executableDirectory / configuredPath;
    }

    std::error_code ec;
    return std::filesystem::absolute(configuredPath, ec);
}

} // namespace

std::filesystem::path RuntimeCacheDirectory() {
    if (const char* overridePath = std::getenv("VIXEN_CACHE_DIR");
        overridePath && *overridePath) {
        return std::filesystem::path(overridePath);
    }
#ifdef VIXEN_RUNTIME_CACHE_DIR
    return ResolveRuntimeCachePath(std::filesystem::path(VIXEN_RUNTIME_CACHE_DIR));
#else
    return UserCacheDirectory();
#endif
}

std::filesystem::path SharedDeviceCacheDirectory() {
    const auto environmentPath = [](const char* name) -> std::filesystem::path {
        const char* value = std::getenv(name);
        return value && *value ? std::filesystem::path(value) : std::filesystem::path();
    };

    if (auto explicitRoot = environmentPath("VIXEN_SHARED_CACHE_DIR"); !explicitRoot.empty()) {
        return explicitRoot;
    }
    if (auto overriddenRuntime = environmentPath("VIXEN_CACHE_DIR"); !overriddenRuntime.empty()) {
        return overriddenRuntime / "shared";
    }
#ifdef _WIN32
    if (auto localAppData = environmentPath("LOCALAPPDATA"); !localAppData.empty()) {
        return localAppData / "VIXEN" / "cache";
    }
#else
    if (auto xdgCache = environmentPath("XDG_CACHE_HOME"); !xdgCache.empty()) {
        return xdgCache / "vixen";
    }
    if (auto home = environmentPath("HOME"); !home.empty()) {
        return home / ".cache" / "vixen";
    }
#endif
    return RuntimeCacheDirectory() / "shared";
}

std::filesystem::path UserCacheDirectory() {
    // Absolute and independent of the working directory: two processes started from different
    // directories (or the same build directory) must agree on where shared state lives.
    std::error_code ec;
#ifdef _WIN32
    if (const char* local = std::getenv("LOCALAPPDATA"); local && *local) {
        return std::filesystem::path(local) / "vixen";
    }
#else
    if (const char* xdg = std::getenv("XDG_CACHE_HOME"); xdg && *xdg) {
        return std::filesystem::path(xdg) / "vixen";
    }
    if (const char* home = std::getenv("HOME"); home && *home) {
        return std::filesystem::path(home) / ".cache" / "vixen";
    }
#endif
    return std::filesystem::absolute(std::filesystem::temp_directory_path(ec) / "vixen-cache", ec);
}

std::filesystem::path UserSettingsDirectory() {
    std::error_code ec;
    if (const char* explicitRoot = std::getenv("VIXEN_SETTINGS_DIR"); explicitRoot && *explicitRoot) {
        return std::filesystem::absolute(std::filesystem::path(explicitRoot), ec);
    }
#ifdef _WIN32
    if (const char* roaming = std::getenv("APPDATA"); roaming && *roaming) {
        return std::filesystem::path(roaming) / "vixen";
    }
#else
    if (const char* xdg = std::getenv("XDG_CONFIG_HOME"); xdg && *xdg) {
        return std::filesystem::path(xdg) / "vixen";
    }
    if (const char* home = std::getenv("HOME"); home && *home) {
        return std::filesystem::path(home) / ".config" / "vixen";
    }
#endif
    return std::filesystem::absolute(std::filesystem::temp_directory_path(ec) / "vixen-settings", ec);
}

bool IsProcessAlive(std::uint64_t processId) noexcept {
    return ::Vixen::IsProcessAliveImpl(processId);
}

std::uint64_t CurrentProcessId() noexcept {
#ifdef _WIN32
    return static_cast<std::uint64_t>(::_getpid());
#else
    return static_cast<std::uint64_t>(::getpid());
#endif
}

std::filesystem::path ProcessTemporaryDirectory(std::string_view applicationName) {
    return ProcessTemporaryDirectoryLifetime().Acquire(applicationName);
}

std::uint64_t Checksum64(const void* data, std::size_t size) noexcept {
    constexpr std::uint64_t offset = 14695981039346656037ULL;
    constexpr std::uint64_t prime = 1099511628211ULL;
    auto hash = offset;
    const auto* bytes = static_cast<const unsigned char*>(data);
    for (std::size_t i = 0; i < size; ++i) {
        hash ^= bytes[i];
        hash *= prime;
    }
    return hash;
}

bool AtomicWriteFile(
    const std::filesystem::path& destination,
    const std::function<bool(std::ostream&)>& writer,
    std::string* error
) {
    std::error_code ec;
    if (!destination.parent_path().empty()) {
        std::filesystem::create_directories(destination.parent_path(), ec);
        if (ec) {
            if (error) *error = "create directory failed: " + ec.message();
            return false;
        }
    }

    static std::atomic<std::uint64_t> sequence{0};
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    const auto temporary = destination.parent_path() /
        (destination.filename().string() + ".tmp." + std::to_string(CurrentProcessId()) + "." +
         std::to_string(stamp) + "." + std::to_string(sequence.fetch_add(1, std::memory_order_relaxed)));
    {
        std::ofstream out(temporary, std::ios::binary | std::ios::trunc);
        if (!out) {
            if (error) *error = "failed to open temporary file";
            return false;
        }
        bool writerSucceeded = false;
        try {
            writerSucceeded = writer(out);
        } catch (...) {
            if (error) *error = "writer raised an exception";
        }
        out.flush();
        if (!out || !writerSucceeded) {
            if (error && error->empty()) *error = "failed while writing temporary file";
            out.close();
            std::filesystem::remove(temporary, ec);
            return false;
        }
    }

#ifdef _WIN32
    // FileRenameInfoEx with POSIX semantics replaces the destination while existing readers keep
    // their handle to the old inode, matching POSIX rename semantics without a delete-then-move
    // window.  The destination may be absent, so use REPLACE_IF_EXISTS for both first publish and
    // replacement.
    const auto destinationName = destination.native();
    if (destinationName.size() >
        static_cast<std::size_t>(std::numeric_limits<DWORD>::max()) / sizeof(wchar_t)) {
        if (error) *error = "destination path is too long for FileRenameInfoEx";
        std::filesystem::remove(temporary, ec);
        return false;
    }
    const auto destinationNameBytes = destinationName.size() * sizeof(wchar_t);
    const auto renameInfoSize = offsetof(FILE_RENAME_INFO, FileName) +
                                destinationNameBytes + sizeof(wchar_t);
    std::vector<char> renameInfoStorage(renameInfoSize);
    auto* renameInfo = reinterpret_cast<FILE_RENAME_INFO*>(renameInfoStorage.data());
    renameInfo->Flags = FILE_RENAME_FLAG_REPLACE_IF_EXISTS | FILE_RENAME_FLAG_POSIX_SEMANTICS;
    renameInfo->RootDirectory = nullptr;
    renameInfo->FileNameLength = static_cast<DWORD>(destinationNameBytes);
    std::memcpy(renameInfo->FileName, destinationName.data(), destinationNameBytes);
    renameInfo->FileName[destinationName.size()] = L'\0';

    constexpr int kMaxReplaceAttempts = 8;
    DWORD lastError = ERROR_SUCCESS;
    for (int attempt = 0; attempt < kMaxReplaceAttempts; ++attempt) {
        HANDLE replacement = ::CreateFileW(
            temporary.c_str(),
            GENERIC_READ | GENERIC_WRITE | DELETE,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
            nullptr,
            OPEN_EXISTING,
            FILE_ATTRIBUTE_NORMAL | FILE_FLAG_WRITE_THROUGH,
            nullptr);
        if (replacement == INVALID_HANDLE_VALUE) {
            lastError = ::GetLastError();
        } else {
            BOOL renamed = ::FlushFileBuffers(replacement);
            if (renamed) {
                renamed = ::SetFileInformationByHandle(
                    replacement,
                    FileRenameInfoEx,
                    renameInfoStorage.data(),
                    static_cast<DWORD>(renameInfoStorage.size()));
            }
            lastError = renamed ? ERROR_SUCCESS : ::GetLastError();
            ::CloseHandle(replacement);
            if (renamed) {
                return true;
            }
        }

        if (lastError == ERROR_SUCCESS) {
            return true;
        }

        if (lastError != ERROR_SHARING_VIOLATION || attempt + 1 == kMaxReplaceAttempts) {
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    if (error) *error = "SetFileInformationByHandle(FileRenameInfoEx) failed with error " +
                        std::to_string(lastError);
    std::filesystem::remove(temporary, ec);
    return false;
#else
    std::filesystem::rename(temporary, destination, ec);
    if (ec) {
        if (error) *error = ec.message();
        std::filesystem::remove(temporary, ec);
        return false;
    }
#endif
    return true;
}

namespace {

// `<destination>.tmp.<pid>.<stamp>.<sequence>` as AtomicWriteFile names its temporaries.
bool ParseAtomicWriteTemporaryName(const std::string& name, std::uint64_t& processId) noexcept {
    constexpr std::string_view kMarker = ".tmp.";
    const auto marker = name.rfind(kMarker);
    if (marker == std::string::npos || marker == 0) return false;
    std::string_view rest(name);
    rest.remove_prefix(marker + kMarker.size());
    std::uint64_t fields[3] = {0, 0, 0};
    for (int field = 0; field < 3; ++field) {
        const auto dot = rest.find('.');
        const bool last = field == 2;
        if (last != (dot == std::string_view::npos)) return false;
        const std::string_view digits = last ? rest : rest.substr(0, dot);
        if (digits.empty() || digits.size() > 19) return false;
        for (const char digit : digits) {
            if (!std::isdigit(static_cast<unsigned char>(digit))) return false;
            fields[field] = fields[field] * 10 + static_cast<std::uint64_t>(digit - '0');
        }
        if (!last) rest.remove_prefix(dot + 1);
    }
    processId = fields[0];
    return processId != 0;
}

} // namespace

std::size_t SweepDeadAtomicWriteTemporaries(const std::filesystem::path& directory) noexcept {
    std::size_t removed = 0;
    std::error_code ec;
    std::filesystem::directory_iterator entries(directory, ec);
    const std::filesystem::directory_iterator end;
    for (; !ec && entries != end; entries.increment(ec)) {
        std::error_code entryError;
        if (!entries->is_regular_file(entryError) || entryError) continue;
        std::uint64_t processId = 0;
        try {
            if (!ParseAtomicWriteTemporaryName(entries->path().filename().string(), processId)) continue;
        } catch (...) {
            continue;
        }
        if (processId == CurrentProcessId() || IsProcessAliveImpl(processId)) continue;
        if (std::filesystem::remove(entries->path(), entryError) && !entryError) ++removed;
    }
    return removed;
}

bool AtomicWriteBytes(
    const std::filesystem::path& destination,
    const char* bytes,
    std::size_t size,
    std::string* error
) {
    if (size > static_cast<std::size_t>(std::numeric_limits<std::streamsize>::max())) {
        if (error) *error = "byte payload exceeds stream size limit";
        return false;
    }
    return AtomicWriteFile(destination, [bytes, size](std::ostream& out) {
        if (size != 0) out.write(bytes, static_cast<std::streamsize>(size));
        return static_cast<bool>(out);
    }, error);
}

bool AtomicWriteText(
    const std::filesystem::path& destination,
    std::string_view text,
    std::string* error
) {
    return AtomicWriteBytes(destination, text.data(), text.size(), error);
}

} // namespace Vixen
