#include "service.hpp"

#include <array>
#include <chrono>
#include <cstdio>
#include <fstream>
#include <iostream>
#include <map>
#include <stdexcept>
#include <thread>

#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#endif

using namespace xspeak;
using namespace std::chrono_literals;

namespace {
void require(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}

template<class Predicate> void wait_for(Predicate done, const char* message, std::chrono::milliseconds timeout = 8s) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (!done()) {
        require(std::chrono::steady_clock::now() < deadline, message);
        std::this_thread::sleep_for(3ms);
    }
}

std::string bytes(std::uint64_t value, unsigned count) {
    std::string result(count, '\0');
    for (unsigned i = 0; i < count; ++i) result[i] = static_cast<char>((value >> (8 * i)) & 0xff);
    return result;
}

void send(const std::string& frame) {
    std::cout << bytes(frame.size(), 4) << frame << std::flush;
}

void reply(const Json& message) { send("J" + message.dump()); }

Json read_json(const fs::path& path) {
    std::ifstream file(path, std::ios::binary);
    auto value = Json::parse(file, nullptr, false);
    return value.is_object() ? value : Json::object();
}

// The test executable also serves as the helper when launched with no arguments.
void helper(const fs::path& root) {
#ifdef _WIN32
    _setmode(_fileno(stdin), _O_BINARY);
    _setmode(_fileno(stdout), _O_BINARY);
#endif
    const std::string mode = read_json(root / "mode.json").at("mode");
    const bool first = !fs::exists(root / "launched");
    std::ofstream(root / "launched", std::ios::app) << "1";
    bool spoken = false;
    std::array<unsigned char, 4> header{};
    while (std::cin.read(reinterpret_cast<char*>(header.data()), header.size())) {
        std::size_t length = 0;
        for (unsigned i = 0; i < header.size(); ++i) length |= std::size_t(header[i]) << (8 * i);
        require(length > 1 && length <= 128 * 1024, "Invalid command frame");
        std::string frame(length, '\0');
        require(bool(std::cin.read(frame.data(), length)), "Incomplete command frame");
        const auto message = Json::parse(frame.begin() + 1, frame.end());
        const std::string type = message.at("type");
        if (type == "init") {
            reply({{"type", "ready"}, {"protocol", 2}, {"profile", read_json(root / "preferences.json")},
                   {"catalog", {{"models", Json::array({{{"id", "phonon-31m-en"}, {"available", true},
                                                         {"languages", Json::array({"en"})}}})},
                                {"voices", Json::array()}}}});
        } else if (type == "shutdown") {
            return;
        } else if (type == "cancel" && mode == "stalled") {
            std::ofstream(root / "saturation-cancel") << message.at("id");
        } else if (type == "profile") {
            if (first && mode == "lost-reply") return;
            if (first && mode == "bad-reply") {
                reply({{"type", "profile"}});
            } else {
                auto profile = message.at("profile");
                std::ofstream(root / "preferences.json") << profile;
                reply({{"type", "profile"}, {"profile", profile}});
            }
        } else if (type == "speak") {
            std::ofstream(root / "active") << "1";
            if (mode == "close" || (first && mode == "timeout-first")) continue;
            wait_for([&] { return fs::exists(root / "continue"); }, "Never released test helper");
            const auto id = bytes(message.at("id").get<std::uint64_t>(), 8);
            if (mode == "timeout-gap") {
                send("P" + id + bytes(0, 8) + std::string(1920 * 4, '\0'));
                continue;
            }
            const unsigned blocks = mode == "backlog" || mode == "stalled" ? 650u : spoken ? 1u : 751u;
            const std::string pcm(1920 * 4, '\0');
            for (unsigned block = 0; block < blocks; ++block)
                send("P" + id + bytes(block * 1920u, 8) + pcm);
            if (mode == "stalled" && spoken) continue;
            reply({{"type", "done"}, {"id", message.at("id")}, {"status", "ok"}, {"loaded_model", "phonon-31m-en"}});
            if (spoken) std::ofstream(root / "second-sent") << "1";
            spoken = true;
        }
    }
}

struct Fixture {
    explicit Fixture(const fs::path& binary, const std::string& mode)
        : root(fs::temp_directory_path() / ("xspeak-faults-" + std::to_string(
              std::chrono::steady_clock::now().time_since_epoch().count()))),
          engine(root / binary.filename()), prefs(root / "preferences.json") {
        require(fs::create_directory(root), "Cannot create fixture folder");
        fs::copy_file(binary, engine);
        std::ofstream(root / "mode.json") << Json{{"mode", mode}};
        std::ofstream(prefs) << Json{{"radio_profile", "sera"}};
    }
    ~Fixture() {
        std::error_code error;
        fs::remove_all(root, error);
    }
    fs::path root, engine, prefs;

    std::string saved_profile() const { return read_json(prefs).value("radio_profile", ""); }
};

const Json options = {{"model", "phonon-31m-en"}};
const Json faa = {{"radio_profile", "faa"}};

void check_saved(Fixture& fixture, Service& service) {
    auto pending = fixture.prefs;
    pending += ".pending";
    wait_for([&] { return fixture.saved_profile() == "faa" && !fs::exists(pending); },
        "Pending profile did not reach the preferences file");
    require(service.ready() && service.profile() == faa && service.preferences_error().empty(),
        "Service did not acknowledge the recovered profile");
}

void check_profile(const fs::path& binary, const char* mode) {
    Fixture fixture(binary, mode);
    Service service(fixture.engine, fixture.root, fixture.prefs);
    wait_for([&] { return service.ready(); }, "Fixture never started");
    service.save_profile(faa);
    check_saved(fixture, service);
    require(fs::file_size(fixture.root / "launched") == 2, "Failed profile reply did not restart the helper once");
}

void check_close(const fs::path& binary) {
    Fixture fixture(binary, "close");
    {
        Service service(fixture.engine, fixture.root, fixture.prefs);
        wait_for([&] { return service.ready(); }, "Fixture never started");
        std::uint64_t id = 0;
        require(service.submit(1, "Hold.", options, XSPEAK_STREAM, id) == XSPEAK_OK, "Could not start the fixture request");
        wait_for([&] { return fs::exists(fixture.root / "active"); }, "Fixture request did not start");
        service.save_profile(faa);
    }
    require(fixture.saved_profile() == "sera", "Test did not close with a pending write");
    Service restored(fixture.engine, fixture.root, fixture.prefs, Service::default_idle_timeout,
                     Json::object(), EngineMode::Disabled);
    require(restored.set_engine_mode(EngineMode::Enabled), "Pending profile prevented engine activation");
    wait_for([&] { return restored.ready(); }, "Fixture did not reopen");
    require(restored.profile() == faa, "Reopened service exposed the old profile");
    check_saved(fixture, restored);
}

void check_synthesis_timeout(const fs::path& binary, bool with_audio, std::uint32_t delivery) {
    Fixture fixture(binary, with_audio ? "timeout-gap" : "timeout-first");
    Service service(fixture.engine, fixture.root, fixture.prefs);
    service.set_synthesis_timeouts(with_audio ? SynthesisTimeouts{10, 1} : SynthesisTimeouts{1, 10});
    wait_for([&] { return service.ready(); }, "Timeout fixture never started");
    std::uint64_t current = 0, queued = 0;
    require(service.submit(1, "Active.", options, delivery, current) == XSPEAK_OK, "Could not submit timeout probe");
    wait_for([&] { return fs::exists(fixture.root / "active"); }, "Timeout probe did not start");
    require(service.submit(2, "Queued.", options, delivery, queued) == XSPEAK_OK, "Could not queue timeout probe");

    service.set_synthesis_timeouts({60, 60});
    if (with_audio) std::ofstream(fixture.root / "continue") << "1";

    std::map<std::uint64_t, unsigned> statuses;
    unsigned audio_blocks = 0;
    wait_for([&] {
        for (const auto& event : service.drain()) {
            if (event.kind == XSPEAK_DONE) statuses[event.id] = event.status;
            if (event.kind == XSPEAK_AUDIO) ++audio_blocks;
        }
        return statuses.size() == 2;
    }, "The active request did not keep its original synthesis deadline", 2500ms);
    require(statuses.at(current) == XSPEAK_TIMEOUT && statuses.at(queued) == XSPEAK_ENGINE_LOST,
        "Synthesis timeout returned incorrect statuses");
    require(audio_blocks == (with_audio && delivery == XSPEAK_STREAM ? 1u : 0u),
        "Timed-out request delivered the wrong number of audio blocks");
    wait_for([&] { return service.ready(); }, "Helper did not recover after a synthesis timeout");
    require(fs::file_size(fixture.root / "launched") == 2, "Expected one helper restart after the synthesis timeout");
}

void check_audio_limit(const fs::path& binary, const std::string& mode) {
    Fixture fixture(binary, mode);
    const bool backlog = mode != "length";
    const bool stalled = mode == "stalled";
    Service service(fixture.engine, fixture.root, fixture.prefs);
    wait_for([&] { return service.ready(); }, "Fixture never started");
    std::uint64_t id = 0;
    require(service.submit(1, "First.", options, XSPEAK_STREAM, id) == XSPEAK_OK, "Could not start the fixture request");
    wait_for([&] { return fs::exists(fixture.root / "active"); }, "Fixture request did not start");
    std::uint64_t second = 0;
    require(service.submit(2, "Second.", options, XSPEAK_STREAM, second) == XSPEAK_OK, "Could not queue the second request");
    if (backlog)
        require(service.submit(3, "Third.", options, XSPEAK_STREAM, id) == XSPEAK_OK, "Could not queue the third request");
    std::ofstream(fixture.root / "continue") << "1";
    if (stalled) {
        wait_for([&] { return fs::exists(fixture.root / "saturation-cancel"); }, "Saturation did not cancel the stalled request");
        require(service.cancel(2, second) == XSPEAK_OK, "Could not cancel the saturated request explicitly");
    } else if (backlog) {
        // Saturate the event queue before reading it, then allow the next request to start.
        wait_for([&] { return fs::exists(fixture.root / "second-sent"); }, "Fixture did not send the second stream");
        require(service.submit(4, "Backpressure probe.", options, XSPEAK_STREAM, id) == XSPEAK_BUSY,
            "The test event queue did not reach its limit");
    }
    std::map<int, unsigned> statuses;
    wait_for([&] {
        for (const auto& event : service.drain()) {
            if (event.kind == XSPEAK_DONE && event.client <= 3) statuses[event.client] = event.status;
        }
        return statuses.size() == (backlog ? 3u : 2u);
    }, "The fixture requests did not terminate");
    if (stalled) {
        require(statuses[2] == XSPEAK_CANCELLED, "Cancellation was reported as an output limit after the timeout");
        require(statuses[1] == XSPEAK_OK && statuses[3] == XSPEAK_ENGINE_LOST, "Incorrect statuses after cancellation timeout");
        wait_for([&] { return service.ready(); }, "Helper did not recover after the cancellation timeout");
        require(fs::file_size(fixture.root / "launched") == 2, "Expected one helper restart after the cancellation timeout");
        return;
    }
    require(statuses[1] == (backlog ? XSPEAK_OK : XSPEAK_OUTPUT_LIMIT) &&
        statuses[2] == (backlog ? XSPEAK_OUTPUT_LIMIT : XSPEAK_OK) && (!backlog || statuses[3] == XSPEAK_OK),
        "An audio limit affected an unrelated request");
    require(service.ready() && fs::file_size(fixture.root / "launched") == 1, "Audio limit restarted the helper");
}
}

int main(int argc, char** argv) {
    try {
        const auto binary = fs::absolute(fs::u8path(argv[0]));
        if (argc == 1) {
            helper(binary.parent_path());
            return 0;
        }
        check_profile(binary, "lost-reply");
        check_profile(binary, "bad-reply");
        check_close(binary);
        check_audio_limit(binary, "length");
        check_audio_limit(binary, "backlog");
        check_audio_limit(binary, "stalled");
        check_synthesis_timeout(binary, false, XSPEAK_STREAM);
        check_synthesis_timeout(binary, true, XSPEAK_STREAM);
        check_synthesis_timeout(binary, true, XSPEAK_COMPLETE);
        std::cout << "Profile recovery, malformed replies, audio backpressure and synthesis timeouts passed\n";
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
