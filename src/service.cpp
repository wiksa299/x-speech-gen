#include "service.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstddef>
#include <cstring>
#include <deque>
#include <fstream>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <thread>
#include <utility>

namespace xspeak {
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;

namespace {
constexpr int protocol_version = 2;
constexpr std::size_t max_events = 1024;
constexpr std::size_t max_profile_bytes = 16 * 1024;

Json read_pending_profile(const fs::path& path) {
    if (path.empty()) return {};
    std::ifstream file(path, std::ios::binary);
    if (!file) return {};
    char data[max_profile_bytes + 1];
    file.read(data, sizeof(data));
    if (!file.eof() || file.bad()) return {};
    auto value = Json::parse(data, data + file.gcount(), nullptr, false);
    return value.is_object() ? value : Json();
}

bool write_pending_profile(const fs::path& path, const Json& profile) {
    if (path.empty()) return true;
    const auto bytes = profile.dump();
    if (bytes.size() > max_profile_bytes) return false;
    auto temporary = path;
    temporary += ".part";
    std::ofstream file(temporary, std::ios::binary | std::ios::trunc);
    file << bytes;
    file.close();
    std::error_code error;
    if (file) {
        fs::rename(temporary, path, error);
        if (!error) return true;
    }
    fs::remove(temporary, error);
    return false;
}

bool valid_catalog(const Json& catalog) {
    if (!catalog.is_object()) return false;
    const auto models = catalog.find("models");
    const auto voices = catalog.find("voices");
    if (models == catalog.end() || voices == catalog.end() || !models->is_array() || !voices->is_array())
        return false;
    for (const auto& model : *models) {
        if (!model.is_object() || !model.value("id", Json()).is_string() ||
            !model.value("available", Json()).is_boolean() || !model.value("guidance", Json(false)).is_boolean())
            return false;
        const auto languages = model.find("languages");
        if (languages == model.end() || !languages->is_array() ||
            !std::all_of(languages->begin(), languages->end(), [](const Json& item) { return item.is_string(); }))
            return false;
    }
    for (const auto& voice : *voices) {
        if (!voice.is_object() || !voice.value("voice_id", Json()).is_string() ||
            !voice.value("language", Json()).is_string() || !voice.value("locale", Json("")).is_string() ||
            !voice.value("name", Json("")).is_string()) return false;
    }
    return true;
}

struct Job {
    int client;
    std::uint64_t id;
    std::uint32_t delivery;
    Json message;
    bool preview;
    Clock::time_point accepted;
    std::optional<Clock::time_point> started;

    Event terminal(std::uint32_t status, std::string detail = {}, Json stats = {}) const {
        const auto queue_ms = std::chrono::duration<double, std::milli>(
            started.value_or(Clock::now()) - accepted).count();
        return {client, id, preview ? preview_event : XSPEAK_DONE, status, 0, {},
                std::move(detail), std::move(stats), queue_ms};
    }
};

std::string bytes(XSpeakString string, unsigned limit) {
    if (string.bytes > limit || (string.bytes && !string.data)) throw std::invalid_argument("Invalid string");
    if (!string.bytes) return {};
    std::string value(string.data, string.bytes);
    if (value.find('\0') != std::string::npos) throw std::invalid_argument("Embedded NUL");
    return value;
}

Json request_options(const XSpeakRequest& request, Json result) {
    if (request.delivery > XSPEAK_STREAM ||
        request.options & ~63u || request.rule_count > XSPEAK_MAX_RULES ||
        request.annotation_count > XSPEAK_MAX_RULES ||
        (request.rule_count && !request.rules) || (request.annotation_count && !request.annotations)) {
        throw std::invalid_argument("Invalid options");
    }
    auto add_string = [&](const char* key, XSpeakString field, unsigned limit) {
        auto value = bytes(field, limit);
        if (!value.empty()) result[key] = std::move(value);
    };
    if (request.model.bytes || request.language.bytes) result.erase("voice");
    if (request.model.bytes) result.erase("language");
    if (request.voice.bytes && !request.language.bytes) result.erase("language");
    add_string("model", request.model, 48);
    add_string("language", request.language, 8);
    add_string("voice", request.voice, 48);
    switch (request.radio_profile) {
    case XSPEAK_DEFAULT_RADIO_PROFILE: break;
    case XSPEAK_SERA: result["radio_profile"] = "sera"; break;
    case XSPEAK_FAA: result["radio_profile"] = "faa"; break;
    default: throw std::invalid_argument("Invalid radio profile");
    }
    if (request.options & XSPEAK_SEED) result["seed"] = request.seed;
    auto add_number = [&](unsigned mask, const char* name, float value, float low, float high) {
        if (!(request.options & mask)) return;
        if (!std::isfinite(value) || value < low || value > high) throw std::invalid_argument("Invalid number");
        result[name] = value;
    };
    add_number(XSPEAK_TEMPERATURE, "temperature", request.temperature, 0.f, 2.f);
    add_number(XSPEAK_GUIDANCE, "guidance", request.guidance, 1.f, 5.f);
    add_number(XSPEAK_DURATION_DELTA, "duration_delta", request.duration_delta, -.5f, .5f);
    add_number(XSPEAK_GAIN_DB, "gain_db", request.gain_db, -24.f, 12.f);
    if (request.options & XSPEAK_MAX_TOKENS) {
        if (request.max_tokens_per_chunk < 1 || request.max_tokens_per_chunk > 200) throw std::invalid_argument("Invalid token limit");
        result["max_tokens_per_chunk"] = request.max_tokens_per_chunk;
    }
    if (request.rule_count) {
        auto rules = Json::array();
        for (unsigned i = 0; i < request.rule_count; ++i) {
            const auto& rule = request.rules[i];
            auto value = Json{{"expression", bytes(rule.expression, 128)}, {"spoken", bytes(rule.spoken, 256)},
                              {"case_sensitive", rule.case_sensitive != 0}};
            if (rule.language.bytes) value["language"] = bytes(rule.language, 8);
            rules.push_back(std::move(value));
        }
        result["lexicon"] = std::move(rules);
    }
    if (request.annotation_count) {
        constexpr const char* kinds[] = {"", "runway", "heading", "flight_level", "altitude", "speed",
            "wind", "frequency", "qnh", "squawk", "registration", "call_sign",
            "number", "digits", "decimal", "icao", "visibility", "rvr",
            "cloud_height", "clock", "time", "radio_number", "spell"};
        auto annotations = Json::array();
        for (unsigned i = 0; i < request.annotation_count; ++i) {
            const auto& annotation = request.annotations[i];
            if (!annotation.kind || annotation.kind >= std::size(kinds)) throw std::invalid_argument("Invalid annotation kind");
            annotations.push_back({{"start", annotation.start}, {"end", annotation.end}, {"kind", kinds[annotation.kind]}});
        }
        result["annotations"] = std::move(annotations);
    }
    return result;
}
}

struct Service::Impl {
    Impl(fs::path path, fs::path model_root, fs::path settings, std::chrono::milliseconds idle, Json strings,
         EngineMode initial_mode, unsigned threads)
        : engine(std::move(path), [this] {
              std::lock_guard lock(mutex);
              input_changed = true;
              changed.notify_one();
          }), root(std::move(model_root)), preferences(std::move(settings)),
             pending_path(preferences.empty() ? fs::path{} : fs::path(preferences).concat(".pending")),
             idle_timeout(idle), ui_strings(std::move(strings)), pending_profile(read_pending_profile(pending_path)),
             mode(initial_mode), requested_threads(threads) {}
    Process engine;
    fs::path root;
    fs::path preferences;
    fs::path pending_path;
    std::optional<std::chrono::milliseconds> idle_timeout;
    Json ui_strings;
    mutable std::mutex mutex;
    std::condition_variable changed;
    std::deque<Job> jobs;
    std::vector<Event> events;
    std::deque<Incident> incidents;
    std::optional<std::pair<int, std::uint64_t>> active;
    Json catalog;
    Json profile;
    Json pending_profile;
    Json pending_models;
    Json pending_preload;
    std::string loaded_model;
    std::string preload_error;
    bool model_loading = false;
    bool preload_in_flight = false;
    Json profile_in_flight;
    bool profile_retry_blocked = false;
    std::string preferences_error;
    ModelsFolder models;
    std::uint64_t catalog_revision = 0;
    std::uint64_t next_id = 1;
    std::uint64_t cancellation = 0;
    bool running = false; // The catalog can serve requests while the helper sleeps.
    bool restarting = false;
    EngineMode mode;
    bool park_requested = false;
    bool sleeping = false;
    EngineFailure engine_failure = EngineFailure::None;
    unsigned requested_threads;
    SynthesisTimeouts synthesis_timeouts;
    unsigned effective_threads = 0;
    std::string engine_version;
    std::string phonon_version;
    bool input_changed = false;
    bool locale_changed = false;
    bool stopping = false;
    std::thread worker;

    bool profile_to_send() const { return pending_profile.is_object() && !profile_retry_blocked; }
    bool can_change_mode() const {
        return engine_failure != EngineFailure::Internal && !restarting && !active && jobs.empty() && !models.pending &&
            !preload_in_flight && !pending_preload.is_object() && !profile_in_flight.is_object();
    }
    bool can_restart() const { return running && mode == EngineMode::Enabled && can_change_mode(); }

    void record_incident(IncidentSource source, std::uint32_t status) {
        if (incidents.size() == 8) incidents.pop_back();
        incidents.push_front({std::chrono::system_clock::now(), source, status});
    }

    bool emit(Event event) {
        std::lock_guard lock(mutex);
        if (event.kind == XSPEAK_AUDIO && events.size() >= max_events) return false;
        events.push_back(std::move(event));
        return true;
    }

    void run();
    void reset(std::uint32_t status, const std::optional<Job>& current, EngineFailure failure) {
        std::lock_guard lock(mutex);
        running = false;
        restarting = false;
        sleeping = false;
        effective_threads = 0;
        if (engine_failure != failure)
            record_incident(IncidentSource::Engine, failure == EngineFailure::Timeout ? XSPEAK_TIMEOUT : status);
        engine_failure = failure;
        loaded_model.clear();
        model_loading = false;
        if (preload_in_flight)
            preload_error = ui_strings.value("status.engine_lost", "Engine disconnected");
        if (profile_in_flight.is_object())
            preferences_error = ui_strings.value("error.preferences", "Preferences could not be saved");
        preload_in_flight = false;
        profile_in_flight = nullptr;
        if (current) {
            const bool cancelled = failure == EngineFailure::Timeout && cancellation == current->id;
            events.push_back(current->terminal(cancelled ? XSPEAK_CANCELLED : status));
        }
        for (const auto& job : jobs) events.push_back(job.terminal(XSPEAK_ENGINE_LOST));
        jobs.clear();
        active.reset();
        cancellation = 0;
        if (models.pending) {
            pending_models = nullptr;
            models.pending = false;
            models.error = status == XSPEAK_TIMEOUT ? ui_strings.value("error.folder_timeout", "Models folder operation timed out") : ui_strings.value("status.engine_lost", "Engine disconnected");
        }
    }
};

void Service::Impl::run() {
    std::optional<Job> current;
    std::size_t offset = 0;
    std::vector<float> complete;
    auto deadline = Clock::now();
    auto idle_since = deadline;
    SynthesisTimeouts active_timeouts;
    bool awaiting_first_synthesis = false;
    const auto can_dispatch = [&] {
        return !current && !preload_in_flight && !profile_in_flight.is_object() &&
            (!models.pending || pending_models.is_object());
    };
    const auto has_work = [&](bool can_deliver = true) {
        return (can_deliver && !jobs.empty()) || profile_to_send() || pending_models.is_object() || pending_preload.is_object();
    };
    const auto idle_at = [&] {
        if (!idle_timeout || (*idle_timeout == 0ms && awaiting_first_synthesis))
            return Clock::time_point::max();
        return idle_since + *idle_timeout;
    };
    const auto wait_for_retry = [&] {
        std::unique_lock lock(mutex);
        changed.wait_for(lock, 1s, [&] { return stopping || mode != EngineMode::Enabled || park_requested; });
    };
    std::uint64_t sent_cancel = 0;
    bool output_limited = false;
    enum class Phase { Launch, Starting, Ready, Sleeping };
    auto phase = Phase::Launch;
    while (true) {
        {
            std::unique_lock lock(mutex);
            const auto park = [&] { return mode != EngineMode::Enabled || park_requested; };
            const auto wake = [&] {
                return stopping || park() || input_changed || phase == Phase::Launch ||
                    (phase == Phase::Sleeping && has_work()) ||
                    (phase == Phase::Ready && can_dispatch() && (has_work(events.size() < max_events) || locale_changed)) ||
                    (cancellation && cancellation != sent_cancel);
            };
            const auto wait_until = phase == Phase::Sleeping || (phase == Phase::Ready && can_dispatch() && has_work()) ?
                Clock::time_point::max() : phase == Phase::Ready && can_dispatch() ? idle_at() : deadline;
            if (wait_until == Clock::time_point::max()) changed.wait(lock, wake);
            else changed.wait_until(lock, wait_until, wake);
            if (stopping) break;
            input_changed = false;
            if (park()) {
                park_requested = false;
                running = restarting = sleeping = false;
                effective_threads = 0;
                loaded_model.clear();
                preload_error.clear();
                lock.unlock();
                std::vector<float>().swap(complete);
                engine.stop();
                lock.lock();
                changed.wait(lock, [&] { return stopping || mode == EngineMode::Enabled; });
                if (stopping) break;
                phase = Phase::Launch;
                continue;
            }
            if (restarting && (phase == Phase::Ready || phase == Phase::Sleeping)) {
                phase = Phase::Launch;
                std::vector<float>().swap(complete);
            }
            if (phase == Phase::Sleeping) {
                if (!has_work()) continue;
                phase = Phase::Launch;
            }
            if (phase == Phase::Ready && can_dispatch() && !has_work() && !locale_changed &&
                !engine.failed() && Clock::now() >= idle_at()) {
                phase = Phase::Sleeping;
                sleeping = true;
                effective_threads = 0;
                loaded_model.clear();
                lock.unlock();
                std::vector<float>().swap(complete);
                engine.stop();
                continue;
            }
        }
        if (phase != Phase::Launch && engine.failed()) {
            reset(XSPEAK_ENGINE_LOST, current, EngineFailure::Connection);
            current.reset();
            complete.clear();
            sent_cancel = 0;
            phase = Phase::Launch;
            wait_for_retry();
            continue;
        }
        if (phase == Phase::Launch) {
            Json init{{"type","init"}, {"root",root.u8string()}, {"protocol",protocol_version}};
            {
                std::lock_guard lock(mutex);
                if (!ui_strings.empty()) init["ui_strings"] = ui_strings;
                init["threads"] = requested_threads;
                locale_changed = false;
            }
            if (!preferences.empty()) init["preferences"] = preferences.u8string();
            else if (!models.path.empty() && models.path != root.u8string()) init["active_root"] = models.path;
            if (!engine.start() || !engine.send(init)) {
                reset(XSPEAK_ENGINE_LOST, current, EngineFailure::Launch);
                wait_for_retry();
                continue;
            }
            phase = Phase::Starting;
            deadline = Clock::now() + 10s;
        }

        std::uint64_t cancel = 0;
        {
            std::unique_lock lock(mutex);
            if (phase == Phase::Ready && can_dispatch()) {
                bool sent = true;
                if (locale_changed) {
                    sent = engine.send({{"type", "locale"}, {"ui_strings", ui_strings}});
                    if (sent) locale_changed = false;
                }
                if (sent && profile_to_send()) {
                    sent = engine.send({{"type", "profile"}, {"profile", pending_profile}});
                    if (sent) {
                        profile_in_flight = pending_profile;
                        deadline = Clock::now() + 10s;
                    }
                } else if (sent && pending_models.is_object()) {
                    sent = engine.send(pending_models);
                    if (sent) {
                        deadline = Clock::now() + (pending_models["action"] == "browse" ? 10min : 15s);
                        pending_models = nullptr;
                    }
                } else if (sent && pending_preload.is_object()) {
                    sent = engine.send({{"type", "preload"}, {"options", pending_preload}});
                    if (sent) {
                        pending_preload = nullptr;
                        preload_in_flight = true;
                        model_loading = true;
                        deadline = Clock::now() + 30s;
                    }
                } else if (sent && !jobs.empty() && events.size() < max_events) {
                    current.emplace(std::move(jobs.front()));
                    jobs.pop_front();
                    active.emplace(current->client, current->id);
                    offset = 0;
                    complete.clear();
                    sent_cancel = 0;
                    output_limited = false;
                    current->started = Clock::now();
                    active_timeouts = synthesis_timeouts;
                    deadline = *current->started + (current->preview ? 30s : std::chrono::seconds(active_timeouts.first_audio_seconds));
                    if (!current->preview) {
                        preload_error.clear();
                        model_loading = loaded_model != current->message["options"].value("model", "phonon-40m-en");
                    }
                    sent = engine.send(current->message);
                }
                if (!sent) {
                    lock.unlock();
                    engine.stop();
                    continue;
                }
            }
            cancel = cancellation;
        }
        const auto cancel_current = [&] {
            sent_cancel = current->id;
            deadline = Clock::now() + 3s;
            if (!engine.send({{"type","cancel"}, {"id",sent_cancel}})) deadline = Clock::now();
        };
        if (current && cancel == current->id && cancel != sent_cancel) cancel_current();

        bool malformed = false;
        for (auto& frame : engine.receive()) {
            if (!frame.samples.empty()) {
                if (!current || current->preview || frame.id != current->id || frame.offset != offset ||
                    !std::all_of(frame.samples.begin(), frame.samples.end(), [](float v) { return std::isfinite(v) && std::abs(v) <= 1.f; })) {
                    malformed = true; break;
                }
                if (!offset) {
                    std::lock_guard lock(mutex);
                    loaded_model = current->message["options"].value("model", "phonon-40m-en");
                    model_loading = false;
                    awaiting_first_synthesis = false;
                }
                offset += frame.samples.size();
                if (sent_cancel) continue;
                deadline = Clock::now() + std::chrono::seconds(active_timeouts.audio_gap_seconds);
                if (offset > max_samples) {
                    output_limited = true;
                    cancel_current();
                } else if (current->delivery == XSPEAK_COMPLETE) {
                    complete.insert(complete.end(), frame.samples.begin(), frame.samples.end());
                } else if (!emit({current->client, current->id, XSPEAK_AUDIO, XSPEAK_OK, frame.offset, std::move(frame.samples)})) {
                    output_limited = true;
                    cancel_current();
                }
                continue;
            }
            try {
                const auto& message = frame.message;
                const auto type = message.value("type", "");
                if (type == "ready") {
                    if (phase != Phase::Starting || message.value("protocol", 0) != protocol_version ||
                        !valid_catalog(message.at("catalog"))) { malformed = true; break; }
                    const auto path = message.value("model_root", root.u8string());
                    const auto saved = message.value("profile", Json());
                    if (!saved.is_null() && !saved.is_object()) { malformed = true; break; }
                    auto root_error = message.value("model_root_error", "");
                    auto version = message.value("engine_version", "");
                    auto phonon = message.value("phonon_version", "");
                    const auto threads = message.value("threads", 0u);
                    std::lock_guard lock(mutex);
                    if (mode != EngineMode::Enabled || park_requested) continue;
                    if (!running || catalog != message["catalog"] || models.path != path) {
                        catalog = message["catalog"];
                        models.path = path;
                        ++catalog_revision;
                    }
                    if (!preferences.empty() || profile.is_null())
                        profile = saved;
                    models.error = std::move(root_error);
                    profile_retry_blocked = false;
                    phase = Phase::Ready;
                    idle_since = Clock::now();
                    awaiting_first_synthesis = false;
                    running = true;
                    restarting = false;
                    sleeping = false;
                    engine_failure = EngineFailure::None;
                    engine_version = std::move(version);
                    phonon_version = std::move(phonon);
                    effective_threads = threads;
                    continue;
                }
                if (type == "preloaded") {
                    std::lock_guard lock(mutex);
                    if (!preload_in_flight) { malformed = true; break; }
                    const auto& model = message.at("loaded_model");
                    const auto& detail = message.at("detail");
                    if ((!model.is_null() && !model.is_string()) || (!detail.is_null() && !detail.is_string())) {
                        malformed = true; break;
                    }
                    preload_in_flight = false;
                    model_loading = false;
                    loaded_model = model.is_string() ? model.get<std::string>() : std::string{};
                    preload_error = detail.is_string() ? detail.get<std::string>() : std::string{};
                    if (!preload_error.empty()) record_incident(IncidentSource::Model, XSPEAK_ENGINE_ERROR);
                    awaiting_first_synthesis = !loaded_model.empty() && preload_error.empty();
                    idle_since = Clock::now();
                    continue;
                }
                if (type == "profile" || type == "preferences_error") {
                    std::lock_guard lock(mutex);
                    if (!profile_in_flight.is_object()) { malformed = true; break; }
                    const bool latest = profile_in_flight == pending_profile;
                    if (type == "profile") {
                        const auto& saved = message.at("profile");
                        if (!saved.is_object()) { malformed = true; break; }
                        for (auto item = profile_in_flight.begin(); item != profile_in_flight.end(); ++item) {
                            if (!saved.contains(item.key()) || saved.at(item.key()) != item.value()) {
                                malformed = true;
                                break;
                            }
                        }
                        if (malformed) break;
                        profile = saved;
                        if (latest) {
                            pending_profile = nullptr;
                            std::error_code error;
                            if (!pending_path.empty()) fs::remove(pending_path, error);
                            preferences_error = error ? ui_strings.value("error.preferences", "Preferences could not be saved") : "";
                        }
                    } else {
                        preferences_error = message.value("detail", ui_strings.value("error.preferences", "Preferences could not be saved"));
                        profile_retry_blocked = latest;
                    }
                    profile_in_flight = nullptr;
                    continue;
                }
                if (type == "models") {
                    std::lock_guard lock(mutex);
                    if (!models.pending || pending_models.is_object()) { malformed = true; break; }
                    auto detail = message.value("detail", "");
                    if (message.contains("catalog") &&
                        (!valid_catalog(message.at("catalog")) || !message.at("model_root").is_string())) {
                        malformed = true; break;
                    }
                    models.pending = false;
                    if (message.contains("catalog")) {
                        loaded_model.clear();
                        preload_error.clear();
                        awaiting_first_synthesis = false;
                        catalog = message.at("catalog");
                        models.path = message.at("model_root").get<std::string>();
                        ++catalog_revision;
                    }
                    models.error = std::move(detail);
                    continue;
                }
                if (!current || message.value("id", std::uint64_t(0)) != current->id) { malformed = true; break; }
                if (type == "prepared") {
                    if (current->client < 0 && !sent_cancel)
                        emit({current->client, current->id, prepared_event, XSPEAK_OK, 0, {}, message.value("text", "")});
                    continue;
                }
                if (type != (current->preview ? "preview" : "done")) { malformed = true; break; }
                {
                    std::lock_guard lock(mutex);
                    const auto status_text = message.value("status", "");
                    const auto status = cancellation == current->id ? XSPEAK_CANCELLED :
                        output_limited ? XSPEAK_OUTPUT_LIMIT : status_text == "cancelled" ? XSPEAK_CANCELLED :
                        type == "preview" ? (message.contains("text") ? XSPEAK_OK : XSPEAK_ENGINE_ERROR) :
                        status_text == "ok" && offset ? XSPEAK_OK : XSPEAK_ENGINE_ERROR;
                    auto detail = message.value(type == "preview" && status == XSPEAK_OK ? "text" : "detail", "");
                    if (status == XSPEAK_OUTPUT_LIMIT)
                        detail = ui_strings.value("error.audio_output_limit", "Audio delivery limit exceeded");
                    auto stats = message.value("stats", Json());
                    if (status == XSPEAK_ENGINE_ERROR)
                        record_incident(current->preview ? IncidentSource::Pronunciation : IncidentSource::Synthesis, status);
                    if (type == "done") {
                        const auto& model = message.at("loaded_model");
                        if (!model.is_null() && !model.is_string()) { malformed = true; break; }
                        auto actual_model = model.is_string() ? model.get<std::string>() : std::string{};
                        if (actual_model != loaded_model) awaiting_first_synthesis = false;
                        loaded_model = std::move(actual_model);
                        model_loading = false;
                    }
                    if (type == "done" && status == XSPEAK_OK && current->delivery == XSPEAK_COMPLETE)
                        events.push_back({current->client, current->id, XSPEAK_AUDIO, XSPEAK_OK, 0, std::move(complete)});
                    events.push_back(current->terminal(status, std::move(detail), std::move(stats)));
                    active.reset();
                    cancellation = 0;
                }
                current.reset();
                sent_cancel = 0;
                idle_since = Clock::now();
            } catch (const Json::exception&) {
                malformed = true;
                break;
            }
        }
        bool pending;
        {
            std::lock_guard lock(mutex);
            pending = phase == Phase::Starting || !can_dispatch();
        }
        if (malformed || (pending && Clock::now() >= deadline)) {
            reset(malformed ? XSPEAK_ENGINE_LOST : current && output_limited ? XSPEAK_OUTPUT_LIMIT :
                  sent_cancel ? XSPEAK_CANCELLED : XSPEAK_TIMEOUT, current,
                  malformed ? EngineFailure::Connection : EngineFailure::Timeout);
            current.reset();
            complete.clear();
            engine.stop();
            phase = Phase::Launch;
            sent_cancel = 0;
            if (malformed) wait_for_retry();
        }
    }
    engine.stop();
}

Service::Service(fs::path engine, fs::path root, fs::path preferences, std::chrono::milliseconds idle_timeout,
                 Json ui_strings, EngineMode engine_mode, unsigned threads)
    : impl_(std::make_unique<Impl>(std::move(engine), std::move(root), std::move(preferences),
                                  idle_timeout, std::move(ui_strings), engine_mode, threads)) {
    impl_->worker = std::thread([state = impl_.get()] {
        try { state->run(); }
        catch (const std::exception&) {
            state->engine.stop();
            std::lock_guard lock(state->mutex);
            state->running = false;
            state->restarting = false;
            state->sleeping = false;
            state->engine_failure = EngineFailure::Internal;
            state->effective_threads = 0;
            state->record_incident(IncidentSource::Engine, XSPEAK_ENGINE_LOST);
            if (state->active)
                state->events.push_back({state->active->first, state->active->second, XSPEAK_DONE, XSPEAK_ENGINE_LOST});
            for (const auto& job : state->jobs)
                state->events.push_back(job.terminal(XSPEAK_ENGINE_LOST));
            state->active.reset();
            state->jobs.clear();
            state->loaded_model.clear();
            state->model_loading = false;
            state->pending_preload = nullptr;
            state->pending_models = nullptr;
            state->models.pending = false;
            state->models.error = state->ui_strings.value("status.engine_lost", "Engine disconnected");
        }
    });
}
Service::~Service() {
    {
        std::lock_guard lock(impl_->mutex);
        impl_->stopping = true;
    }
    impl_->changed.notify_all();
    impl_->worker.join();
}

std::uint32_t Service::request(int client, XSpeakRequest& request, const Json& defaults) {
    if (request.version != XSPEAK_ABI_VERSION || request.struct_size < sizeof(XSpeakRequest)) return XSPEAK_BAD_ABI;
    request.ready = ready();
    request.busy = busy();
    try {
        switch (request.operation) {
        case XSPEAK_GET_STATUS: return XSPEAK_OK;
        case XSPEAK_GET_CAPABILITIES: {
            if (!request.ready) return XSPEAK_UNAVAILABLE;
            const auto value = catalog().dump();
            request.result_bytes = std::uint32_t(value.size() + 1);
            if (!request.result || request.result_capacity < request.result_bytes) return XSPEAK_OUTPUT_LIMIT;
            std::memcpy(request.result, value.c_str(), request.result_bytes);
            return XSPEAK_OK;
        }
        case XSPEAK_SPEAK:
            return submit(client, bytes(request.text, XSPEAK_MAX_TEXT_BYTES), request_options(request, defaults),
                          request.delivery, request.request_id);
        case XSPEAK_CANCEL: return cancel(client, request.request_id);
        default: return XSPEAK_BAD_REQUEST;
        }
    } catch (const std::exception&) { return XSPEAK_BAD_REQUEST; }
}

std::uint32_t Service::submit(int client, std::string text, Json options, std::uint32_t delivery,
                              std::uint64_t& id, bool preview) {
    if (text.empty() || text.size() > XSPEAK_MAX_TEXT_BYTES || text.find_first_not_of(" \r\n\t") == std::string::npos)
        return XSPEAK_BAD_REQUEST;
    std::lock_guard lock(impl_->mutex);
    if (!impl_->running) return XSPEAK_UNAVAILABLE;
    if (impl_->models.pending) return XSPEAK_BUSY;
    if (impl_->jobs.size() >= 8 || impl_->events.size() >= max_events) return XSPEAK_BUSY;
    const auto model_id = options.value("model", "phonon-40m-en");
    const auto& models = impl_->catalog.at("models");
    const auto model = std::find_if(models.begin(), models.end(), [&](const Json& m) {
        return m.value("id", "") == model_id && m.value("available", false);
    });
    if (model == models.end()) return XSPEAK_MODEL_UNAVAILABLE;
    if (options.value("guidance", 1.) != 1. && !model->value("guidance", false)) return XSPEAK_INCOMPATIBLE;
    const auto voice_id = options.value("voice", "default");
    const auto& voices = impl_->catalog.at("voices");
    const auto voice = std::find_if(voices.begin(), voices.end(), [&](const Json& v) { return v.value("voice_id", "") == voice_id; });
    if (voice == voices.end() && voice_id != "default") return XSPEAK_INCOMPATIBLE;
    const auto language = options.value("language", voice == voices.end() ? "en" : voice->value("language", "en"));
    const auto& languages = model->at("languages");
    if (std::find(languages.begin(), languages.end(), language) == languages.end() ||
        (voice != voices.end() && voice->value("language", "") != language)) return XSPEAK_INCOMPATIBLE;
    auto message = Json{{"type",preview ? "preview" : "speak"}, {"id",impl_->next_id},
                        {"text",std::move(text)}, {"options",std::move(options)}};
    if (message.dump().size() >= 128 * 1024) return XSPEAK_BAD_REQUEST;
    id = impl_->next_id++;
    impl_->jobs.push_back({client,id,delivery,std::move(message),preview,Clock::now(),{}});
    impl_->changed.notify_one();
    return XSPEAK_OK;
}

std::uint32_t Service::cancel(int client, std::uint64_t id) {
    std::lock_guard lock(impl_->mutex);
    if (impl_->active == std::make_pair(client, id)) {
        impl_->cancellation = id;
        impl_->events.erase(std::remove_if(impl_->events.begin(), impl_->events.end(), [&](const Event& e) {
            return e.client == client && e.id == id && e.kind == XSPEAK_AUDIO;
        }), impl_->events.end());
        impl_->changed.notify_one();
        return XSPEAK_OK;
    }
    auto found = std::find_if(impl_->jobs.begin(), impl_->jobs.end(),
        [&](const Job& job) { return job.client == client && job.id == id; });
    if (found == impl_->jobs.end()) return XSPEAK_NOT_FOUND;
    impl_->events.push_back(found->terminal(XSPEAK_CANCELLED));
    impl_->jobs.erase(found);
    return XSPEAK_OK;
}

bool Service::request_queued(int client, std::uint64_t id) const {
    std::lock_guard lock(impl_->mutex);
    return std::any_of(impl_->jobs.begin(), impl_->jobs.end(),
        [&](const Job& job) { return job.client == client && job.id == id; });
}

std::vector<Event> Service::drain() {
    std::lock_guard lock(impl_->mutex);
    std::vector<Event> events;
    events.swap(impl_->events);
    if (events.size() >= max_events) impl_->changed.notify_one();
    return events;
}
Json Service::catalog() const { std::lock_guard lock(impl_->mutex); return impl_->catalog; }
std::uint64_t Service::catalog_revision() const {
    std::lock_guard lock(impl_->mutex);
    return impl_->catalog_revision;
}
ModelsFolder Service::models_folder() const { std::lock_guard lock(impl_->mutex); return impl_->models; }
ModelStatus Service::model_status() const {
    std::lock_guard lock(impl_->mutex);
    const auto state = impl_->model_loading || impl_->pending_preload.is_object() ? ModelState::Loading :
        impl_->loaded_model.empty() ? ModelState::Unloaded : ModelState::Ready;
    return {state, impl_->preload_error, impl_->loaded_model};
}
EngineStatus Service::engine_status() const {
    std::lock_guard lock(impl_->mutex);
    return {impl_->running, impl_->restarting, impl_->can_restart(), impl_->mode, impl_->sleeping,
            impl_->can_change_mode(), impl_->engine_version, impl_->phonon_version, impl_->effective_threads,
            impl_->engine_failure};
}
bool Service::restart_engine() {
    std::lock_guard lock(impl_->mutex);
    if (!impl_->can_restart()) return false;
    impl_->running = false;
    impl_->restarting = true;
    impl_->sleeping = false;
    impl_->effective_threads = 0;
    impl_->loaded_model.clear();
    impl_->preload_error.clear();
    impl_->input_changed = true;
    impl_->changed.notify_one();
    return true;
}
bool Service::set_engine_mode(EngineMode mode) {
    std::lock_guard lock(impl_->mutex);
    if (mode == impl_->mode) return true;
    if (!impl_->can_change_mode()) return false;
    impl_->mode = mode;
    impl_->engine_failure = EngineFailure::None;
    impl_->running = false;
    impl_->park_requested |= mode != EngineMode::Enabled;
    impl_->sleeping = false;
    impl_->effective_threads = 0;
    impl_->loaded_model.clear();
    impl_->preload_error.clear();
    impl_->input_changed = true;
    impl_->changed.notify_one();
    return true;
}
void Service::set_engine_threads(unsigned threads) {
    std::lock_guard lock(impl_->mutex);
    impl_->requested_threads = threads;
}
void Service::set_synthesis_timeouts(SynthesisTimeouts timeouts) {
    std::lock_guard lock(impl_->mutex);
    impl_->synthesis_timeouts = timeouts;
}
std::vector<Incident> Service::recent_incidents() const {
    std::lock_guard lock(impl_->mutex);
    return {impl_->incidents.begin(), impl_->incidents.end()};
}
void Service::set_idle_timeout(std::optional<std::chrono::milliseconds> timeout) {
    std::lock_guard lock(impl_->mutex);
    impl_->idle_timeout = timeout;
    impl_->input_changed = true;
    impl_->changed.notify_one();
}
void Service::schedule_preload(Json options) {
    std::lock_guard lock(impl_->mutex);
    if (impl_->mode != EngineMode::Enabled) return;
    impl_->pending_preload = std::move(options);
    impl_->preload_error.clear();
    impl_->changed.notify_one();
}
std::uint32_t Service::configure_models(ModelsAction action, std::string path) {
    if (path.size() > 8192 || path.find('\0') != std::string::npos) return XSPEAK_BAD_REQUEST;
    std::lock_guard lock(impl_->mutex);
    if (!impl_->running) return XSPEAK_UNAVAILABLE;
    if (impl_->models.pending || impl_->active || impl_->preload_in_flight || !impl_->jobs.empty()) return XSPEAK_BUSY;
    using Action = ModelsAction;
    const char* name = action == Action::Apply ? "apply" : action == Action::Default ? "default" :
                       action == Action::Rescan ? "rescan" : "browse";
    impl_->pending_models = Json{{"type","models"},{"action",name}};
    if (action == Action::Apply) impl_->pending_models["root"] = std::move(path);
    impl_->models.pending = true;
    impl_->models.error.clear();
    impl_->changed.notify_one();
    return XSPEAK_OK;
}
Json Service::profile() const {
    std::lock_guard lock(impl_->mutex);
    return impl_->pending_profile.is_object() ? impl_->pending_profile : impl_->profile;
}
void Service::save_profile(Json profile) {
    std::lock_guard lock(impl_->mutex);
    if (!profile.is_object()) return;
    profile.erase("model_root");
    if (!write_pending_profile(impl_->pending_path, profile))
        impl_->preferences_error = impl_->ui_strings.value("error.preferences", "Preferences could not be saved");
    impl_->pending_profile = std::move(profile);
    impl_->profile_retry_blocked = false;
    impl_->changed.notify_one();
}
void Service::set_ui_strings(Json strings) {
    std::lock_guard lock(impl_->mutex);
    impl_->ui_strings = std::move(strings);
    impl_->locale_changed = true;
    impl_->changed.notify_one();
}
std::string Service::preferences_error() const {
    std::lock_guard lock(impl_->mutex);
    return impl_->preferences_error;
}
bool Service::ready() const { std::lock_guard lock(impl_->mutex); return impl_->running; }
bool Service::busy() const {
    std::lock_guard lock(impl_->mutex);
    return impl_->models.pending || impl_->active.has_value() || !impl_->jobs.empty();
}
}
