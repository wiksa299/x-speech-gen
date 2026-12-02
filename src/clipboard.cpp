#include "clipboard.hpp"

#include <algorithm>

#ifdef _WIN32
#include "process.hpp"

#include <chrono>
#include <condition_variable>
#include <mutex>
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
namespace {
std::optional<std::string> run_clipboard(const fs::path& helper, const std::atomic_bool& stop, Json request) {
    using namespace std::chrono_literals;
    if (helper.empty() || stop.load(std::memory_order_relaxed)) return std::nullopt;
    std::mutex mutex;
    std::condition_variable changed;
    bool input = false;
    Process process(helper, [&] {
        std::lock_guard lock(mutex);
        input = true;
        changed.notify_one();
    });
    const auto deadline = std::chrono::steady_clock::now() + 2s;
    request["type"] = "clipboard";
    request["protocol"] = protocol_version;
    if (!process.start()) return std::nullopt;
    if (!process.send(request)) { process.stop(false); return std::nullopt; }
    std::string text;
    bool finished = false, ok = false;
    std::unique_lock lock(mutex);
    while (!finished && !stop.load(std::memory_order_relaxed) && std::chrono::steady_clock::now() < deadline) {
        if (!changed.wait_for(lock, 5ms, [&] { return input; })) continue;
        input = false;
        lock.unlock();
        const auto batch = process.receive();
        for (const auto& frame : batch.frames) {
            const auto& reply = frame.message;
            if (reply.is_object() && reply.value("type", "") == "clipboard") {
                const auto part = reply.find("text");
                if (part != reply.end() && part->is_string()) {
                    const auto& chunk = part->get_ref<const std::string&>();
                    if (chunk.size() <= max_paste_bytes - text.size()) {
                        text += chunk;
                        continue;
                    }
                } else {
                    ok = reply.value("ok", false);
                }
            }
            finished = true;
            break;
        }
        if (batch.end != ChannelEnd::Open || batch.write_closed) break;
        lock.lock();
    }
    if (lock.owns_lock()) lock.unlock();
    if (!ok) process.stop(false);
    return ok ? std::optional{std::move(text)} : std::nullopt;
}
}

bool copy_clipboard_text(const fs::path& helper, const std::atomic_bool& stop, const std::string& text) {
    return run_clipboard(helper, stop, {{"text", text}}).has_value();
}

std::optional<std::string> paste_clipboard_text(const fs::path& helper, const std::atomic_bool& stop) {
    return run_clipboard(helper, stop, Json::object());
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

bool run_clipboard(std::initializer_list<const char*> command, int input, int output, Clock::time_point deadline,
                   const std::atomic_bool& stop) {
    if (stop.load(std::memory_order_relaxed) || Clock::now() >= deadline) return false;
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
    posix_spawnattr_t attributes;
    const bool initialized = posix_spawnattr_init(&attributes) == 0;
    const bool launched = redirected && initialized &&
        posix_spawnattr_setflags(&attributes, POSIX_SPAWN_SETPGROUP) == 0 &&
        posix_spawnattr_setpgroup(&attributes, 0) == 0 &&
        posix_spawnp(&child, arguments.front(), &actions, &attributes, arguments.data(), environment) == 0;
    if (initialized) posix_spawnattr_destroy(&attributes);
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
        if (stop.load(std::memory_order_relaxed) || oversized || Clock::now() >= deadline) {
            kill(-child, SIGKILL);
            while (waitpid(child, &status, 0) < 0 && errno == EINTR) {}
            return false;
        }
        std::this_thread::sleep_for(2ms);
    }
}
}

bool copy_clipboard_text(const std::filesystem::path&, const std::atomic_bool& stop, const std::string& text) {
    auto input = clipboard_file();
    if (!input || std::fwrite(text.data(), 1, text.size(), input.get()) != text.size()) return false;
    const auto deadline = Clock::now() + clipboard_timeout;
    const auto copy_with = [&](std::initializer_list<const char*> command) {
        return std::fseek(input.get(), 0, SEEK_SET) == 0 &&
            run_clipboard(command, fileno(input.get()), -1, deadline, stop);
    };
#ifdef __APPLE__
    return copy_with({"/usr/bin/env", "LC_ALL=en_US.UTF-8", "/usr/bin/pbcopy"});
#else
    return (std::getenv("WAYLAND_DISPLAY") && copy_with({"wl-copy", "--type", "text/plain;charset=utf-8"})) ||
        (std::getenv("DISPLAY") && copy_with({"xclip", "-selection", "clipboard", "-in", "-silent"}));
#endif
}

std::optional<std::string> paste_clipboard_text(const std::filesystem::path&, const std::atomic_bool& stop) {
    const auto deadline = Clock::now() + clipboard_timeout;
    const auto paste_with = [&](std::initializer_list<const char*> command) -> std::optional<std::string> {
        auto output = clipboard_file();
        if (!output || !run_clipboard(command, -1, fileno(output.get()), deadline, stop) ||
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
