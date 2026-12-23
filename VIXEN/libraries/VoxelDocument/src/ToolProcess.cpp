#include "ToolProcess.h"

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>
extern char** environ;
#endif

namespace Vixen::Editor {

#ifdef _WIN32
namespace {

// The narrow strings of a process are in its code page (UTF-8 with utf8-code-page.manifest).
std::wstring Widen(const std::string& text) {
    const int size = MultiByteToWideChar(CP_ACP, 0, text.data(), static_cast<int>(text.size()), nullptr, 0);
    std::wstring wide(static_cast<size_t>(size), L'\0');
    MultiByteToWideChar(CP_ACP, 0, text.data(), static_cast<int>(text.size()), wide.data(), size);
    return wide;
}

// Quotes one argument the way CommandLineToArgvW and the C runtime read it back.
void AppendQuoted(std::wstring& line, const std::string& argument) {
    if (!line.empty()) line += L' ';
    line += L'"';
    size_t backslashes = 0;
    for (const wchar_t c : Widen(argument)) {
        if (c == L'"') line.append(backslashes + 1, L'\\');
        backslashes = c == L'\\' ? backslashes + 1 : 0;
        line += c;
    }
    line.append(backslashes, L'\\');
    line += L'"';
}

}  // namespace

ToolResult RunTool(const std::string& program, const std::vector<std::string>& arguments) {
    std::wstring line;
    AppendQuoted(line, program);
    for (const auto& argument : arguments) AppendQuoted(line, argument);

    SECURITY_ATTRIBUTES inherit{sizeof(inherit), nullptr, TRUE};
    HANDLE read = nullptr, write = nullptr;
    if (!CreatePipe(&read, &write, &inherit, 0)) return {-1, "cannot create a pipe for " + program};
    SetHandleInformation(read, HANDLE_FLAG_INHERIT, 0);
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    startup.dwFlags = STARTF_USESTDHANDLES;
    startup.hStdOutput = write;
    startup.hStdError = write;
    PROCESS_INFORMATION process{};
    const BOOL started = CreateProcessW(nullptr, line.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW,
                                        nullptr, nullptr, &startup, &process);
    const DWORD startError = started ? 0 : GetLastError();
    CloseHandle(write);
    ToolResult result;
    if (!started) {
        CloseHandle(read);
        result.output = "cannot start " + program + " (Windows error " + std::to_string(startError) + ")";
        return result;
    }
    char buffer[4096];
    DWORD count = 0;
    while (ReadFile(read, buffer, sizeof(buffer), &count, nullptr) && count > 0) result.output.append(buffer, count);
    CloseHandle(read);
    WaitForSingleObject(process.hProcess, INFINITE);
    DWORD exitCode = 0;
    if (GetExitCodeProcess(process.hProcess, &exitCode)) result.exitCode = static_cast<int>(exitCode);
    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);
    return result;
}
#else
ToolResult RunTool(const std::string& program, const std::vector<std::string>& arguments) {
    std::vector<char*> argv;
    argv.push_back(const_cast<char*>(program.c_str()));
    for (const auto& argument : arguments) argv.push_back(const_cast<char*>(argument.c_str()));
    argv.push_back(nullptr);

    int ends[2];
    if (pipe2(ends, O_CLOEXEC) != 0) return {-1, "cannot create a pipe for " + program};
    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    posix_spawn_file_actions_adddup2(&actions, ends[1], STDOUT_FILENO);
    posix_spawn_file_actions_adddup2(&actions, ends[1], STDERR_FILENO);
    pid_t child = 0;
    const int startError = posix_spawnp(&child, program.c_str(), &actions, nullptr, argv.data(), environ);
    posix_spawn_file_actions_destroy(&actions);
    close(ends[1]);
    ToolResult result;
    if (startError != 0) {
        close(ends[0]);
        result.output = "cannot start " + program + ": " + std::strerror(startError);
        return result;
    }
    char buffer[4096];
    for (;;) {
        const ssize_t count = read(ends[0], buffer, sizeof(buffer));
        if (count > 0) result.output.append(buffer, static_cast<size_t>(count));
        else if (count == 0 || errno != EINTR) break;
    }
    close(ends[0]);
    int status = 0;
    pid_t waited = 0;
    do waited = waitpid(child, &status, 0); while (waited < 0 && errno == EINTR);
    if (waited == child && WIFEXITED(status)) result.exitCode = WEXITSTATUS(status);
    return result;
}
#endif

}  // namespace Vixen::Editor
