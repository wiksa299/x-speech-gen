#include "preference_writer.hpp"

#include <condition_variable>
#include <exception>
#include <fstream>
#include <map>
#include <mutex>
#include <thread>
#include <utility>

namespace xspeak {
namespace {
bool update_file(const fs::path& path, const std::optional<Json>& value, std::size_t limit) {
    std::error_code error;
    if (!value) {
        fs::remove(path, error);
        return !error;
    }
    const auto bytes = value->dump();
    if (limit && bytes.size() > limit) return false;
    auto temporary = path;
    temporary += ".part";
    std::ofstream file(temporary, std::ios::binary | std::ios::trunc);
    file << bytes << '\n';
    file.close();
    if (file) {
        fs::rename(temporary, path, error);
        if (!error) return true;
    }
    fs::remove(temporary, error);
    return false;
}
}

struct PreferenceWriter::Impl {
    struct Update {
        Revision revision;
        std::optional<Json> value;
        Completion complete;
        std::size_t limit;
    };
    mutable std::mutex mutex;
    std::condition_variable changed;
    std::map<fs::path, Update> pending;
    std::map<fs::path, Result> results;
    Revision revision = 0;
    bool stopping = false;
    bool writing = false;
    std::thread worker;

    Revision enqueue(fs::path path, std::optional<Json> value, Completion complete, std::size_t limit) {
        std::lock_guard lock(mutex);
        const auto ticket = ++revision;
        pending.insert_or_assign(std::move(path), Update{ticket, std::move(value), std::move(complete), limit});
        changed.notify_all();
        return ticket;
    }

    void run() {
        std::unique_lock lock(mutex);
        while (true) {
            changed.wait(lock, [&] { return stopping || !pending.empty(); });
            if (pending.empty()) break;
            auto next = pending.extract(pending.begin());
            const auto& path = next.key();
            const auto& update = next.mapped();
            writing = true;
            lock.unlock();
            bool saved = false;
            try { saved = update_file(path, update.value, update.limit); } catch (const std::exception&) {}
            if (update.complete) update.complete(saved);
            lock.lock();
            results.insert_or_assign(path, Result{update.revision, saved});
            writing = false;
            changed.notify_all();
        }
    }
};

PreferenceWriter::PreferenceWriter() : impl_(std::make_unique<Impl>()) {
    impl_->worker = std::thread([state = impl_.get()] { state->run(); });
}

PreferenceWriter::~PreferenceWriter() {
    {
        std::lock_guard lock(impl_->mutex);
        impl_->stopping = true;
    }
    impl_->changed.notify_all();
    impl_->worker.join();
}

PreferenceWriter::Revision PreferenceWriter::write(fs::path path, Json value, Completion complete, std::size_t limit) {
    return impl_->enqueue(std::move(path), std::move(value), std::move(complete), limit);
}

void PreferenceWriter::erase(fs::path path, Completion complete) {
    impl_->enqueue(std::move(path), std::nullopt, std::move(complete), 0);
}

PreferenceWriter::Result PreferenceWriter::result(const fs::path& path) const {
    std::lock_guard lock(impl_->mutex);
    const auto found = impl_->results.find(path);
    return found == impl_->results.end() ? Result{0, false} : found->second;
}

void PreferenceWriter::flush() {
    std::unique_lock lock(impl_->mutex);
    impl_->changed.wait(lock, [&] { return impl_->pending.empty() && !impl_->writing; });
}

}
