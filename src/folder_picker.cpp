#include "folder_picker.hpp"

#include <chrono>
#include <condition_variable>
#include <mutex>
#include <thread>
#include <utility>

namespace xspeak {

struct FolderPicker::Impl {
    explicit Impl(fs::path executable)
        : process(std::move(executable), [this] {
              std::lock_guard lock(mutex);
              input = true;
              changed.notify_one();
          }) {}

    mutable std::mutex mutex;
    std::condition_variable changed;
    Process process;
    Json request;
    std::optional<Selection> selection;
    bool picking = false;
    bool input = false;
    bool stopping = false;
    std::thread worker;

    Selection pick(const Json& command);
    void run();
};

FolderPicker::Selection FolderPicker::Impl::pick(const Json& command) {
    const auto& strings = command.at("ui_strings");
    const auto failure = [&] { return Selection{{}, strings.value("error.picker", "Could not open the folder picker")}; };
    if (!process.start() || !process.send(command)) return failure();

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::minutes(10);
    std::unique_lock lock(mutex);
    while (changed.wait_until(lock, deadline, [&] { return stopping || input; }) && !stopping) {
        input = false;
        lock.unlock();
        auto batch = process.receive();
        if (!batch.frames.empty()) {
            const auto& frame = batch.frames.front();
            if (!frame.message.is_object() || frame.message.value("type", "") != "folder_pick") return failure();
            const auto path = frame.message.value("path", Json{});
            if (path.is_string()) {
                auto result = path.get<std::string>();
                if (result.size() > 8192 || result.find('\0') != std::string::npos)
                    return {{}, strings.value("error.picker_path", "Invalid folder path")};
                return {std::move(result), {}};
            }
            if (path.is_null()) return {{}, frame.message.value("detail", "")};
            return failure();
        }
        if (batch.end != ChannelEnd::Open || batch.write_closed) return failure();
        lock.lock();
    }
    return stopping ? Selection{} : Selection{{}, strings.value("error.folder_timeout", "Models folder operation timed out")};
}

void FolderPicker::Impl::run() {
    std::unique_lock lock(mutex);
    while (true) {
        changed.wait(lock, [&] { return stopping || request.is_object(); });
        if (stopping) break;
        auto command = std::exchange(request, nullptr);
        input = false;
        lock.unlock();
        Selection picked;
        try { picked = pick(command); }
        catch (const std::exception&) {
            picked.error = command.at("ui_strings").value("error.picker", "Could not open the folder picker");
        }
        process.stop();
        lock.lock();
        picking = false;
        if (!stopping) selection = std::move(picked);
    }
}

FolderPicker::FolderPicker(fs::path executable) : impl_(std::make_unique<Impl>(std::move(executable))) {
    impl_->worker = std::thread([state = impl_.get()] { state->run(); });
}

FolderPicker::~FolderPicker() {
    {
        std::lock_guard lock(impl_->mutex);
        impl_->stopping = true;
    }
    impl_->changed.notify_one();
    impl_->worker.join();
}

bool FolderPicker::open(Json strings) {
    std::lock_guard lock(impl_->mutex);
    if (impl_->picking || impl_->selection) return false;
    impl_->request = {{"type", "pick_folder"}, {"protocol", protocol_version}, {"ui_strings", std::move(strings)}};
    impl_->picking = true;
    impl_->changed.notify_one();
    return true;
}

bool FolderPicker::pending() const {
    std::lock_guard lock(impl_->mutex);
    return impl_->picking;
}

std::optional<FolderPicker::Selection> FolderPicker::take() {
    std::lock_guard lock(impl_->mutex);
    return std::exchange(impl_->selection, std::nullopt);
}

}
