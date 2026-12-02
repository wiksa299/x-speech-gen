#pragma once

#include <nlohmann/json.hpp>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <vector>

namespace xspeak {

using Json = nlohmann::json;
namespace fs = std::filesystem;
inline constexpr int protocol_version = 1;

struct Frame {
    Json message;
    std::uint64_t id = 0;
    std::uint64_t offset = 0;
    std::vector<float> samples;
};

enum class ChannelEnd { Open, Closed, InvalidFrame };

struct ProcessInput {
    std::vector<Frame> frames;
    ChannelEnd end;
    bool write_closed;
};

class Process {
public:
    Process(fs::path executable, std::function<void()> on_input);
    ~Process();
    bool start();
    static std::string encode(const Json& message);
    bool send(const Json& message);
    bool send_frame(std::string frame, bool control = false);
    ProcessInput receive();
    bool failed() const;
    std::optional<std::uint64_t> resident_bytes() const;
    void stop(bool graceful = true);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}
