#pragma once

#include "xspeech_speak.h"

#include <algorithm>
#include <cstddef>
#include <memory>

namespace xspeak {

// Player serializes access to this buffer from the producer and the device callback.
class PlaybackBuffer {
public:
    static constexpr std::size_t capacity = XSPEAK_SAMPLE_RATE * 60;
    static constexpr std::size_t reserve = XSPEAK_SAMPLE_RATE * 240 / 1000;

    void begin() {
        if (!pcm_) pcm_.reset(new float[capacity]);
        read_ = written_ = 0;
        active_ = buffering_ = true;
        terminal_ = false;
    }

    bool append(const float* samples, std::size_t count) {
        if (!active_ || terminal_ || count > capacity - written_) return false;
        std::copy_n(samples, count, pcm_.get() + written_);
        written_ += count;
        return true;
    }

    bool active() const { return active_; }

    bool ready() const {
        const auto available = written_ - read_;
        return active_ && available && (!buffering_ || terminal_ || available >= reserve);
    }

    void render(float* output, std::size_t frames) {
        std::size_t count = 0;
        if (ready()) {
            count = std::min(written_ - read_, frames);
            std::copy_n(pcm_.get() + read_, count, output);
            read_ += count;
            buffering_ = false;
        }
        std::fill(output + count, output + frames, 0.f);
        if (terminal_ && read_ == written_) active_ = false;
        else if (count < frames) buffering_ = true;
    }

    void finish(bool success) {
        terminal_ = true;
        if (!success) read_ = written_;
        if (read_ == written_) active_ = false;
    }

private:
    std::unique_ptr<float[]> pcm_;
    std::size_t read_ = 0, written_ = 0;
    bool active_ = false, buffering_ = true, terminal_ = false;
};

}
