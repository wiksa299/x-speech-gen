#include "player.hpp"
#include "playback_buffer.hpp"

#define MINIAUDIO_IMPLEMENTATION
#define MA_NO_DECODING
#define MA_NO_ENCODING
#define MA_NO_RESOURCE_MANAGER
#define MA_NO_ENGINE
#include <miniaudio.h>

#include <condition_variable>
#include <mutex>
#include <thread>

namespace xspeak {
struct Player::State {
    mutable std::mutex mutex;
    std::condition_variable changed;
    PlaybackBuffer buffer;
    bool stopping = false;
    std::string failure;
    std::thread worker;

    static void audio(ma_device* device, void* output, const void*, ma_uint32 frames) {
        auto& state = *static_cast<State*>(device->pUserData);
        std::lock_guard lock(state.mutex);
        state.buffer.render(static_cast<float*>(output), frames);
        if (!state.buffer.active()) state.changed.notify_one();
    }

    void run() {
        bool opened = false;
        ma_device device{};
        std::unique_lock lock(mutex);
        while (!stopping) {
            changed.wait(lock, [&] { return stopping || (opened ? !buffer.active() : buffer.ready()); });
            if (stopping) break;
            if (opened) {
                lock.unlock();
                ma_device_uninit(&device);
                lock.lock();
                opened = false;
            } else {
                auto config = ma_device_config_init(ma_device_type_playback);
                config.playback.format = ma_format_f32;
                config.playback.channels = 1;
                config.sampleRate = XSPEAK_SAMPLE_RATE;
                config.pUserData = this;
                config.dataCallback = &State::audio;
                lock.unlock();
                auto result = ma_device_init(nullptr, &config, &device);
                if (result == MA_SUCCESS) {
                    result = ma_device_start(&device);
                    if (result != MA_SUCCESS) ma_device_uninit(&device);
                }
                lock.lock();
                opened = result == MA_SUCCESS;
                if (!opened) {
                    failure = "error.audio";
                    buffer.finish(false);
                }
            }
        }
        lock.unlock();
        if (opened) ma_device_uninit(&device);
    }
};

Player::Player() : state_(std::make_unique<State>()) {
    state_->worker = std::thread([state = state_.get()] { state->run(); });
}
Player::~Player() {
    {
        std::lock_guard lock(state_->mutex);
        state_->stopping = true;
    }
    state_->changed.notify_one();
    state_->worker.join();
}
void Player::begin() {
    std::lock_guard lock(state_->mutex);
    state_->buffer.begin();
    state_->failure.clear();
    state_->changed.notify_one();
}
bool Player::append(const float* samples, std::size_t count) {
    std::lock_guard lock(state_->mutex);
    if (!state_->buffer.append(samples, count)) return false;
    state_->changed.notify_one();
    return true;
}
void Player::finish(bool success) {
    std::lock_guard lock(state_->mutex);
    state_->buffer.finish(success);
    state_->changed.notify_one();
}
std::string Player::error() const {
    std::lock_guard lock(state_->mutex);
    return state_->failure;
}
bool Player::playing() const {
    std::lock_guard lock(state_->mutex);
    return state_->buffer.active();
}
}
