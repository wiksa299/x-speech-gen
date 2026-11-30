#include "playback_buffer.hpp"

#include <array>
#include <cstdlib>
#include <iostream>

using xspeak::PlaybackBuffer;

void require(bool condition, const char* failure) {
    if (condition) return;
    std::cerr << failure << '\n';
    std::exit(1);
}

int main() {
    constexpr std::size_t reserve = PlaybackBuffer::reserve;
    std::array<float, reserve> input, output;
    input.fill(0.5f);
    PlaybackBuffer buffer;

    buffer.begin();
    require(buffer.append(input.data(), reserve - 1) && !buffer.ready(), "Preview started below the reserve");
    buffer.render(output.data(), output.size());
    require(output.front() == 0.f && output.back() == 0.f, "Buffering emitted audio early");
    require(buffer.append(input.data(), 1) && buffer.ready(), "Preview did not start when the reserve was full");
    buffer.render(output.data(), output.size());
    require(output.front() == 0.5f && output.back() == 0.5f, "Initial samples did not play in order");

    buffer.render(output.data(), output.size());
    require(buffer.append(input.data(), 100) && !buffer.ready(), "Preview resumed too early after an underrun");
    buffer.render(output.data(), output.size());
    require(output.front() == 0.f && output.back() == 0.f, "Rebuffering consumed the partial refill");
    buffer.finish(true);
    require(buffer.ready(), "A terminal stream could not play its short tail");
    buffer.render(output.data(), output.size());
    require(output[99] == 0.5f && output[100] == 0.f && !buffer.active(), "Preview lost its final samples");

    buffer.begin();
    require(buffer.append(input.data(), 1) && !buffer.ready(), "Short preview started before completion");
    buffer.finish(true);
    require(buffer.ready(), "A completed short preview was held in the buffer");
    buffer.render(output.data(), output.size());
    require(output.front() == 0.5f && !buffer.active(), "Completed short preview was not played");

    buffer.begin();
    buffer.append(input.data(), reserve);
    buffer.finish(false);
    buffer.render(output.data(), output.size());
    require(!buffer.active() && output.front() == 0.f, "Stopping a preview left pending audio");
}
