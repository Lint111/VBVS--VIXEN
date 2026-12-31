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
#include <utility>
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
#include <fcntl.h>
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

std::filesystem::path ResolveRuntimeCachePath(const std::filesystem::path& configuredPath) {
    if (configuredPath.is_absolute()) return configuredPath;

    if (const auto executableDirectory = ExecutableDirectory(); !executableDirectory.empty()) {
        return executableDirectory / configuredPath;
    }

    std::error_code ec;
    return std::filesystem::absolute(configuredPath, ec);
}

} // namespace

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
            const BOOL flushed = ::FlushFileBuffers(replacement);
            BOOL renamed = flushed;
            if (renamed) {
                renamed = ::SetFileInformationByHandle(
                    replacement,
                    FileRenameInfoEx,
                    renameInfoStorage.data(),
                    static_cast<DWORD>(renameInfoStorage.size()));
            }
            lastError = renamed ? ERROR_SUCCESS : ::GetLastError();
            ::CloseHandle(replacement);
            if (renamed) return true;
            // The Windows WSL redirector rejects FileRenameInfoEx. Allow
            // only a same-volume rename of the flushed sibling. Never copy
            // across volumes or unlink the old entry before publication.
            if (flushed && (lastError == ERROR_INVALID_PARAMETER || lastError == ERROR_NOT_SUPPORTED ||
                            lastError == ERROR_INVALID_FUNCTION)) {
                if (::MoveFileExW(temporary.c_str(), destination.c_str(), MOVEFILE_REPLACE_EXISTING))
                    return true;
                lastError = ::GetLastError();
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

#ifdef _WIN32
namespace {
OVERLAPPED OverlappedAt(std::uint64_t offset) noexcept {
    OVERLAPPED at{};
    at.Offset = static_cast<DWORD>(offset);
    at.OffsetHigh = static_cast<DWORD>(offset >> 32);
    return at;
}
} // namespace
#endif

FileKeyLock::FileKeyLock(FileKeyLock&& other) noexcept
    : m_handle(std::exchange(other.m_handle, kNone)), m_offset(other.m_offset) {}

FileKeyLock& FileKeyLock::operator=(FileKeyLock&& other) noexcept {
    if (this != &other) {
        Release();
        m_handle = std::exchange(other.m_handle, kNone);
        m_offset = other.m_offset;
    }
    return *this;
}

FileKeyLock::~FileKeyLock() { Release(); }

void FileKeyLock::Release() noexcept {
    if (!Owned()) return;
#ifdef _WIN32
    // An explicit unlock is immediate; after a plain close the system unlocks "when resources allow".
    OVERLAPPED at = OverlappedAt(m_offset);
    ::UnlockFileEx(reinterpret_cast<HANDLE>(m_handle), 0, 1, 0, &at);
    ::CloseHandle(reinterpret_cast<HANDLE>(m_handle));
#else
    ::close(static_cast<int>(m_handle));
#endif
    m_handle = kNone;
}

FileKeyLock FileKeyLock::Acquire(const std::filesystem::path& file, std::uint64_t key,
                                 const std::function<void()>& onWait, std::string* error) {
    // One byte at the key's offset. Both systems lock bytes behind the end of the file.
    std::error_code ec;
    std::filesystem::create_directories(file.parent_path(), ec);
    FileKeyLock lock;
    lock.m_offset = key >> 1;  // offsets of a file are 63 bits wide
    const auto failed = [&](const char* what, auto code) {
        if (error) *error = std::string(what) + " failed for " + file.string() + " with error " + std::to_string(code);
        lock.Release();
        return std::move(lock);
    };
#ifdef _WIN32
    const HANDLE handle = ::CreateFileW(file.c_str(), GENERIC_READ | GENERIC_WRITE,
                                        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_ALWAYS,
                                        FILE_ATTRIBUTE_NORMAL, nullptr);
    if (handle == INVALID_HANDLE_VALUE) return failed("CreateFileW", ::GetLastError());
    lock.m_handle = reinterpret_cast<std::intptr_t>(handle);
    const auto take = [&](DWORD mode) {
        OVERLAPPED at = OverlappedAt(lock.m_offset);
        return ::LockFileEx(handle, LOCKFILE_EXCLUSIVE_LOCK | mode, 0, 1, 0, &at) != FALSE;
    };
    if (take(LOCKFILE_FAIL_IMMEDIATELY)) return lock;
    if (const DWORD code = ::GetLastError(); code != ERROR_LOCK_VIOLATION && code != ERROR_IO_PENDING) {
        return failed("LockFileEx", code);
    }
    if (onWait) onWait();
    if (!take(0)) return failed("LockFileEx", ::GetLastError());
#else
    const int descriptor = ::open(file.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0666);
    if (descriptor < 0) return failed("open", errno);
    lock.m_handle = descriptor;
    // Locks of the open file, not of the process: they also exclude threads and end with this descriptor.
    const auto take = [&](int command) {
        struct flock at{};
        at.l_type = F_WRLCK;
        at.l_whence = SEEK_SET;
        at.l_start = static_cast<off_t>(lock.m_offset);
        at.l_len = 1;
        int result = 0;
        do { result = ::fcntl(descriptor, command, &at); } while (result != 0 && errno == EINTR);
        return result == 0;
    };
    if (take(F_OFD_SETLK)) return lock;
    if (errno != EAGAIN && errno != EACCES) return failed("fcntl", errno);
    if (onWait) onWait();
    if (!take(F_OFD_SETLKW)) return failed("fcntl", errno);
#endif
    return lock;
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
