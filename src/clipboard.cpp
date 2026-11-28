#include "clipboard.hpp"

#include <algorithm>

#ifdef _WIN32
#include <windows.h>
#else
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdint>
#include <cstdlib>
#include <fcntl.h>
#include <initializer_list>
#include <memory>
#include <signal.h>
#include <spawn.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <vector>

#ifdef __APPLE__
#include <crt_externs.h>
#else
extern char** environ;
#endif
#endif

namespace xspeak {
namespace {
constexpr std::size_t max_paste_bytes = 128 * 1024;
}

#ifdef _WIN32
bool copy_clipboard_text(const std::string& text) {
    const auto length = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.c_str(), -1, nullptr, 0);
    if (!length) return false;
    const auto handle = GlobalAlloc(GMEM_MOVEABLE, static_cast<SIZE_T>(length) * sizeof(wchar_t));
    if (!handle) return false;
    auto* buffer = static_cast<wchar_t*>(GlobalLock(handle));
    const bool converted = buffer &&
        MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.c_str(), -1, buffer, length) != 0;
    if (buffer) GlobalUnlock(handle);

    bool copied = false;
    if (converted) {
        const auto owner = CreateWindowExW(0, L"Static", nullptr, 0, 0, 0, 0, 0,
                                          HWND_MESSAGE, nullptr, GetModuleHandleW(nullptr), nullptr);
        if (owner && OpenClipboard(owner)) {
            copied = EmptyClipboard() && SetClipboardData(CF_UNICODETEXT, handle);
            CloseClipboard();
        }
        if (owner) DestroyWindow(owner);
    }
    if (!copied) GlobalFree(handle);
    return copied;
}

std::optional<std::string> paste_clipboard_text() {
    if (!OpenClipboard(nullptr)) return std::nullopt;
    struct CloseClipboardOnExit { ~CloseClipboardOnExit() { CloseClipboard(); } } close;
    const auto handle = GetClipboardData(CF_UNICODETEXT);
    if (!handle) return std::nullopt;
    const auto* text = static_cast<const wchar_t*>(GlobalLock(handle));
    if (!text) return std::nullopt;
    struct UnlockOnExit { HGLOBAL handle; ~UnlockOnExit() { GlobalUnlock(handle); } } unlock{handle};
    const auto count = std::min(GlobalSize(handle) / sizeof(wchar_t), max_paste_bytes + 1);
    const auto* end = std::find(text, text + count, L'\0');
    if (end == text + count) return std::nullopt;
    if (end == text) return std::string{};
    const auto length = static_cast<int>(end - text);
    const auto bytes = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, text, length, nullptr, 0, nullptr, nullptr);
    if (bytes <= 0 || static_cast<std::size_t>(bytes) > max_paste_bytes) return std::nullopt;
    std::string result(bytes, '\0');
    if (!WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, text, length, result.data(), bytes, nullptr, nullptr))
        return std::nullopt;
    return result;
}
#else
namespace {
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;
constexpr auto clipboard_timeout = 2s;
struct CloseFile {
    void operator()(FILE* file) const { std::fclose(file); }
};
using File = std::unique_ptr<FILE, CloseFile>;

File clipboard_file() {
    File file(std::tmpfile());
    if (file && fcntl(fileno(file.get()), F_SETFD, FD_CLOEXEC) < 0) file.reset();
    return file;
}

bool run_clipboard(std::initializer_list<const char*> command, int input, int output, Clock::time_point deadline) {
    if (Clock::now() >= deadline) return false;
    std::vector<char*> arguments;
    for (auto* arg : command) arguments.push_back(const_cast<char*>(arg));
    arguments.push_back(nullptr);

    posix_spawn_file_actions_t actions;
    if (posix_spawn_file_actions_init(&actions) != 0) return false;
    pid_t child = -1;
    const bool redirected = (input < 0 ?
        posix_spawn_file_actions_addopen(&actions, STDIN_FILENO, "/dev/null", O_RDONLY, 0) :
        posix_spawn_file_actions_adddup2(&actions, input, STDIN_FILENO)) == 0 &&
        (output < 0 ?
        posix_spawn_file_actions_addopen(&actions, STDOUT_FILENO, "/dev/null", O_WRONLY, 0) :
        posix_spawn_file_actions_adddup2(&actions, output, STDOUT_FILENO)) == 0 &&
        posix_spawn_file_actions_addopen(&actions, STDERR_FILENO, "/dev/null", O_WRONLY, 0) == 0;
#ifdef __APPLE__
    auto* environment = *_NSGetEnviron();
#else
    auto* environment = environ;
#endif
    const bool launched = redirected &&
        posix_spawnp(&child, arguments.front(), &actions, nullptr, arguments.data(), environment) == 0;
    posix_spawn_file_actions_destroy(&actions);
    if (!launched) return false;

    int status = 0;
    for (;;) {
        const auto result = waitpid(child, &status, WNOHANG);
        if (result == child) return WIFEXITED(status) && WEXITSTATUS(status) == 0;
        if (result < 0 && errno != EINTR) return false;
        struct stat info{};
        const bool oversized = output >= 0 && fstat(output, &info) == 0 && info.st_size >= 0 &&
            static_cast<std::uintmax_t>(info.st_size) > max_paste_bytes;
        if (oversized || Clock::now() >= deadline) {
            kill(child, SIGKILL);
            while (waitpid(child, &status, 0) < 0 && errno == EINTR) {}
            return false;
        }
        std::this_thread::sleep_for(2ms);
    }
}
}

bool copy_clipboard_text(const std::string& text) {
    auto input = clipboard_file();
    if (!input || std::fwrite(text.data(), 1, text.size(), input.get()) != text.size()) return false;
    const auto deadline = Clock::now() + clipboard_timeout;
    const auto copy_with = [&](std::initializer_list<const char*> command) {
        return std::fseek(input.get(), 0, SEEK_SET) == 0 &&
            run_clipboard(command, fileno(input.get()), -1, deadline);
    };
#ifdef __APPLE__
    return copy_with({"/usr/bin/env", "LC_ALL=en_US.UTF-8", "/usr/bin/pbcopy"});
#else
    return (std::getenv("WAYLAND_DISPLAY") && copy_with({"wl-copy", "--type", "text/plain;charset=utf-8"})) ||
        (std::getenv("DISPLAY") && copy_with({"xclip", "-selection", "clipboard", "-in", "-silent"}));
#endif
}

std::optional<std::string> paste_clipboard_text() {
    const auto deadline = Clock::now() + clipboard_timeout;
    const auto paste_with = [&](std::initializer_list<const char*> command) -> std::optional<std::string> {
        auto output = clipboard_file();
        if (!output || !run_clipboard(command, -1, fileno(output.get()), deadline) ||
            std::fseek(output.get(), 0, SEEK_SET) != 0) return std::nullopt;
        struct stat info{};
        if (fstat(fileno(output.get()), &info) != 0 || info.st_size < 0 ||
            static_cast<std::uintmax_t>(info.st_size) > max_paste_bytes) return std::nullopt;
        std::string text(static_cast<std::size_t>(info.st_size), '\0');
        if (std::fread(text.data(), 1, text.size(), output.get()) != text.size() ||
            text.find('\0') != std::string::npos)
            return std::nullopt;
        return text;
    };
#ifdef __APPLE__
    return paste_with({"/usr/bin/env", "LC_ALL=en_US.UTF-8", "/usr/bin/pbpaste"});
#else
    if (std::getenv("WAYLAND_DISPLAY")) {
        auto text = paste_with({"wl-paste", "--no-newline", "--type", "text"});
        if (text) return text;
    }
    if (std::getenv("DISPLAY")) return paste_with({"xclip", "-selection", "clipboard", "-out", "-target", "UTF8_STRING"});
    return std::nullopt;
#endif
}
#endif
}
