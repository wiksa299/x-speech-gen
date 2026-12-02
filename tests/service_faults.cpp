#include "speech_profile.hpp"
#include "folder_picker.hpp"
#include "preference_writer.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <fstream>
#include <future>
#include <iostream>
#include <map>
#include <stdexcept>
#include <thread>

#ifdef _WIN32
#include "clipboard.hpp"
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
    std::string active_root, candidate_root;
    const auto model = [](const char* id) {
        return Json{{"id", id}, {"available", true}, {"format", "q8"}, {"languages", Json::array({"en"})}};
    };
    Json catalog{{"models", Json::array({model("phonon-31m-en"), model("phonon-40m-en")})},
                       {"voices", Json::array()}};
    bool spoken = false, primary = false;
    std::array<unsigned char, 4> header{};
    while (std::cin.read(reinterpret_cast<char*>(header.data()), header.size())) {
        std::size_t length = 0;
        for (unsigned i = 0; i < header.size(); ++i) length |= std::size_t(header[i]) << (8 * i);
        require(length > 1 && length <= 128 * 1024, "Invalid command frame");
        std::string frame(length, '\0');
        require(bool(std::cin.read(frame.data(), length)), "Incomplete command frame");
        const auto message = Json::parse(frame.begin() + 1, frame.end());
        const std::string type = message.at("type");
        if (type == "pick_folder") {
            require(message.at("protocol") == 1, "Folder picker used the wrong protocol");
            std::ofstream(root / "picker-open") << "1";
            wait_for([&] { return fs::exists(root / "picker-release"); }, "Folder picker was not released");
            reply({{"type", "folder_pick"}, {"path", (root / "new-models").u8string()}});
            return;
        }
#ifdef _WIN32
        if (type == "clipboard") {
            require(message.at("protocol") == 1, "Clipboard helper used the wrong protocol");
            if (mode == "clipboard-stalled") {
                std::ofstream(root / "clipboard-started") << "1";
                std::this_thread::sleep_for(8s);
            } else {
                if (!message.contains("text")) {
                    reply({{"type", "clipboard"}, {"text", "first "}});
                    reply({{"type", "clipboard"}, {"text", "second"}});
                }
                reply({{"type", "clipboard"}, {"ok", true}});
            }
            return;
        }
#endif
        if (type == "init") {
            require(!message.contains("preferences"), "Helper was given a preferences file");
            primary = !message.contains("active_root");
            active_root = message.value("active_root", message.at("root").get<std::string>());
            if (mode == "independent" && primary && fs::exists(root / "primary-stopped"))
                wait_for([&] { return fs::exists(root / "recover-primary"); }, "Primary left offline for the test", 18s);
            if (mode == "catalog-path" || mode == "catalog-content") {
                if (primary && fs::exists(root / "primary-stopped"))
                    wait_for([&] { return fs::exists(root / "recover-primary"); }, "Recovery not released");
                if (primary && mode == "catalog-path" && fs::exists(root / "recover-primary"))
                    active_root = (root / "B").u8string();
                if (mode == "catalog-content" && fs::exists(root / "recover-primary"))
                    catalog["models"].at(0)["available"] = false;
            }
            if (mode == "voice-availability") {
                catalog["models"].at(1)["languages"] = {"en", "fr", "es"};
                catalog["voices"].push_back({{"voice_id", "spanish"}, {"language", "es"}});
            }
            reply({{"type", "ready"}, {"protocol", mode == "old-protocol" ? 4 : 1},
                   {"model_root", active_root}, {"catalog", catalog}});
            if (mode == "write-closed" && first) {
                std::fclose(stdin);
                std::ofstream(root / "input-closed") << "1";
                std::this_thread::sleep_for(6s);
                return;
            }
        } else if (type == "shutdown") {
            return;
        } else if (type == "cancel" && mode == "cancel-eof" && first) {
            return;
        } else if (type == "cancel" && mode == "stalled") {
            std::ofstream(root / "saturation-cancel") << message.at("id");
        } else if (type == "models") {
            candidate_root = message.at("root").get<std::string>();
            reply({{"type", "models"}, {"model_root", candidate_root}, {"catalog", catalog}});
            std::ofstream(root / "folder-validated") << candidate_root;
        } else if (type == "finish_models") {
            if (message.at("activate") == true) {
                require(read_json(root / "preferences.json").value("model_root", "") == candidate_root,
                    "The helper was asked to activate an unsaved folder");
                active_root = candidate_root;
                if (mode == "folder-crash" && first) return;
            } else {
                std::ofstream(root / "folder-discarded") << "1";
            }
            reply({{"type", "models_finished"}});
        } else if (type == "speak") {
            std::ofstream(root / "active") << "1";
            if (mode == "close" || (first && mode == "timeout-first")) continue;
            wait_for([&] { return fs::exists(root / "continue"); }, "Never released test helper");
            const auto id = bytes(message.at("id").get<std::uint64_t>(), 8);
            if (first && (mode == "done-eof" || mode == "truncated" || mode == "eof" || mode == "cancel-eof")) {
                if (mode == "cancel-eof") continue;
                send("P" + id + bytes(0, 8) + std::string(1920 * 4, '\0'));
                if (mode == "done-eof")
                    reply({{"type", "done"}, {"id", message.at("id")}, {"status", "ok"}, {"loaded_model", "phonon-31m-en"}});
                if (mode == "truncated") std::cout << bytes(32, 4) << "J{" << std::flush;
                return;
            }
            if (primary && message.at("text") == "Fail.") {
                std::ofstream(root / "primary-stopped") << "1";
                return;
            }
            if (mode == "catalog-path" || mode == "catalog-content") {
                if (message.at("text") == "Hold.") {
                    std::ofstream(root / "secondary-active") << "1";
                    wait_for([&] { return fs::exists(root / "finish-active"); }, "Secondary not released");
                } else {
                    std::ofstream(root / "secondary-used") << active_root;
                }
            }
            if (mode == "reported-limit" || mode == "independent" || mode == "catalog-path" || mode == "catalog-content") {
                send("P" + id + bytes(0, 8) + std::string(1920 * 4, '\0'));
                reply({{"type", "done"}, {"id", message.at("id")},
                       {"status", mode == "reported-limit" ? "output_limit" : "ok"},
                       {"loaded_model", message.at("options").at("model")}});
                continue;
            }
            if (mode == "timeout-gap") {
                send("P" + id + bytes(0, 8) + std::string(1920 * 4, '\0'));
                continue;
            }
            if (mode == "burst") {
                for (unsigned block = 0; block < (primary ? 750u : 30u); ++block)
                    send("P" + id + bytes(block * 1920u, 8) + std::string(1920 * 4, '\0'));
                reply({{"type", "done"}, {"id", message.at("id")}, {"status", "ok"},
                       {"loaded_model", message.at("options").at("model")}});
                std::ofstream(root / (primary ? "primary-sent" : "secondary-sent")) << "1";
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
    require(service.profile() == faa && service.preferences_error().empty(),
        "Service did not acknowledge the recovered profile");
}

#ifdef _WIN32
void check_clipboard_process(const fs::path& binary) {
    std::atomic_bool stop{false};
    Fixture clipboard(binary, "clipboard");
    require(copy_clipboard_text(clipboard.engine, stop, "Copied text"), "Clipboard copy failed");
    require(paste_clipboard_text(clipboard.engine, stop) == "first second", "Clipboard reply lost a text block");

    Fixture stalled(binary, "clipboard-stalled");
    auto paste = std::async(std::launch::async, [&] { return paste_clipboard_text(stalled.engine, stop); });
    wait_for([&] { return fs::exists(stalled.root / "clipboard-started"); }, "Clipboard process did not start");
    stop.store(true, std::memory_order_relaxed);
    require(paste.wait_for(500ms) == std::future_status::ready && !paste.get(),
        "Cancelling paste waited for the blocked clipboard process");
}
#endif

void check_profile_replay(const fs::path& binary) {
    Fixture fixture(binary, "close");
    auto pending = fixture.prefs;
    pending += ".pending";
    std::ofstream(pending) << faa;
    Service restored(fixture.engine, fixture.root, fixture.prefs, Service::default_idle_timeout,
                     Json::object(), EngineMode::Disabled);
    check_saved(fixture, restored);
    require(!fs::exists(fixture.root / "launched"), "Replaying the profile launched a disabled engine");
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
    require(fixture.saved_profile() == "faa", "Closing while the engine was busy lost the edit");
}

void check_preferences_while_busy(const fs::path& binary) {
    Fixture fixture(binary, "independent");
    auto writer = std::make_shared<PreferenceWriter>();
    Service service(fixture.engine, fixture.root, fixture.prefs, Service::default_idle_timeout,
                    Json::object(), EngineMode::Enabled, {2}, writer);
    std::ofstream(fixture.root / "continue") << "1";
    wait_for([&] { return service.ready(); }, "Persistence fixture never started");
    std::promise<void> entered, release;
    const auto unblock = release.get_future().share();
    writer->write(fixture.root / "unrelated.json", Json::object(), [&](bool) {
        entered.set_value();
        unblock.wait_for(3s);
    });
    require(entered.get_future().wait_for(2s) == std::future_status::ready, "Persistence worker never entered fixture");
    service.save_profile(faa);
    require(service.profile() == faa, "Pending edit is missing from the session");
    std::uint64_t id = 0;
    require(service.submit(1, "Continue speaking.", options, XSPEAK_COMPLETE, id) == XSPEAK_OK,
        "Synthesis was blocked by pending storage");
    wait_for([&] {
        const auto events = service.drain();
        return std::any_of(events.begin(), events.end(), [&](const auto& event) {
            return event.id == id && event.kind == XSPEAK_DONE && event.status == XSPEAK_OK;
        });
    }, "Synthesis stopped while persistence was busy", 2s);
    require(fixture.saved_profile() == "sera", "Profile was committed before its journal was written");
    release.set_value();
    check_saved(fixture, service);
}

void check_folder_commit(const fs::path& binary) {
    Fixture fixture(binary, "folder");
    auto writer = std::make_shared<PreferenceWriter>();
    Service service(fixture.engine, fixture.root, fixture.prefs, Service::default_idle_timeout,
                    Json::object(), EngineMode::Enabled, {2}, writer);
    wait_for([&] { return service.ready(); }, "Folder fixture never started");
    std::promise<void> entered, release;
    const auto unblock = release.get_future().share();
    writer->write(fixture.root / "unrelated.json", Json::object(), [&](bool) {
        entered.set_value();
        unblock.wait_for(5s);
    });
    require(entered.get_future().wait_for(2s) == std::future_status::ready, "Persistence worker never entered fixture");
    const auto requested = fixture.root / "new-models";
    service.save_profile({{"radio_profile", "sera"}, {"temperature", 0.4}});
    require(service.configure_models(ModelsAction::Apply, requested.u8string()) == XSPEAK_OK, "Folder change was rejected");
    wait_for([&] { return fs::exists(fixture.root / "folder-validated"); }, "Folder validation was not completed", 2s);
    require(service.models_folder().path == fixture.root.u8string() && service.models_folder().pending &&
        !read_json(fixture.prefs).contains("model_root"), "An unsaved folder became active");
    service.save_profile({{"radio_profile", "faa"}, {"temperature", 0.5}});
    release.set_value();
    wait_for([&] { return !service.models_folder().pending; }, "Folder activation was not completed");
    writer->flush();
    const auto saved = read_json(fixture.prefs);
    require(service.models_folder().path == requested.u8string() &&
        saved == Json{{"model_root", requested.u8string()}, {"radio_profile", "faa"}, {"temperature", 0.5}},
        "The folder and the latest profile were not committed together");
}

void check_folder_write_error(const fs::path& binary) {
    Fixture fixture(binary, "folder");
    Service service(fixture.engine, fixture.root, fixture.prefs);
    wait_for([&] { return service.ready(); }, "Folder error fixture never started");
    const auto prior = service.catalog_revision();
    fs::rename(fixture.prefs, fixture.root / "original.json");
    fs::create_directory(fixture.prefs);
    std::ofstream(fixture.prefs / "block") << "Keep the destination unwritable for rename";
    require(service.configure_models(ModelsAction::Apply, (fixture.root / "new-models").u8string()) == XSPEAK_OK,
        "Folder error probe was rejected");
    wait_for([&] { return !service.models_folder().pending; }, "Folder error probe did not finish");
    require(service.models_folder().path == fixture.root.u8string() && service.catalog_revision() == prior &&
        !service.models_folder().error.empty() && !service.preferences_error().empty() &&
        !service.profile().contains("model_root") && fs::exists(fixture.root / "folder-discarded"),
        "An unwritable destination replaced the working folder");
}

void check_folder_restart(const fs::path& binary) {
    Fixture fixture(binary, "folder-crash");
    const auto requested = (fixture.root / "new-models").u8string();
    {
        Service service(fixture.engine, fixture.root, fixture.prefs);
        wait_for([&] { return service.ready(); }, "Folder restart fixture never started");
        require(service.configure_models(ModelsAction::Apply, requested) == XSPEAK_OK, "Folder restart probe was rejected");
        wait_for([&] { return service.ready() && service.models_folder().path == requested; },
            "Reconnect did not restore the committed folder after losing the activation reply");
        require(fs::file_size(fixture.root / "launched") == 2, "Fixture did not reconnect");
    }
    Service restored(fixture.engine, fixture.root, fixture.prefs);
    wait_for([&] { return restored.ready(); }, "New service did not start");
    require(restored.models_folder().path == requested && restored.profile().value("radio_profile", "") == "sera",
        "Reopening lost the folder or profile");
}

void check_folder_picker(const fs::path& binary) {
    Fixture fixture(binary, "independent");
    Service service(fixture.engine, fixture.root, fixture.prefs);
    FolderPicker picker(fixture.engine);
    std::ofstream(fixture.root / "continue") << "1";
    wait_for([&] { return service.ready(); }, "Picker fixture did not start");
    require(picker.open(Json::object()) && !picker.open(Json::object()), "More than one picker was allowed");
    wait_for([&] { return fs::exists(fixture.root / "picker-open"); }, "Picker helper did not appear");
    std::uint64_t id = 0;
    require(service.submit(1, "Speak with the picker open.", options, XSPEAK_COMPLETE, id) == XSPEAK_OK,
        "An open picker prevented synthesis");
    wait_for([&] {
        const auto events = service.drain();
        return std::any_of(events.begin(), events.end(), [&](const Event& event) {
            return event.id == id && event.kind == XSPEAK_DONE && event.status == XSPEAK_OK;
        });
    }, "The picker interrupted synthesis");
    require(picker.pending() && !service.models_folder().pending, "Picker became a models transaction");
    std::ofstream(fixture.root / "picker-release") << "1";
    std::optional<FolderPicker::Selection> selection;
    wait_for([&] { selection = picker.take(); return selection.has_value(); }, "Picker returned no result");
    require(selection->error.empty() && selection->path == (fixture.root / "new-models").u8string() &&
        service.models_folder().path == fixture.root.u8string(), "Browsing activated a folder before Apply");
    require(service.configure_models(ModelsAction::Apply, selection->path) == XSPEAK_OK, "Selected folder could not be applied");
    wait_for([&] { return !service.models_folder().pending; }, "Apply did not complete");
    require(service.models_folder().path == selection->path, "Apply did not activate the selected folder");
}

void check_profile_storage_error(const fs::path& binary) {
    Fixture fixture(binary, "independent");
    auto pending = fixture.prefs;
    pending += ".pending";
    Service service(fixture.engine, fixture.root, fixture.prefs);
    wait_for([&] { return service.ready(); }, "Storage error fixture never started");
    fs::create_directory(pending);
    service.save_profile(faa);
    wait_for([&] { return !service.preferences_error().empty(); }, "Journal failure was not reported");
    require(fixture.saved_profile() == "sera", "An unjournaled edit was committed");
    fs::remove(pending);
    service.save_profile(faa);
    check_saved(fixture, service);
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
void check_reported_limit(const fs::path& binary, std::uint32_t delivery) {
    Fixture fixture(binary, "reported-limit");
    std::ofstream(fixture.root / "continue") << "1";
    Service service(fixture.engine, fixture.root);
    wait_for([&] { return service.ready(); }, "Limit fixture never started");
    std::uint64_t id = 0;
    require(service.submit(1, "Limit.", options, delivery, id) == XSPEAK_OK, "Could not send limit probe");
    bool done = false;
    unsigned audio = 0;
    wait_for([&] {
        for (const auto& event : service.drain()) {
            require(event.id == id, "Wrong request reached the client");
            if (event.kind == XSPEAK_AUDIO) ++audio;
            if (event.kind == XSPEAK_DONE) {
                require(event.status == XSPEAK_OUTPUT_LIMIT, "Helper duration limit returned the wrong status");
                done = true;
            }
        }
        return done;
    }, "Helper duration limit did not finish the request");
    require(audio == (delivery == XSPEAK_STREAM ? 1u : 0u), "Partial audio was delivered in complete mode");
    require(service.ready() && fs::file_size(fixture.root / "launched") == 1, "Duration limit restarted the helper");
}

void check_channel_end(const fs::path& binary, const std::string& mode, unsigned expected) {
    Fixture fixture(binary, mode);
    std::ofstream(fixture.root / "continue") << "1";
    Service service(fixture.engine, fixture.root);
    wait_for([&] { return service.ready(); }, "Channel fixture never started");
    std::uint64_t id = 0;
    require(service.submit(1, "Closing helper.", options, XSPEAK_COMPLETE, id) == XSPEAK_OK, "Could not start channel probe");
    if (mode == "cancel-eof") {
        wait_for([&] { return fs::exists(fixture.root / "active"); }, "Cancellation probe did not start");
        require(service.cancel(1, id) == XSPEAK_OK, "Cancellation was not accepted");
    }
    unsigned terminal = 0, audio = 0;
    const auto consume = [&] {
        for (const auto& event : service.drain()) {
            require(event.id == id, "Unexpected channel probe event");
            if (event.kind == XSPEAK_AUDIO) {
                require(!terminal && event.samples.size() == 1920, "Audio did not precede its terminal event");
                ++audio;
            }
            if (event.kind == XSPEAK_DONE) {
                require(event.status == expected && !terminal, "Channel closed with an incorrect or duplicate terminal status");
                ++terminal;
            }
        }
    };
    wait_for([&] { consume(); return terminal == 1; }, "Channel closure did not terminate the request");
    wait_for([&] {
        consume();
        return fs::file_size(fixture.root / "launched") == 2 && service.ready();
    }, "Helper did not reconnect after its channel closed");
    require(audio == (expected == XSPEAK_OK ? 1u : 0u), "Unexpected partial audio in complete mode");
}

void check_closed_input(const fs::path& binary) {
    Fixture fixture(binary, "write-closed");
    Service service(fixture.engine, fixture.root);
    wait_for([&] { return service.ready() && fs::exists(fixture.root / "input-closed"); },
        "The helper did not close its input while keeping its output open");
    service.set_ui_strings({{"error.preferences", "Storage failure"}});
    wait_for([&] { return service.engine_status().failure == EngineFailure::Connection; },
        "A broken write channel left the engine ready", 2s);
    wait_for([&] { return service.ready(); }, "The helper did not recover from a broken write channel");
}

void check_protocol(const fs::path& binary) {
    Fixture fixture(binary, "old-protocol");
    Service service(fixture.engine, fixture.root);
    wait_for([&] { return service.engine_status().failure == EngineFailure::Connection; },
        "An incompatible private protocol was accepted");
    std::uint64_t id = 0;
    require(service.submit(1, "Never sent.", options, XSPEAK_STREAM, id) == XSPEAK_UNAVAILABLE && id == 0,
        "An incompatible helper accepted a request");
}

Json public_catalog(EnginePool& pool, const Json& defaults = Json::object()) {
    XSpeakRequest request{};
    request.version = XSPEAK_ABI_VERSION;
    request.struct_size = sizeof(request);
    request.operation = XSPEAK_GET_CAPABILITIES;
    require(pool.request(3, request, defaults) == XSPEAK_OUTPUT_LIMIT && request.result_bytes > 0,
        "Capability size probe failed");
    std::string bytes(request.result_bytes, '\0');
    request.result = bytes.data();
    request.result_capacity = request.result_bytes;
    require(pool.request(3, request, defaults) == XSPEAK_OK, "Could not read capabilities through ABI v1");
    return Json::parse(bytes.c_str());
}

void check_voice_availability(const fs::path& binary) {
    Fixture fixture(binary, "voice-availability");
    EnginePool pool(fixture.engine, fixture.root, fixture.prefs, Json::object(), EngineMode::Enabled, {1}, 1);
    wait_for([&] { return pool.ready(); }, "Voice fixture did not start");
    auto speak = XSpeakRequest{};
    speak.version = XSPEAK_ABI_VERSION;
    speak.struct_size = sizeof(speak);
    speak.operation = XSPEAK_SPEAK;
    speak.text = {"Test.", 5};
    speak.language = {"fr", 2};
    require(pool.request(3, speak, Json::object()) == XSPEAK_INCOMPATIBLE && speak.request_id == 0,
        "An unavailable language was admitted");
    const auto capabilities = public_catalog(pool, {{"language", "fr"}});
    require(capabilities.at("default_model_ready") == true && capabilities.at("default_speech_ready") == false &&
        capabilities.at("models").at(1).at("available_languages") == Json::array({"en", "es"}),
        "Capabilities did not distinguish installed voices");
    speak.language = {"es", 2};
    require(pool.request(3, speak, Json::object()) == XSPEAK_OK && speak.request_id != 0,
        "An installed language was rejected");
}

void check_independent_routing(const fs::path& binary) {
    Fixture fixture(binary, "independent");
    std::ofstream(fixture.root / "continue") << "1";
    EnginePool pool(fixture.engine, fixture.root, fixture.prefs, Json::object(), EngineMode::Enabled, {2}, 1);
    pool.set_model_policy({"phonon-40m-en", "q8", true, std::nullopt});
    wait_for([&] { return pool.ready(); }, "Primary fixture never started");

    const Json defaults{{"radio_profile", "faa"}, {"language", "es"}, {"voice", "selected"},
                        {"temperature", 0.5}, {"seed", 123u}, {"duration_delta", -0.25},
                        {"max_tokens_per_chunk", 80}, {"gain_db", -6}};
    const auto catalog = public_catalog(pool, defaults);
    require(catalog.at("default_radio_profile") == "faa" && catalog.at("default_language") == "es" &&
        catalog.at("default_voice") == "selected" && catalog.at("default_model_ready") == true,
        "Capabilities did not report the current provider defaults");
    require(catalog.at("default_speech_ready") == false &&
        catalog.at("models").at(0).at("available_languages") == Json::array({"en"}),
        "Capabilities advertised a default language without an installed voice");
    require(catalog.at("synthesis_defaults") == Json{{"temperature", 0.5}, {"seed", 123u}, {"guidance", 1.0},
        {"duration_delta", -0.25}, {"max_tokens_per_chunk", 80}, {"gain_db", -6}},
        "Capabilities did not report all synthesis defaults");
    require(public_catalog(pool, {{"radio_profile", "sera"}}).at("default_radio_profile") == "sera",
        "Capabilities did not reflect a changed default radio profile");
    pool.set_model_policy({"missing", "q8", true, std::nullopt});
    require(public_catalog(pool).at("default_model_ready") == false, "A missing default model was advertised as ready");
    pool.set_model_policy({"phonon-40m-en", "q8", true, std::nullopt});

    std::map<std::uint64_t, unsigned> terminals;
    const auto drain = [&] {
        for (const auto& event : pool.drain()) {
            if (event.kind == XSPEAK_DONE)
                require(terminals.emplace(event.id, event.status).second, "Duplicate terminal event");
        }
    };
    std::uint64_t warm = 0, fail = 0, secondary = 0, queued_primary = 0;
    require(pool.submit(1, "Warm up.", options, XSPEAK_STREAM, warm) == XSPEAK_OK, "Could not warm the secondary helper");
    wait_for([&] { drain(); return terminals.count(warm); }, "Secondary fixture did not warm up");
    require(terminals.at(warm) == XSPEAK_OK, "Secondary warm-up failed");

    require(pool.submit(2, "Fail.", Json::object(), XSPEAK_STREAM, fail) == XSPEAK_OK &&
        pool.submit(3, "Continue on secondary.", options, XSPEAK_COMPLETE, secondary) == XSPEAK_OK &&
        pool.submit(4, "Queued for primary.", Json::object(), XSPEAK_STREAM, queued_primary) == XSPEAK_OK,
        "Could not queue routing probes");
    wait_for([&] { drain(); return terminals.size() == 4; }, "The primary outage blocked the secondary queue");
    require(!pool.ready() && terminals.at(secondary) == XSPEAK_OK && terminals.at(fail) == XSPEAK_ENGINE_LOST &&
        terminals.at(queued_primary) == XSPEAK_ENGINE_LOST, "Requests received incorrect statuses after a primary outage");
    XSpeakRequest status{};
    status.version = XSPEAK_ABI_VERSION;
    status.struct_size = sizeof(status);
    status.operation = XSPEAK_GET_STATUS;
    require(pool.request(3, status, Json::object()) == XSPEAK_OK && status.ready,
        "A healthy secondary was not advertised while the primary was down");
    require(public_catalog(pool).at("default_model_ready") == false,
        "The one-synthesis fallback incorrectly advertised the default model");
    std::uint64_t fallback = 0, unavailable = 0;
    require(pool.submit(3, "New request for the auxiliary model.", options, XSPEAK_COMPLETE, fallback) == XSPEAK_OK &&
        pool.submit(4, "Requires primary.", Json::object(), XSPEAK_STREAM, unavailable) == XSPEAK_UNAVAILABLE,
        "The one-synthesis degraded routing policy was not applied");
    wait_for([&] { drain(); return terminals.count(fallback); }, "New auxiliary request was held until primary recovery");
    require(!pool.ready() && terminals.at(fallback) == XSPEAK_OK, "Primary recovery was required by the new auxiliary request");
    std::ofstream(fixture.root / "recover-primary") << "1";
    wait_for([&] { return pool.ready(); }, "Primary fixture did not recover");
}

void check_speech_profile_recovery() {
    const auto model = [](const char* id, const Json& languages) {
        return Json{{"id", id}, {"available", true}, {"format", "q8"}, {"languages", languages}};
    };
    const Json english{{"voice_id", "english"}, {"language", "en"}};
    const Json french{{"voice_id", "french"}, {"language", "fr"}};
    const Json fallback{{"models", Json::array({model("phonon-31m-en", Json::array({"en"}))})},
                        {"voices", Json::array({english})}};
    auto full = fallback;
    full["models"].push_back(model("phonon-40m-multilingual", Json::array({"en", "fr"})));
    full["voices"].push_back(french);

    SpeechProfile speech;
    speech.preferred = {"phonon-40m-multilingual", "fr", "french"};
    speech.refresh(fallback, "q8");
    require(speech.current.model == "phonon-31m-en" && speech.current.language == "en" &&
        speech.current.voice == "default", "A partial catalog did not select compatible defaults");
    speech.refresh(full, "q8");
    require(speech.current.values() == speech.preferred.values() && speech.current.voice == "french",
        "Restored catalog did not recover the selected voice");
    auto missing_voice = full;
    missing_voice["voices"] = Json::array({english});
    speech.refresh(missing_voice, "q8");
    require(speech.current.model == speech.preferred.model && speech.current.language == "en" &&
        speech.current.voice == "default", "A language with no installed voice did not fall back to English");
    speech.refresh(full, "q8");
    require(speech.current.voice == "french", "A temporarily missing voice was forgotten");
    speech.refresh(fallback, "q8");
    speech.current.voice = "english";
    require(speech.confirm(), "Explicit voice selection during fallback was ignored");
    speech.refresh(full, "q8");
    require(speech.current.model == "phonon-31m-en" && speech.current.language == "en" &&
        speech.current.voice == "english", "Reconnection undid the explicit voice change");
}

void check_catalog_recovery(const fs::path& binary, bool same_path) {
    Fixture fixture(binary, same_path ? "catalog-content" : "catalog-path");
    std::ofstream(fixture.root / "continue") << "1";
    EnginePool pool(fixture.engine, fixture.root, fixture.prefs, Json::object(), EngineMode::Enabled, {1}, 2);
    pool.set_model_policy({"phonon-40m-en", "q8", true, std::nullopt});
    wait_for([&] { return pool.ready(); }, "Primary did not start");
    std::map<std::uint64_t, unsigned> terminals;
    const auto drain = [&] {
        for (const auto& event : pool.drain())
            if (event.kind == XSPEAK_DONE)
                require(terminals.emplace(event.id, event.status).second, "Duplicate recovery result");
    };
    const auto submit = [&](const char* text, const Json& settings) {
        std::uint64_t id = 0;
        require(pool.submit(3, text, settings, XSPEAK_STREAM, id) == XSPEAK_OK, "Recovery request rejected");
        return id;
    };
    const auto active = submit("Hold.", options);
    wait_for([&] { drain(); return fs::exists(fixture.root / "secondary-active"); }, "No active secondary");
    const auto queued = submit("Next.", options);
    const auto failed = submit("Fail.", Json::object());
    wait_for([&] { drain(); return terminals.count(failed); }, "Primary did not fail");
    std::ofstream(fixture.root / "recover-primary") << "1";
    wait_for([&] { drain(); return pool.ready(); }, "Primary did not recover");
    std::ofstream(fixture.root / "finish-active") << "1";
    wait_for([&] { drain(); return terminals.size() == 3; }, "Recovery did not complete queued work");
    require(terminals.at(active) == XSPEAK_OK && terminals.at(failed) == XSPEAK_ENGINE_LOST,
        "Recovery interrupted the active secondary or hid the primary failure");
    const auto probe = fixture.root / "secondary-used";
    if (same_path) {
        require(terminals.at(queued) == XSPEAK_MODEL_UNAVAILABLE && !fs::exists(probe),
            "A removed model was sent to the old secondary");
    } else {
        std::ifstream file(probe);
        std::string path;
        std::getline(file, path);
        require(terminals.at(queued) == XSPEAK_OK && path == (fixture.root / "B").u8string(),
            "Queued work used the old model folder");
    }
}

void check_default_fallback(const fs::path& binary) {
    Fixture fixture(binary, "independent");
    std::ofstream(fixture.root / "continue") << "1";
    EnginePool pool(fixture.engine, fixture.root, fixture.prefs, Json::object(), EngineMode::Enabled, {1}, 2);
    pool.set_model_policy({"phonon-40m-en", "q8", true, std::nullopt});
    wait_for([&] { return pool.ready(); }, "Two-synthesis fixture did not start");
    auto render = [&](const char* text, const Json& settings, unsigned result) {
        std::uint64_t id = 0;
        require(pool.submit(3, text, settings, XSPEAK_COMPLETE, id) == XSPEAK_OK, "Fallback probe was rejected");
        wait_for([&] {
            const auto events = pool.drain();
            for (const auto& event : events) {
                if (event.id == id && event.kind == XSPEAK_DONE) {
                    require(event.status == result, "Wrong fallback status");
                    return true;
                }
            }
            return false;
        }, "Fallback probe did not finish");
    };
    render("Warm up.", options, XSPEAK_OK);
    render("Fail.", Json::object(), XSPEAK_ENGINE_LOST);
    require(!pool.ready(), "Fixture did not keep the primary unavailable");
    require(public_catalog(pool).at("default_model_ready") == true,
        "Capabilities omitted the default model fallback on the secondary");
    render("Continue with the default model.", Json::object(), XSPEAK_OK);
    require(!pool.ready(), "Default fallback depended on recovering the primary");
}

void check_burst_delivery(const fs::path& binary) {
    Fixture fixture(binary, "burst");
    std::ofstream(fixture.root / "continue") << "1";
    EnginePool pool(fixture.engine, fixture.root, fixture.prefs, Json::object(), EngineMode::Enabled, {1}, 2);
    pool.set_model_policy({"phonon-40m-en", "q8", true, std::nullopt});
    wait_for([&] { return pool.ready(); }, "Burst fixture never started");
    std::uint64_t primary = 0, secondary = 0;
    require(pool.submit(1, "Long stream.", Json::object(), XSPEAK_STREAM, primary) == XSPEAK_OK &&
        pool.submit(2, "Short stream.", options, XSPEAK_STREAM, secondary) == XSPEAK_OK, "Could not submit burst probes");
    wait_for([&] {
        pool.advance();
        return fs::exists(fixture.root / "primary-sent") && fs::exists(fixture.root / "secondary-sent");
    }, "Both bursts did not fill the delivery queues");

    std::map<std::uint64_t, std::size_t> offsets;
    std::map<std::uint64_t, unsigned> results;
    const auto first = pool.next_event();
    const auto other = pool.next_event();
    require(first && other && first->kind == XSPEAK_AUDIO && other->kind == XSPEAK_AUDIO &&
        first->id != other->id, "A burst starved another ready client");
    offsets[first->id] = first->samples.size();
    offsets[other->id] = other->samples.size();
    require(pool.cancel(2, secondary) == XSPEAK_OK, "Cancellation of a buffered stream was rejected");
    wait_for([&] {
        pool.advance();
        for (unsigned step = 0; step < 8; ++step) {
            const auto event = pool.next_event();
            if (!event) break;
            if (event->kind == XSPEAK_DONE) {
                require(results.emplace(event->id, event->status).second, "Burst returned two terminal results");
            } else {
                require(event->id == primary && offsets.at(primary) == event->offset && !results.count(primary),
                    "Burst had a gap, a duplicate or audio after cancellation");
                offsets[primary] += event->samples.size();
            }
        }
        return results.size() == 2;
    }, "The split delivery did not finish the two bursts");
    require(offsets.at(primary) == max_samples && offsets.at(secondary) == 1920 &&
        results.at(primary) == XSPEAK_OK && results.at(secondary) == XSPEAK_CANCELLED,
        "Unexpected delivery results after the burst");
}

}

int main(int argc, char** argv) {
    try {
        const auto binary = fs::absolute(fs::u8path(argv[0]));
        if (argc == 1) {
            helper(binary.parent_path());
            return 0;
        }
#ifdef _WIN32
        check_clipboard_process(binary);
#endif
        check_profile_replay(binary);
        check_close(binary);
        check_preferences_while_busy(binary);
        check_folder_commit(binary);
        check_folder_write_error(binary);
        check_folder_restart(binary);
        check_folder_picker(binary);
        check_profile_storage_error(binary);
        check_audio_limit(binary, "length");
        check_audio_limit(binary, "backlog");
        check_audio_limit(binary, "stalled");
        check_reported_limit(binary, XSPEAK_STREAM);
        check_reported_limit(binary, XSPEAK_COMPLETE);
        check_channel_end(binary, "done-eof", XSPEAK_OK);
        check_channel_end(binary, "eof", XSPEAK_ENGINE_LOST);
        check_channel_end(binary, "truncated", XSPEAK_ENGINE_LOST);
        check_channel_end(binary, "cancel-eof", XSPEAK_CANCELLED);
        check_closed_input(binary);
        check_protocol(binary);
        check_independent_routing(binary);
        check_voice_availability(binary);
        check_default_fallback(binary);
        check_speech_profile_recovery();
        check_catalog_recovery(binary, false);
        check_catalog_recovery(binary, true);
        check_burst_delivery(binary);
        check_synthesis_timeout(binary, false, XSPEAK_STREAM);
        check_synthesis_timeout(binary, true, XSPEAK_STREAM);
        check_synthesis_timeout(binary, true, XSPEAK_COMPLETE);
        std::cout << "Persistence, channel recovery, burst delivery and synthesis timeouts passed\n";
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
