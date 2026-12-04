#include "service.hpp"
#include "preference_writer.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstddef>
#include <cstring>
#include <deque>
#include <fstream>
#include <iterator>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <thread>
#include <utility>
#include <variant>

namespace xspeak {
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;

struct InstalledCatalog {
    std::string path;
    Json entries;
};
using CatalogPtr = std::shared_ptr<const InstalledCatalog>;

struct CatalogSelection {
    std::string model, format, voice;
    std::optional<std::string> language;
    double guidance;

    explicit CatalogSelection(const Json& options)
        : model(options.value("model", "phonon-40m-en")), format(options.value("weight_format", "")),
          voice(options.value("voice", "default")), guidance(options.value("guidance", 1.)) {
        if (options.contains("language")) language = options.at("language").get<std::string>();
    }
    std::uint32_t validate(const Json& catalog) const;
};

struct SynthesisJob {
    int client;
    std::uint64_t id;
    std::uint32_t delivery;
    CatalogSelection selection;
    std::string frame;
    SynthesisMode mode;
    Clock::time_point accepted;
    std::optional<Clock::time_point> started;
    bool secondary_only = false;
    CatalogPtr validated_catalog;

    bool prepare_only() const { return mode == SynthesisMode::PrepareOnly; }

    std::uint32_t validate(const CatalogPtr& catalog) {
        if (validated_catalog == catalog) return XSPEAK_OK;
        const auto status = selection.validate(catalog->entries);
        if (status == XSPEAK_OK) validated_catalog = catalog;
        return status;
    }

    Event terminal(std::uint32_t status, std::string detail = {}, Json stats = {}) const {
        const auto queue_ms = std::chrono::duration<double, std::milli>(
            started.value_or(Clock::now()) - accepted).count();
        return {client, id, prepare_only() ? preview_event : XSPEAK_DONE, status, 0, {},
                std::move(detail), std::move(stats), queue_ms};
    }
};

namespace {
constexpr std::size_t max_events = 1024;
constexpr std::size_t max_profile_bytes = 16 * 1024;

std::string string_field(const Json& object, const char* key) {
    const auto value = object.find(key);
    return value != object.end() && value->is_string() ? value->get<std::string>() : std::string{};
}

struct ActiveSynthesis {
    SynthesisJob job;
    SynthesisTimeouts timeouts;
    std::size_t offset = 0;
    std::vector<float> complete;
    bool cancel_sent = false;
    bool output_limited = false;

    std::uint32_t terminal_status(const Json& reply) const {
        const auto status = reply.value("status", "");
        if (output_limited || status == "output_limit") return XSPEAK_OUTPUT_LIMIT;
        if (status == "cancelled") return XSPEAK_CANCELLED;
        if (job.prepare_only()) return reply.contains("text") ? XSPEAK_OK : XSPEAK_ENGINE_ERROR;
        return status == "ok" && offset ? XSPEAK_OK : XSPEAK_ENGINE_ERROR;
    }
};

enum class FolderStage { Scanning, AwaitingSave, Saving, ReadyToFinish, Finishing };

struct ModelsOperation {
    std::string action;
    FolderStage stage = FolderStage::Scanning;
    std::string path;
    Json catalog;
    std::string error;
    bool activate = false;
};

struct PreloadOperation {};
using Operation = std::variant<std::monostate, ActiveSynthesis, ModelsOperation, PreloadOperation>;

enum class Journal { Ready, Writing, Failed };

enum class Availability { Unavailable, Ready, Sleeping, Restarting };
enum class Phase { Launch, Starting, Ready, Sleeping };

Json read_profile_file(const fs::path& path) {
    if (path.empty()) return {};
    std::ifstream file(path, std::ios::binary);
    if (!file) return {};
    char data[max_profile_bytes + 1];
    file.read(data, sizeof(data));
    if (!file.eof() || file.bad()) return {};
    auto value = Json::parse(data, data + file.gcount(), nullptr, false);
    return value.is_object() ? value : Json();
}

bool valid_catalog(const Json& catalog) {
    if (!catalog.is_object()) return false;
    const auto models = catalog.find("models");
    const auto voices = catalog.find("voices");
    if (models == catalog.end() || voices == catalog.end() || !models->is_array() || !voices->is_array())
        return false;
    for (const auto& model : *models) {
        if (!model.is_object() || !model.value("id", Json()).is_string() ||
            !model.value("available", Json()).is_boolean() || !model.value("guidance", Json(false)).is_boolean() ||
            !model.value("format", Json("")).is_string())
            return false;
        const auto languages = model.find("languages");
        if (languages == model.end() || !languages->is_array() ||
            !std::all_of(languages->begin(), languages->end(), [](const Json& item) { return item.is_string(); }))
            return false;
        const auto formats = model.find("formats");
        if (formats != model.end() && (!formats->is_array() ||
            !std::all_of(formats->begin(), formats->end(), [](const Json& item) { return item.is_string(); })))
            return false;
    }
    for (const auto& voice : *voices) {
        if (!voice.is_object() || !voice.value("voice_id", Json()).is_string() ||
            !voice.value("language", Json()).is_string() || !voice.value("locale", Json("")).is_string() ||
            !voice.value("name", Json("")).is_string()) return false;
    }
    return true;
}

SynthesisJob encode_synthesis(int client, std::uint64_t id, std::string text, Json options,
                              std::uint32_t delivery, SynthesisMode mode) {
    CatalogSelection selection(options);
    Json request = {{"type", mode == SynthesisMode::PrepareOnly ? "preview" : "speak"}, {"id", id},
                    {"text", std::move(text)}, {"options", std::move(options)}};
    if (mode == SynthesisMode::SpeakWithPreparedText) request["include_prepared_text"] = true;
    auto frame = Process::encode(request);
    return {client, id, delivery, std::move(selection), std::move(frame), mode, Clock::now(), {}};
}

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
    auto add_number = [&](unsigned mask, const char* name, float value, SynthesisRange<float> range) {
        if (!(request.options & mask)) return;
        if (!range.contains(value)) throw std::invalid_argument("Invalid number");
        result[name] = value;
    };
    add_number(XSPEAK_TEMPERATURE, "temperature", request.temperature, synthesis_limits::temperature);
    add_number(XSPEAK_GUIDANCE, "guidance", request.guidance, synthesis_limits::guidance);
    add_number(XSPEAK_DURATION_DELTA, "duration_delta", request.duration_delta, synthesis_limits::duration);
    add_number(XSPEAK_GAIN_DB, "gain_db", request.gain_db, synthesis_limits::gain);
    if (request.options & XSPEAK_MAX_TOKENS) {
        if (request.max_tokens_per_chunk < synthesis_limits::tokens.minimum ||
            request.max_tokens_per_chunk > synthesis_limits::tokens.maximum) throw std::invalid_argument("Invalid token limit");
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

void add_capability_defaults(Json& catalog, const Json& defaults) {
    const auto option = [&](const char* name, Json fallback) {
        const auto value = defaults.find(name);
        return value == defaults.end() ? std::move(fallback) : *value;
    };
    catalog["default_radio_profile"] = option("radio_profile", "sera");
    catalog["default_language"] = option("language", "en");
    catalog["default_voice"] = option("voice", "default");
    if (catalog.contains("default_model_ready")) {
        const CatalogSelection speech({{"model", catalog.at("default_model")},
                                       {"language", catalog.at("default_language")}, {"voice", catalog.at("default_voice")}});
        catalog["default_speech_ready"] = catalog.at("default_model_ready") == true && speech.validate(catalog) == XSPEAK_OK;
    }
    catalog["synthesis_defaults"] = {
        {"temperature", option("temperature", synthesis_defaults::temperature)},
        {"seed", option("seed", synthesis_defaults::seed)},
        {"guidance", option("guidance", synthesis_defaults::guidance)},
        {"duration_delta", option("duration_delta", synthesis_defaults::duration)},
        {"max_tokens_per_chunk", option("max_tokens_per_chunk", synthesis_defaults::tokens)},
        {"gain_db", option("gain_db", synthesis_defaults::gain)}
    };
}

template<class Endpoint>
std::uint32_t handle_request(Endpoint& service, int client, XSpeakRequest& request, const Json& defaults, bool ready,
                             SynthesisMode mode = SynthesisMode::Speak) {
    if (request.version != XSPEAK_ABI_VERSION || request.struct_size < sizeof(XSpeakRequest)) return XSPEAK_BAD_ABI;
    request.ready = ready;
    request.busy = service.busy();
    try {
        switch (request.operation) {
        case XSPEAK_GET_STATUS: return XSPEAK_OK;
        case XSPEAK_GET_CAPABILITIES: {
            if (!request.ready) return XSPEAK_UNAVAILABLE;
            auto catalog = service.catalog();
            add_capability_defaults(catalog, defaults);
            const auto value = catalog.dump();
            request.result_bytes = std::uint32_t(value.size() + 1);
            if (!request.result || request.result_capacity < request.result_bytes) return XSPEAK_OUTPUT_LIMIT;
            std::memcpy(request.result, value.c_str(), request.result_bytes);
            return XSPEAK_OK;
        }
        case XSPEAK_SPEAK:
            return service.submit(client, bytes(request.text, XSPEAK_MAX_TEXT_BYTES), request_options(request, defaults),
                                  request.delivery, request.request_id, mode);
        case XSPEAK_CANCEL: return service.cancel(client, request.request_id);
        default: return XSPEAK_BAD_REQUEST;
        }
    } catch (const std::exception&) { return XSPEAK_BAD_REQUEST; }
}

bool valid_text(const std::string& text) {
    return !text.empty() && text.size() <= XSPEAK_MAX_TEXT_BYTES &&
        text.find_first_not_of(" \r\n\t") != std::string::npos;
}

}

std::uint32_t CatalogSelection::validate(const Json& catalog) const {
    const auto& models = catalog.at("models");
    const auto entry = std::find_if(models.begin(), models.end(), [&](const Json& m) {
        return m.value("id", "") == model && model_has_format(m, format);
    });
    if (entry == models.end()) return XSPEAK_MODEL_UNAVAILABLE;
    if (guidance != 1. && !entry->value("guidance", false)) return XSPEAK_INCOMPATIBLE;
    const auto& voices = catalog.at("voices");
    const auto found = std::find_if(voices.begin(), voices.end(), [&](const Json& v) { return v.value("voice_id", "") == voice; });
    if (found == voices.end() && voice != "default") return XSPEAK_INCOMPATIBLE;
    const auto spoken = language.value_or(found == voices.end() ? "en" : found->value("language", "en"));
    const auto& languages = entry->at("languages");
    if (std::find(languages.begin(), languages.end(), spoken) == languages.end() ||
        (found != voices.end() && found->value("language", "") != spoken) ||
        !language_has_voice(voices, spoken)) return XSPEAK_INCOMPATIBLE;
    return XSPEAK_OK;
}

bool language_has_voice(const Json& voices, const std::string& language) {
    return language == "en" || std::any_of(voices.begin(), voices.end(), [&](const Json& voice) {
        return voice.at("language") == language;
    });
}

bool model_has_format(const Json& model, const std::string& format) {
    if (!model.value("available", false)) return false;
    if (format.empty()) return true;
    const auto formats = model.find("formats");
    if (formats == model.end()) return model.value("format", "") == format;
    return formats->is_array() && std::find(formats->begin(), formats->end(), format) != formats->end();
}

struct Service::Impl {
    Impl(fs::path path, fs::path model_root, fs::path settings, std::chrono::milliseconds idle, Json strings,
         EngineMode initial_mode, HelperSettings helper, std::shared_ptr<PreferenceWriter> store)
        : engine(std::move(path), [this] {
              std::lock_guard lock(mutex);
              input_changed = true;
              changed.notify_one();
          }), root(std::move(model_root)), preferences(std::move(settings)),
             pending_path(preferences.empty() ? fs::path{} : fs::path(preferences).concat(".pending")),
             writer(store ? std::move(store) : pending_path.empty() ? nullptr : std::make_shared<PreferenceWriter>()),
             idle_timeout(idle), ui_strings(std::move(strings)), profile(read_profile_file(preferences)),
             pending_profile(read_profile_file(pending_path)), mode(initial_mode), requested_helper(helper) {
        if (!profile.is_object()) profile = Json::object();
        if (pending_profile.is_object()) pending_profile.erase("model_root");
    }
    Process engine;
    fs::path root;
    fs::path preferences;
    fs::path pending_path;
    std::shared_ptr<PreferenceWriter> writer;
    CatalogPtr launch_catalog;
    std::optional<std::chrono::milliseconds> idle_timeout;
    Json ui_strings;
    mutable std::mutex mutex;
    std::condition_variable changed;
    std::deque<SynthesisJob> jobs;
    std::deque<Event> events;
    std::deque<Incident> incidents;
    Operation operation;
    std::uint64_t failure_epoch = 0;
    CatalogPtr catalog;
    Json profile;
    Json pending_profile;
    std::uint64_t profile_revision = 0;
    Journal journal = Journal::Ready;
    bool journal_cleanup_failed = false;
    Json pending_models;
    Json pending_preload;
    std::string loaded_model;
    std::string loaded_format;
    std::string preload_error;
    bool model_loading = false;
    bool profile_retry_blocked = false;
    bool storing_profile = false;
    bool storing_folder = false;
    std::string preferences_error;
    ModelsFolder models;
    std::uint64_t catalog_revision = 0;
    std::uint64_t next_id = 1;
    std::uint64_t cancellation = 0;
    Availability availability = Availability::Unavailable;
    EngineMode mode;
    bool park_requested = false;
    EngineFailure engine_failure = EngineFailure::None;
    HelperSettings requested_helper;
    SynthesisTimeouts synthesis_timeouts;
    unsigned effective_threads = 0;
    std::string engine_version;
    std::string phonon_version;
    std::optional<std::uint64_t> engine_resident_bytes;
    std::optional<CacheStatus> engine_cache;
    bool memory_sample_requested = false;
    bool input_changed = false;
    bool locale_changed = false;
    bool stopping = false;
    std::thread worker;

    void set_loaded_model(std::string model, std::string format = {}) {
        loaded_format = !model.empty() && (format == "q8" || format == "safetensors") ? std::move(format) : "";
        loaded_model = std::move(model);
    }

    void confirm_catalog(std::string path, Json entries) {
        // A secondary shares the primary snapshot only after its own handshake confirms both fields.
        if (launch_catalog && launch_catalog->path == path && launch_catalog->entries == entries)
            catalog = launch_catalog;
        else if (!catalog || catalog->path != path || catalog->entries != entries)
            catalog = std::make_shared<InstalledCatalog>(InstalledCatalog{path, std::move(entries)});
        models.path = std::move(path);
        ++catalog_revision;
    }

    Json effective_profile() const;
    void journal_profile();
    void clear_journal(std::uint64_t revision);
    void store_preferences();
    void preferences_stored(Json saved_profile, std::optional<std::uint64_t> revision, bool folder, bool saved);
    ModelsOperation* folder_change() { return std::get_if<ModelsOperation>(&operation); }
    ActiveSynthesis* synthesis() { return std::get_if<ActiveSynthesis>(&operation); }
    bool in_flight() const { return !std::holds_alternative<std::monostate>(operation); }
    bool ready() const { return availability == Availability::Ready || availability == Availability::Sleeping; }
    bool restarting() const { return availability == Availability::Restarting; }
    bool sleeping() const { return availability == Availability::Sleeping; }
    bool can_change_mode() const {
        return engine_failure != EngineFailure::Internal && !restarting() && !in_flight() &&
            jobs.empty() && !models.pending && !pending_preload.is_object();
    }
    bool can_restart() const { return ready() && mode == EngineMode::Enabled && can_change_mode(); }

    void record_incident(IncidentSource source, std::uint32_t status) {
        if (incidents.size() == 8) incidents.pop_back();
        incidents.push_front({std::chrono::system_clock::now(), source, status});
    }

    bool emit(Event event) {
        std::lock_guard lock(mutex);
        if (event.kind == XSPEAK_AUDIO) {
            if (cancellation == event.id) return true;
            if (events.size() >= max_events) return false;
        }
        events.push_back(std::move(event));
        return true;
    }

    void run();
    bool dispatch_operation(Clock::time_point& deadline);
    void update_cache_usage(const Json& message) {
        const auto bytes = message.find("cache_bytes");
        if (engine_cache && bytes != message.end() && bytes->is_number_unsigned()) {
            const auto used = bytes->get<std::uint64_t>();
            if (used <= std::uint64_t(engine_cache->budget_mib) * 1024 * 1024)
                engine_cache->used_bytes = used;
        }
    }
    void finish_synthesis(std::uint32_t status, std::string detail = {}, Json stats = {}) {
        auto& current = *synthesis();
        if (cancellation == current.job.id) {
            status = XSPEAK_CANCELLED;
            detail.clear();
        }
        if (status == XSPEAK_OK && !current.job.prepare_only() && current.job.delivery == XSPEAK_COMPLETE)
            events.push_back({current.job.client, current.job.id, XSPEAK_AUDIO, XSPEAK_OK, 0, std::move(current.complete)});
        events.push_back(current.job.terminal(status, std::move(detail), std::move(stats)));
        operation = std::monostate{};
        cancellation = 0;
    }

    void reset(std::uint32_t status, EngineFailure failure) {
        std::lock_guard lock(mutex);
        availability = Availability::Unavailable;
        effective_threads = 0;
        ++failure_epoch;
        if (engine_failure != failure)
            record_incident(IncidentSource::Engine, failure == EngineFailure::Timeout ? XSPEAK_TIMEOUT : status);
        engine_failure = failure;
        set_loaded_model({});
        model_loading = false;
        if (std::holds_alternative<PreloadOperation>(operation))
            preload_error = ui_strings.value("status.engine_lost", "Engine disconnected");
        if (synthesis()) finish_synthesis(status);
        operation = std::monostate{};
        for (const auto& job : jobs) events.push_back(job.terminal(XSPEAK_ENGINE_LOST));
        jobs.clear();
        if (failure == EngineFailure::Internal) pending_preload = nullptr;
        if (models.pending) {
            pending_models = nullptr;
            models.pending = false;
            models.error = failure == EngineFailure::Timeout ?
                ui_strings.value("error.folder_timeout", "Models folder operation timed out") :
                ui_strings.value("status.engine_lost", "Engine disconnected");
        }
    }
};

Json Service::Impl::effective_profile() const {
    if (!pending_profile.is_object()) return profile;
    auto latest = pending_profile;
    if (const auto folder = profile.find("model_root"); folder != profile.end())
        latest["model_root"] = *folder;
    return latest;
}

void Service::Impl::journal_profile() {
    if (pending_path.empty()) return;
    journal = Journal::Writing;
    const auto revision = profile_revision;
    writer->write(pending_path, pending_profile, [this, revision](bool saved) {
        std::lock_guard lock(mutex);
        if (revision != profile_revision) return;
        journal = saved ? Journal::Ready : Journal::Failed;
        if (saved) journal_cleanup_failed = false;
        store_preferences();
        input_changed = true;
        changed.notify_one();
    }, max_profile_bytes - 1);
}

void Service::Impl::clear_journal(std::uint64_t revision) {
    if (pending_path.empty()) return;
    writer->erase(pending_path, [this, revision](bool erased) {
        std::lock_guard lock(mutex);
        if (revision == profile_revision) journal_cleanup_failed = !erased;
    });
}

void Service::Impl::store_preferences() {
    if (storing_profile || journal == Journal::Writing) return;
    auto* model_change = folder_change();
    const bool folder = model_change && model_change->stage == FolderStage::AwaitingSave;
    if (journal == Journal::Failed) {
        if (folder) {
            model_change->error = ui_strings.value("error.preferences", "Preferences could not be saved");
            model_change->stage = FolderStage::ReadyToFinish;
        }
        return;
    }
    if (!folder && (!pending_profile.is_object() || profile_retry_blocked)) return;

    auto snapshot = effective_profile();
    const auto revision = pending_profile.is_object() ? std::optional(profile_revision) : std::nullopt;
    if (folder) {
        if (model_change->action == "default") snapshot.erase("model_root");
        else snapshot["model_root"] = model_change->path;
        model_change->stage = FolderStage::Saving;
    }
    storing_profile = true;
    storing_folder = folder;
    if (preferences.empty()) {
        preferences_stored(std::move(snapshot), revision, folder, true);
        return;
    }
    auto complete = [this, snapshot, revision, folder](bool saved) mutable {
        std::lock_guard lock(mutex);
        preferences_stored(std::move(snapshot), revision, folder, saved);
    };
    writer->write(preferences, std::move(snapshot), std::move(complete), max_profile_bytes - 1);
}

void Service::Impl::preferences_stored(Json saved_profile, std::optional<std::uint64_t> revision, bool folder, bool saved) {
    storing_profile = storing_folder = false;
    const bool latest = revision && *revision == profile_revision;
    if (saved) {
        profile = std::move(saved_profile);
        preferences_error.clear();
        if (latest) {
            pending_profile = nullptr;
            clear_journal(*revision);
        }
    } else {
        preferences_error = ui_strings.value("error.preferences", "Preferences could not be saved");
        profile_retry_blocked = latest;
    }
    if (auto* model_change = folder_change(); folder && model_change && model_change->stage == FolderStage::Saving) {
        model_change->activate = saved;
        if (!saved) model_change->error = preferences_error;
        model_change->stage = FolderStage::ReadyToFinish;
    }
    store_preferences();
    input_changed = true;
    changed.notify_one();
}

bool Service::Impl::dispatch_operation(Clock::time_point& deadline) {
    if (auto* model_change = folder_change(); model_change && model_change->stage == FolderStage::ReadyToFinish) {
        model_change->stage = FolderStage::Finishing;
        deadline = Clock::now() + 10s;
        return engine.send({{"type", "finish_models"}, {"activate", model_change->activate}});
    }
    if (in_flight()) return true;
    if (locale_changed) {
        if (!engine.send({{"type", "locale"}, {"ui_strings", ui_strings}})) return false;
        locale_changed = false;
    }
    if (pending_models.is_object()) {
        auto request = std::exchange(pending_models, nullptr);
        operation = ModelsOperation{request.at("action").get<std::string>()};
        deadline = Clock::now() + 15s;
        return engine.send(request);
    }
    if (pending_preload.is_object()) {
        operation = PreloadOperation{};
        auto options = std::exchange(pending_preload, nullptr);
        model_loading = true;
        deadline = Clock::now() + 30s;
        return engine.send({{"type", "preload"}, {"options", std::move(options)}});
    }
    if (jobs.empty() || events.size() >= max_events) return true;
    auto& next = jobs.front();
    const auto status = launch_catalog && launch_catalog != catalog ? XSPEAK_MODEL_UNAVAILABLE : next.validate(catalog);
    if (status != XSPEAK_OK) {
        events.push_back(next.terminal(status));
        jobs.pop_front();
        return true;
    }
    operation = ActiveSynthesis{std::move(next), synthesis_timeouts};
    jobs.pop_front();
    auto& current = *synthesis();
    current.job.started = Clock::now();
    deadline = *current.job.started + (current.job.prepare_only() ? 30s : std::chrono::seconds(current.timeouts.first_audio_seconds));
    if (!current.job.prepare_only()) {
        preload_error.clear();
        const auto& selection = current.job.selection;
        model_loading = loaded_model != selection.model ||
            (!selection.format.empty() && loaded_format != selection.format);
    }
    return engine.send_frame(std::move(current.job.frame));
}

void Service::Impl::run() {
    {
        std::lock_guard lock(mutex);
        store_preferences();
    }
    auto deadline = Clock::now();
    auto idle_since = deadline;
    bool awaiting_first_synthesis = false;
    bool send_failed = false;
    const auto has_work = [&](bool can_deliver = true) {
        return (can_deliver && !jobs.empty()) || pending_models.is_object() || pending_preload.is_object();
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
    auto phase = Phase::Launch;
    while (true) {
        bool sample_memory;
        auto* current = synthesis();
        {
            std::unique_lock lock(mutex);
            const auto park = [&] { return mode != EngineMode::Enabled || park_requested; };
            const auto wake = [&] {
                return stopping || park() || input_changed || memory_sample_requested || send_failed || (phase == Phase::Launch && !storing_folder) ||
                    (phase == Phase::Sleeping && has_work()) ||
                    (phase == Phase::Ready && !in_flight() && (has_work(events.size() < max_events) || locale_changed)) ||
                    (cancellation && current && !current->cancel_sent);
            };
            const auto wait_until = phase == Phase::Launch || phase == Phase::Sleeping || (phase == Phase::Ready && !in_flight() && has_work()) ?
                Clock::time_point::max() : phase == Phase::Ready && !in_flight() ? idle_at() : deadline;
            if (wait_until == Clock::time_point::max()) changed.wait(lock, wake);
            else changed.wait_until(lock, wait_until, wake);
            if (stopping) break;
            input_changed = false;
            sample_memory = std::exchange(memory_sample_requested, false);
            if (park()) {
                park_requested = false;
                availability = Availability::Unavailable;
                effective_threads = 0;
                set_loaded_model({});
                preload_error.clear();
                lock.unlock();
                engine.stop();
                lock.lock();
                changed.wait(lock, [&] { return stopping || mode == EngineMode::Enabled; });
                if (stopping) break;
                phase = Phase::Launch;
                continue;
            }
            if (restarting() && (phase == Phase::Ready || phase == Phase::Sleeping)) {
                phase = Phase::Launch;
            }
            if (phase == Phase::Sleeping) {
                if (!has_work()) continue;
                phase = Phase::Launch;
            }
            if (phase == Phase::Launch && storing_folder) continue;
            if (phase == Phase::Ready && !in_flight() && !has_work() && !locale_changed &&
                !engine.failed() && Clock::now() >= idle_at()) {
                phase = Phase::Sleeping;
                availability = Availability::Sleeping;
                effective_threads = 0;
                set_loaded_model({});
                lock.unlock();
                engine.stop();
                continue;
            }
        }
        if (sample_memory && phase == Phase::Ready) {
            const auto resident_bytes = engine.resident_bytes();
            std::lock_guard lock(mutex);
            engine_resident_bytes = resident_bytes;
        }
        if (phase == Phase::Launch) {
            send_failed = false;
            Json init{{"type","init"}, {"root",root.u8string()}, {"protocol",protocol_version}};
            {
                std::lock_guard lock(mutex);
                if (!ui_strings.empty()) init["ui_strings"] = ui_strings;
                init["threads"] = requested_helper.threads;
                init["cache_mib"] = requested_helper.cache_mib;
                locale_changed = false;
                if (const auto path = profile.find("model_root"); path != profile.end() && path->is_string())
                    init["active_root"] = *path;
                else if (launch_catalog)
                    init["active_root"] = launch_catalog->path;
            }
            if (!engine.start() || !engine.send(init)) {
                reset(XSPEAK_ENGINE_LOST, EngineFailure::Launch);
                engine.stop();
                wait_for_retry();
                continue;
            }
            phase = Phase::Starting;
            deadline = Clock::now() + 10s;
        }

        std::uint64_t cancel;
        {
            std::lock_guard lock(mutex);
            cancel = cancellation;
        }
        const auto cancel_current = [&] {
            current->cancel_sent = true;
            deadline = Clock::now() + 3s;
            engine.send({{"type","cancel"}, {"id",current->job.id}});
        };
        if (current && cancel == current->job.id && !current->cancel_sent) cancel_current();

        bool malformed = false;
        auto input = engine.receive();
        for (auto& frame : input.frames) {
            if (!frame.samples.empty()) {
                if (!current || current->job.prepare_only() || frame.id != current->job.id || frame.offset != current->offset ||
                    !std::all_of(frame.samples.begin(), frame.samples.end(), [](float v) { return std::isfinite(v) && std::abs(v) <= 1.f; })) {
                    malformed = true; break;
                }
                if (!current->offset) {
                    std::lock_guard lock(mutex);
                    set_loaded_model(current->job.selection.model, current->job.selection.format);
                    model_loading = false;
                    awaiting_first_synthesis = false;
                }
                current->offset += frame.samples.size();
                if (current->cancel_sent) continue;
                deadline = Clock::now() + std::chrono::seconds(current->timeouts.audio_gap_seconds);
                if (current->offset > max_samples) {
                    current->output_limited = true;
                    cancel_current();
                } else if (current->job.delivery == XSPEAK_COMPLETE) {
                    current->complete.insert(current->complete.end(), frame.samples.begin(), frame.samples.end());
                } else if (!emit({current->job.client, current->job.id, XSPEAK_AUDIO, XSPEAK_OK, frame.offset, std::move(frame.samples)})) {
                    current->output_limited = true;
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
                    auto root_error = message.value("model_root_error", "");
                    auto version = message.value("engine_version", "");
                    auto phonon = message.value("phonon_version", "");
                    const auto threads = message.value("threads", 0u);
                    const auto cache = message.find("cache_mib");
                    std::lock_guard lock(mutex);
                    if (mode != EngineMode::Enabled || park_requested) continue;
                    if (!ready() || !catalog || catalog->entries != message["catalog"] || models.path != path)
                        confirm_catalog(path, message.at("catalog"));
                    models.error = std::move(root_error);
                    profile_retry_blocked = false;
                    if (journal == Journal::Failed) journal_profile();
                    else store_preferences();
                    phase = Phase::Ready;
                    idle_since = Clock::now();
                    awaiting_first_synthesis = false;
                    availability = Availability::Ready;
                    engine_failure = EngineFailure::None;
                    engine_version = std::move(version);
                    phonon_version = std::move(phonon);
                    effective_threads = threads;
                    engine_resident_bytes.reset();
                    engine_cache.reset();
                    if (cache != message.end() && cache->is_number_unsigned() && *cache <= 256u)
                        engine_cache = CacheStatus{0, cache->get<unsigned>()};
                    continue;
                }
                if (type == "preloaded") {
                    std::lock_guard lock(mutex);
                    if (!std::holds_alternative<PreloadOperation>(operation)) { malformed = true; break; }
                    const auto& model = message.at("loaded_model");
                    const auto& detail = message.at("detail");
                    if ((!model.is_null() && !model.is_string()) || (!detail.is_null() && !detail.is_string())) {
                        malformed = true; break;
                    }
                    operation = std::monostate{};
                    model_loading = false;
                    set_loaded_model(model.is_string() ? model.get<std::string>() : std::string{},
                                     string_field(message, "loaded_weight_format"));
                    preload_error = detail.is_string() ? detail.get<std::string>() : std::string{};
                    if (!preload_error.empty()) record_incident(IncidentSource::Model, XSPEAK_ENGINE_ERROR);
                    awaiting_first_synthesis = !loaded_model.empty() && preload_error.empty();
                    update_cache_usage(message);
                    idle_since = Clock::now();
                    continue;
                }
                if (type == "models" || type == "models_finished") {
                    std::lock_guard lock(mutex);
                    auto* model_change = folder_change();
                    if (!model_change) { malformed = true; break; }
                    if (type == "models") {
                        if (model_change->stage != FolderStage::Scanning) { malformed = true; break; }
                        const auto next = message.find("catalog");
                        if (next == message.end()) {
                            models.error = message.value("detail", "");
                        } else {
                            const auto& path = message.at("model_root");
                            if (!valid_catalog(*next) || !path.is_string()) { malformed = true; break; }
                            model_change->path = path.get<std::string>();
                            model_change->catalog = *next;
                            deadline = Clock::time_point::max();
                            if (model_change->action == "rescan") {
                                model_change->activate = true;
                                model_change->stage = FolderStage::ReadyToFinish;
                            } else {
                                model_change->stage = FolderStage::AwaitingSave;
                                store_preferences();
                            }
                            continue;
                        }
                    } else {
                        if (model_change->stage != FolderStage::Finishing) { malformed = true; break; }
                        if (model_change->activate) {
                            set_loaded_model({});
                            preload_error.clear();
                            awaiting_first_synthesis = false;
                            confirm_catalog(std::move(model_change->path), std::move(model_change->catalog));
                        }
                        models.error = std::move(model_change->error);
                    }
                    models.pending = false;
                    operation = std::monostate{};
                    continue;
                }
                if (!current || message.value("id", std::uint64_t(0)) != current->job.id) { malformed = true; break; }
                if (type == "prepared") {
                    if (current->job.mode == SynthesisMode::SpeakWithPreparedText && !current->cancel_sent)
                        emit({current->job.client, current->job.id, prepared_event, XSPEAK_OK, 0, {}, message.value("text", "")});
                    continue;
                }
                if (type != (current->job.prepare_only() ? "preview" : "done")) { malformed = true; break; }
                {
                    std::lock_guard lock(mutex);
                    const auto status = current->terminal_status(message);
                    auto detail = message.value(type == "preview" && status == XSPEAK_OK ? "text" : "detail", "");
                    if (status == XSPEAK_OUTPUT_LIMIT && detail.empty())
                        detail = ui_strings.value("error.audio_output_limit", "Audio delivery limit exceeded");
                    auto stats = message.value("stats", Json());
                    if (status == XSPEAK_ENGINE_ERROR)
                        record_incident(current->job.prepare_only() ? IncidentSource::Pronunciation : IncidentSource::Synthesis, status);
                    if (type == "done") {
                        const auto& model = message.at("loaded_model");
                        if (!model.is_null() && !model.is_string()) { malformed = true; break; }
                        auto actual_model = model.is_string() ? model.get<std::string>() : std::string{};
                        if (actual_model != loaded_model) awaiting_first_synthesis = false;
                        auto format = string_field(message, "loaded_weight_format");
                        if (format.empty()) format = string_field(stats, "weight_format");
                        set_loaded_model(std::move(actual_model), std::move(format));
                        model_loading = false;
                        update_cache_usage(message);
                    }
                    finish_synthesis(status, std::move(detail), std::move(stats));
                }
                current = nullptr;
                idle_since = Clock::now();
            } catch (const Json::exception&) {
                malformed = true;
                break;
            }
        }
        const bool disconnected = malformed || input.end != ChannelEnd::Open || send_failed ||
            (input.write_closed && !in_flight());
        if (disconnected || ((phase == Phase::Starting || in_flight()) && Clock::now() >= deadline)) {
            const auto status = disconnected ? XSPEAK_ENGINE_LOST :
                current && current->output_limited ? XSPEAK_OUTPUT_LIMIT : XSPEAK_TIMEOUT;
            reset(status, disconnected ? EngineFailure::Connection : EngineFailure::Timeout);
            engine.stop();
            phase = Phase::Launch;
            send_failed = false;
            if (disconnected) wait_for_retry();
            continue;
        }
        if (phase == Phase::Ready) {
            std::lock_guard lock(mutex);
            if (!restarting() && mode == EngineMode::Enabled && !park_requested)
                send_failed = !dispatch_operation(deadline);
        }
    }
    engine.stop();
}

Service::Service(fs::path engine, fs::path root, fs::path preferences, std::chrono::milliseconds idle_timeout,
                 Json ui_strings, EngineMode engine_mode, HelperSettings helper, std::shared_ptr<PreferenceWriter> writer)
    : impl_(std::make_unique<Impl>(std::move(engine), std::move(root), std::move(preferences),
                                  idle_timeout, std::move(ui_strings), engine_mode, helper, std::move(writer))) {
    impl_->worker = std::thread([state = impl_.get()] {
        try { state->run(); }
        catch (const std::exception&) {
            state->engine.stop();
            state->reset(XSPEAK_ENGINE_LOST, EngineFailure::Internal);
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
    if (impl_->writer) impl_->writer->flush();
}

std::uint32_t Service::request(int client, XSpeakRequest& request, const Json& defaults, SynthesisMode mode) {
    return handle_request(*this, client, request, defaults, ready(), mode);
}

std::uint32_t Service::submit(int client, std::string text, Json options, std::uint32_t delivery,
                              std::uint64_t& id, SynthesisMode mode) {
    if (!valid_text(text)) return XSPEAK_BAD_REQUEST;
    std::lock_guard lock(impl_->mutex);
    if (!impl_->ready()) return XSPEAK_UNAVAILABLE;
    if (impl_->models.pending || impl_->jobs.size() >= 8 || impl_->events.size() >= max_events) return XSPEAK_BUSY;
    const auto status = CatalogSelection(options).validate(impl_->catalog->entries);
    if (status != XSPEAK_OK) return status;
    auto job = encode_synthesis(client, impl_->next_id, std::move(text), std::move(options), delivery, mode);
    if (job.frame.empty()) return XSPEAK_BAD_REQUEST;
    job.validated_catalog = impl_->catalog;
    id = impl_->next_id++;
    impl_->jobs.push_back(std::move(job));
    impl_->changed.notify_one();
    return XSPEAK_OK;
}

std::uint32_t Service::validate_options(const Json& options, std::uint64_t* epoch) const {
    std::lock_guard lock(impl_->mutex);
    if (epoch) *epoch = impl_->failure_epoch;
    if (!impl_->ready()) return XSPEAK_UNAVAILABLE;
    if (impl_->models.pending) return XSPEAK_BUSY;
    return CatalogSelection(options).validate(impl_->catalog->entries);
}

bool Service::enqueue(SynthesisJob&& job, const Service& primary, std::uint64_t primary_epoch) {
    // Recovery can publish another catalog between the scheduler's decision and this handoff.
    std::lock_guard primary_lock(primary.impl_->mutex);
    std::unique_lock helper_lock(impl_->mutex, std::defer_lock);
    if (this != &primary) helper_lock.lock();
    if (primary.impl_->failure_epoch != primary_epoch || primary.impl_->catalog != job.validated_catalog ||
        impl_->catalog != job.validated_catalog || !impl_->ready() || impl_->models.pending ||
        impl_->jobs.size() >= 8 || impl_->events.size() >= max_events) return false;
    impl_->jobs.push_back(std::move(job));
    impl_->changed.notify_one();
    return true;
}

std::uint32_t Service::cancel(int client, std::uint64_t id) {
    std::lock_guard lock(impl_->mutex);
    const auto matches = [&](const auto& item) { return item.client == client && item.id == id; };
    const auto* active = impl_->synthesis();
    if (active && matches(active->job)) {
        impl_->cancellation = id;
    } else {
        const auto job = std::find_if(impl_->jobs.begin(), impl_->jobs.end(), matches);
        if (job != impl_->jobs.end()) {
            impl_->events.push_back(job->terminal(XSPEAK_CANCELLED));
            impl_->jobs.erase(job);
            return XSPEAK_OK;
        }
        const auto result = std::find_if(impl_->events.begin(), impl_->events.end(), [&](const Event& event) {
            return matches(event) && (event.kind == XSPEAK_DONE || event.kind == preview_event);
        });
        if (result == impl_->events.end()) return XSPEAK_NOT_FOUND;
        result->status = XSPEAK_CANCELLED;
        result->detail.clear();
    }
    const auto undelivered = [&](const Event& event) {
        return matches(event) && (event.kind == XSPEAK_AUDIO || event.kind == prepared_event);
    };
    impl_->events.erase(std::remove_if(impl_->events.begin(), impl_->events.end(), undelivered), impl_->events.end());
    impl_->changed.notify_one();
    return XSPEAK_OK;
}

bool Service::request_queued(int client, std::uint64_t id) const {
    std::lock_guard lock(impl_->mutex);
    return std::any_of(impl_->jobs.begin(), impl_->jobs.end(),
        [&](const SynthesisJob& job) { return job.client == client && job.id == id; });
}

std::vector<Event> Service::drain() {
    std::deque<Event> pending;
    {
        std::lock_guard lock(impl_->mutex);
        pending.swap(impl_->events);
        if (pending.size() >= max_events) impl_->changed.notify_one();
    }
    return {std::make_move_iterator(pending.begin()), std::make_move_iterator(pending.end())};
}

std::optional<Event> Service::take_event() {
    std::lock_guard lock(impl_->mutex);
    if (impl_->events.empty()) return std::nullopt;
    auto event = std::move(impl_->events.front());
    impl_->events.pop_front();
    if (impl_->events.size() == max_events - 1) impl_->changed.notify_one();
    return event;
}

CatalogPtr Service::catalog_snapshot() const {
    std::lock_guard lock(impl_->mutex);
    return impl_->catalog;
}
Json Service::catalog() const {
    const auto snapshot = catalog_snapshot();
    return snapshot ? snapshot->entries : Json();
}
std::uint64_t Service::catalog_revision() const {
    std::lock_guard lock(impl_->mutex);
    return impl_->catalog_revision;
}
ModelsFolder Service::models_folder() const { std::lock_guard lock(impl_->mutex); return impl_->models; }
ModelStatus Service::model_status() const {
    std::lock_guard lock(impl_->mutex);
    const auto state = impl_->model_loading || impl_->pending_preload.is_object() ? ModelState::Loading :
        impl_->loaded_model.empty() ? ModelState::Unloaded : ModelState::Ready;
    return {state, impl_->preload_error, impl_->loaded_model, impl_->loaded_format};
}
EngineStatus Service::engine_status(std::uint64_t* epoch) const {
    std::lock_guard lock(impl_->mutex);
    if (epoch) *epoch = impl_->failure_epoch;
    const bool running = impl_->ready() && !impl_->sleeping() && !impl_->engine.failed();
    return {impl_->ready(), impl_->restarting(), impl_->can_restart(), impl_->mode, impl_->sleeping(),
            impl_->can_change_mode(), impl_->engine_version, impl_->phonon_version, impl_->effective_threads,
            impl_->engine_failure, running ? impl_->engine_resident_bytes : std::nullopt,
            running ? impl_->engine_cache : std::nullopt};
}
void Service::request_engine_memory_sample() {
    std::lock_guard lock(impl_->mutex);
    if (!impl_->ready() || impl_->sleeping() || impl_->memory_sample_requested) return;
    impl_->memory_sample_requested = true;
    impl_->changed.notify_one();
}
bool Service::restart_engine() {
    std::lock_guard lock(impl_->mutex);
    if (!impl_->can_restart()) return false;
    impl_->availability = Availability::Restarting;
    impl_->effective_threads = 0;
    impl_->set_loaded_model({});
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
    impl_->availability = Availability::Unavailable;
    impl_->park_requested |= mode != EngineMode::Enabled;
    impl_->effective_threads = 0;
    impl_->set_loaded_model({});
    impl_->preload_error.clear();
    impl_->input_changed = true;
    impl_->changed.notify_one();
    return true;
}
void Service::set_helper_settings(HelperSettings settings) {
    std::lock_guard lock(impl_->mutex);
    impl_->requested_helper = settings;
}
void Service::set_launch_catalog(CatalogPtr catalog) {
    std::lock_guard lock(impl_->mutex);
    impl_->launch_catalog = std::move(catalog);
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
    if (impl_->idle_timeout == timeout) return;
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
    if (!impl_->ready()) return XSPEAK_UNAVAILABLE;
    if (impl_->models.pending || impl_->synthesis() || std::holds_alternative<PreloadOperation>(impl_->operation) ||
        !impl_->jobs.empty()) return XSPEAK_BUSY;
    using Action = ModelsAction;
    const char* name = action == Action::Apply ? "apply" : action == Action::Default ? "default" :
                       "rescan";
    impl_->pending_models = Json{{"type","models"},{"action",name}};
    if (action == Action::Apply) impl_->pending_models["root"] = std::move(path);
    impl_->models.pending = true;
    impl_->models.error.clear();
    impl_->changed.notify_one();
    return XSPEAK_OK;
}
Json Service::profile() const {
    std::lock_guard lock(impl_->mutex);
    return impl_->effective_profile();
}
void Service::save_profile(Json profile) {
    std::lock_guard lock(impl_->mutex);
    if (!profile.is_object()) return;
    profile.erase("model_root");
    impl_->pending_profile = std::move(profile);
    ++impl_->profile_revision;
    impl_->profile_retry_blocked = false;
    if (impl_->pending_path.empty()) impl_->store_preferences();
    else impl_->journal_profile();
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
    if (impl_->journal == Journal::Failed || impl_->journal_cleanup_failed)
        return impl_->ui_strings.value("error.preferences", "Preferences could not be saved");
    return impl_->preferences_error;
}
bool Service::ready() const { std::lock_guard lock(impl_->mutex); return impl_->ready(); }
bool Service::busy() const {
    std::lock_guard lock(impl_->mutex);
    return impl_->models.pending || impl_->synthesis() != nullptr || !impl_->jobs.empty();
}

struct EnginePool::Impl {
    struct Assignment {
        int client;
        std::uint64_t id;
    };

    fs::path executable, root;
    Json ui_strings;
    std::unique_ptr<Service> secondary;
    CatalogPtr secondary_launch_catalog;
    std::deque<SynthesisJob> queue;
    std::uint64_t primary_failure_epoch = 0;
    std::size_t next_source = 0;
    std::array<std::optional<Assignment>, 2> active;
    std::deque<Event> events;
    std::uint64_t next_id = 1;
    HelperSettings helper, requested_helper;
    unsigned limit, requested_limit;
    SynthesisTimeouts timeouts;
    ModelPolicy policy;
    std::optional<std::chrono::milliseconds> primary_idle = Service::default_idle_timeout;

    Impl(fs::path executable, fs::path root, Json strings, HelperSettings helper, unsigned limit)
        : executable(std::move(executable)), root(std::move(root)), ui_strings(std::move(strings)),
          helper(helper), requested_helper(helper), limit(limit), requested_limit(limit) {}

    bool needs_secondary(const SynthesisJob& job) const {
        return job.secondary_only || job.selection.model != policy.default_model;
    }
    unsigned active_count() const { return unsigned(active[0].has_value()) + unsigned(active[1].has_value()); }
};

EnginePool::EnginePool(fs::path engine, fs::path root, fs::path preferences, Json ui_strings,
                       EngineMode mode, HelperSettings helper, unsigned synthesis_limit,
                       std::shared_ptr<PreferenceWriter> writer)
    : primary_(engine, root, std::move(preferences), Service::default_idle_timeout, ui_strings, mode,
               helper, std::move(writer)),
      impl_(std::make_unique<Impl>(std::move(engine), std::move(root), std::move(ui_strings),
                                  helper, synthesis_limit)) {}

EnginePool::~EnginePool() = default;

bool EnginePool::secondary_available(const EngineStatus& primary) const {
    if (primary.mode != EngineMode::Enabled || primary.restarting || !impl_->secondary ||
        !(impl_->policy.allow_secondary || impl_->limit == 2) || !impl_->secondary->ready()) return false;
    const auto folder = primary_.models_folder();
    return !folder.pending && impl_->secondary->catalog_snapshot() == primary_.catalog_snapshot();
}

std::uint32_t EnginePool::request(int client, XSpeakRequest& request, const Json& defaults) {
    const bool request_ready = primary_.ready() || secondary_available(primary_.engine_status());
    return handle_request(*this, client, request, defaults, request_ready);
}

EnginePool::Route EnginePool::route(const Json& options, bool preview) const {
    const auto& model = options.at("model").get_ref<const std::string&>();
    const bool alternate = model != impl_->policy.default_model;
    std::uint64_t epoch;
    auto status = primary_.validate_options(options, &epoch);
    const bool fallback = status == XSPEAK_UNAVAILABLE;
    if (fallback && (!secondary_available(primary_.engine_status()) || (!alternate && (impl_->limit != 2 || preview))))
        return {XSPEAK_UNAVAILABLE, false, epoch};
    if (!impl_->policy.permits(model)) return {XSPEAK_MODEL_UNAVAILABLE, false, epoch};
    if (fallback) status = impl_->secondary->validate_options(options);
    return {status, fallback, epoch};
}

std::uint32_t EnginePool::submit(int client, std::string text, Json options, std::uint32_t delivery,
                                 std::uint64_t& id, SynthesisMode mode) {
    if (!valid_text(text)) return XSPEAK_BAD_REQUEST;
    const auto model = options.value("model", impl_->policy.default_model);
    options["model"] = model;
    options["weight_format"] = impl_->policy.weight_format;
    const auto destination = route(options, mode == SynthesisMode::PrepareOnly);
    account_primary_failure(destination.primary_epoch);
    if (destination.status != XSPEAK_OK) return destination.status;
    if (impl_->queue.size() >= 8 || impl_->events.size() >= max_events) return XSPEAK_BUSY;
    auto job = encode_synthesis(client, impl_->next_id, std::move(text), std::move(options), delivery, mode);
    if (job.frame.empty()) return XSPEAK_BAD_REQUEST;
    job.secondary_only = destination.secondary_only;
    id = impl_->next_id++;
    impl_->queue.push_back(std::move(job));
    return XSPEAK_OK;
}

std::uint32_t EnginePool::cancel(int client, std::uint64_t id) {
    const auto matches = [&](const SynthesisJob& job) { return job.client == client && job.id == id; };
    const auto queued = std::find_if(impl_->queue.begin(), impl_->queue.end(), matches);
    if (queued != impl_->queue.end()) {
        impl_->events.push_back(queued->terminal(XSPEAK_CANCELLED));
        impl_->queue.erase(queued);
        return XSPEAK_OK;
    }
    for (std::size_t lane = 0; lane < impl_->active.size(); ++lane) {
        const auto& assignment = impl_->active[lane];
        if (assignment && assignment->client == client && assignment->id == id) {
            auto& service = lane == 0 ? primary_ : *impl_->secondary;
            return service.cancel(client, assignment->id);
        }
    }
    return XSPEAK_NOT_FOUND;
}

bool EnginePool::request_queued(int client, std::uint64_t id) const {
    if (std::any_of(impl_->queue.begin(), impl_->queue.end(),
        [&](const SynthesisJob& job) { return job.client == client && job.id == id; })) return true;
    for (std::size_t lane = 0; lane < impl_->active.size(); ++lane) {
        const auto& assignment = impl_->active[lane];
        if (assignment && assignment->client == client && assignment->id == id) {
            const auto& service = lane == 0 ? primary_ : *impl_->secondary;
            return service.request_queued(client, assignment->id);
        }
    }
    return false;
}

void EnginePool::advance() { dispatch(); }

void EnginePool::account_primary_failure(std::uint64_t epoch) {
    if (epoch == impl_->primary_failure_epoch) return;
    impl_->primary_failure_epoch = epoch;
    auto& queue = impl_->queue;
    for (auto job = queue.begin(); job != queue.end();) {
        if (impl_->needs_secondary(*job)) { ++job; continue; }
        impl_->events.push_back(job->terminal(XSPEAK_ENGINE_LOST));
        job = queue.erase(job);
    }
}

std::optional<Event> EnginePool::next_event() {
    // Give each auxiliary and the scheduler's own terminal events a turn.
    constexpr std::size_t sources = 3;
    for (std::size_t i = 0; i < sources; ++i) {
        const auto source = (impl_->next_source + i) % sources;
        if (source == 2) {
            if (impl_->events.empty()) continue;
            auto event = std::move(impl_->events.front());
            impl_->events.pop_front();
            impl_->next_source = 0;
            return event;
        }
        if (source == 1 && !impl_->secondary) continue;
        auto& service = source == 0 ? primary_ : *impl_->secondary;
        auto& assignment = impl_->active[source];
        while (auto event = service.take_event()) {
            if (!assignment || event->id != assignment->id || event->client != assignment->client) continue;
            if (event->kind == XSPEAK_DONE || event->kind == preview_event) assignment.reset();
            impl_->next_source = (source + 1) % sources;
            return event;
        }
    }
    return std::nullopt;
}

std::vector<Event> EnginePool::drain() {
    std::vector<Event> events;
    while (auto event = next_event()) events.push_back(std::move(*event));
    dispatch();
    return events;
}

void EnginePool::dispatch() {
    std::uint64_t epoch;
    const auto primary = primary_.engine_status(&epoch);
    account_primary_failure(epoch);
    if (primary.mode != EngineMode::Enabled) return;
    if (!impl_->queue.empty() && impl_->active_count() == 0 && primary.sleeping) {
        const auto secondary = impl_->secondary ? std::optional{impl_->secondary->engine_status()} : std::nullopt;
        if (!secondary || secondary->sleeping || secondary->mode != EngineMode::Enabled)
            apply_engine_settings();
    }

    const auto catalog = primary_.catalog_snapshot();
    if (!catalog) return;
    if (impl_->secondary && !impl_->active[1] && impl_->secondary_launch_catalog != catalog)
        park_secondary();

    bool secondary_needed = false;
    auto& jobs = impl_->queue;
    for (auto job = jobs.begin(); job != jobs.end() && impl_->active_count() < impl_->limit;) {
        const bool other_model = impl_->needs_secondary(*job);
        if (!other_model && !primary.ready) {
            impl_->events.push_back(job->terminal(XSPEAK_ENGINE_LOST));
            job = jobs.erase(job);
            continue;
        }
        const auto lane = other_model || (impl_->active[0] && !job->prepare_only()) ? 1u : 0u;
        if (impl_->active[lane]) { ++job; continue; }
        auto status = impl_->policy.permits(job->selection.model) ? job->validate(catalog) : XSPEAK_MODEL_UNAVAILABLE;
        if (lane == 1 && status == XSPEAK_OK) {
            secondary_needed = true;
            status = prepare_secondary(catalog);
            if (status == XSPEAK_BUSY) { ++job; continue; }
        }
        if (status != XSPEAK_OK) {
            impl_->events.push_back(job->terminal(status));
            job = jobs.erase(job);
            continue;
        }
        auto& service = lane == 0 ? primary_ : *impl_->secondary;
        if (lane == 0) primary_.set_idle_timeout(std::nullopt);
        const Impl::Assignment assignment{job->client, job->id};
        if (!service.enqueue(std::move(*job), primary_, epoch)) { ++job; continue; }
        impl_->active[lane] = assignment;
        job = jobs.erase(job);
    }
    if (!impl_->active[0] && std::none_of(jobs.begin(), jobs.end(),
        [&](const SynthesisJob& job) { return !impl_->needs_secondary(job); }))
        primary_.set_idle_timeout(impl_->primary_idle);
    if (impl_->secondary && !impl_->active[1]) {
        const auto model = impl_->secondary->model_status();
        const auto can_reuse = [&](const SynthesisJob& job) {
            return job.selection.model == model.loaded_model &&
                (impl_->needs_secondary(job) || (impl_->limit == 2 && !job.prepare_only()));
        };
        if (jobs.empty() && model.state == ModelState::Unloaded) park_secondary();
        else if (!secondary_needed) {
            const auto idle = impl_->policy.allow_secondary ? impl_->policy.secondary_idle : 0ms;
            impl_->secondary->set_idle_timeout(std::any_of(jobs.begin(), jobs.end(), can_reuse) ? std::nullopt : idle);
        }
    }
}

Json EnginePool::catalog() const {
    auto catalog = primary_.catalog();
    if (!catalog.is_object()) return catalog;
    for (auto& model : catalog.at("models")) {
        const bool available = model_has_format(model, impl_->policy.weight_format);
        model["available_languages"] = Json::array();
        if (available)
            for (const auto& language : model.at("languages"))
                if (language_has_voice(catalog.at("voices"), language.get_ref<const std::string&>()))
                    model["available_languages"].push_back(language);
        model["available"] = available;
        model["format"] = available ? impl_->policy.weight_format : "";
    }
    catalog["allow_secondary_model"] = impl_->policy.allow_secondary;
    catalog["default_model"] = impl_->policy.default_model;
    catalog["weight_format"] = impl_->policy.weight_format;
    catalog["default_model_ready"] =
        route({{"model", impl_->policy.default_model}, {"weight_format", impl_->policy.weight_format}}).status == XSPEAK_OK;
    return catalog;
}

ModelStatus EnginePool::secondary_model_status() const {
    return impl_->secondary ? impl_->secondary->model_status() : ModelStatus{ModelState::Unloaded, {}, {}, {}};
}

EngineStatus EnginePool::engine_status() const {
    auto status = primary_.engine_status();
    status.can_restart = status.can_restart && !busy();
    status.can_change_mode = status.can_change_mode && !busy();
    status.synthesis_limit = impl_->limit;
    if (impl_->secondary) {
        const auto extra = impl_->secondary->engine_status();
        if (extra.ready && !extra.sleeping) {
            if (!status.ready || status.sleeping) {
                status.threads = extra.threads;
                status.resident_bytes = extra.resident_bytes;
                status.cache = extra.cache;
            } else {
                if (status.resident_bytes && extra.resident_bytes) *status.resident_bytes += *extra.resident_bytes;
                else status.resident_bytes.reset();
                if (status.cache && extra.cache && status.cache->budget_mib == extra.cache->budget_mib) {
                    status.cache->used_bytes += extra.cache->used_bytes;
                    ++status.cache->helpers;
                } else status.cache.reset();
            }
            status.sleeping = false;
        }
    }
    return status;
}

void EnginePool::request_engine_memory_sample() {
    primary_.request_engine_memory_sample();
    if (impl_->secondary) impl_->secondary->request_engine_memory_sample();
}

void EnginePool::apply_engine_settings() {
    impl_->helper = impl_->requested_helper;
    impl_->limit = impl_->requested_limit;
    primary_.set_helper_settings(impl_->helper);
    if (impl_->secondary) impl_->secondary->set_helper_settings(impl_->helper);
}

std::uint32_t EnginePool::prepare_secondary(const CatalogPtr& catalog) {
    if (!impl_->secondary) {
        impl_->secondary = std::make_unique<Service>(impl_->executable, impl_->root, fs::path{},
            Service::default_idle_timeout, impl_->ui_strings, EngineMode::Suspended, impl_->helper);
        impl_->secondary->set_synthesis_timeouts(impl_->timeouts);
    }
    auto& secondary = *impl_->secondary;
    secondary.set_idle_timeout(std::nullopt);
    const auto status = secondary.engine_status();
    if (status.mode != EngineMode::Enabled) {
        secondary.set_launch_catalog(catalog);
        impl_->secondary_launch_catalog = catalog;
        secondary.set_engine_mode(EngineMode::Enabled);
        return XSPEAK_BUSY;
    }
    if (!status.ready) return status.failure == EngineFailure::None ? XSPEAK_BUSY : XSPEAK_ENGINE_LOST;
    return secondary.catalog_snapshot() == catalog ? XSPEAK_OK : XSPEAK_MODEL_UNAVAILABLE;
}

void EnginePool::park_secondary() {
    if (!impl_->secondary) return;
    if (!impl_->active[1] && impl_->secondary->engine_status().failure == EngineFailure::Internal)
        impl_->secondary.reset();
    else
        impl_->secondary->set_engine_mode(EngineMode::Suspended);
}

bool EnginePool::restart_engine() {
    if (busy() || !primary_.engine_status().can_restart) return false;
    apply_engine_settings();
    park_secondary();
    return primary_.restart_engine();
}

bool EnginePool::set_engine_mode(EngineMode mode) {
    if (busy()) return false;
    if (mode == EngineMode::Enabled) apply_engine_settings();
    if (!primary_.set_engine_mode(mode)) return false;
    if (mode != EngineMode::Enabled) park_secondary();
    return true;
}

void EnginePool::set_helper_settings(HelperSettings settings) { impl_->requested_helper = settings; }
void EnginePool::set_synthesis_limit(unsigned limit) { impl_->requested_limit = limit; }
bool EnginePool::settings_pending() const {
    return impl_->requested_helper.threads != impl_->helper.threads ||
        impl_->requested_helper.cache_mib != impl_->helper.cache_mib || impl_->requested_limit != impl_->limit;
}

void EnginePool::set_synthesis_timeouts(SynthesisTimeouts timeouts) {
    impl_->timeouts = timeouts;
    primary_.set_synthesis_timeouts(timeouts);
    if (impl_->secondary) impl_->secondary->set_synthesis_timeouts(timeouts);
}

std::vector<Incident> EnginePool::recent_incidents() const {
    auto incidents = primary_.recent_incidents();
    if (impl_->secondary) {
        const auto secondary = impl_->secondary->recent_incidents();
        incidents.insert(incidents.end(), secondary.begin(), secondary.end());
        std::stable_sort(incidents.begin(), incidents.end(), [](const Incident& a, const Incident& b) {
            return a.time > b.time;
        });
        if (incidents.size() > 8) incidents.resize(8);
    }
    return incidents;
}

void EnginePool::set_idle_timeout(std::optional<std::chrono::milliseconds> timeout) {
    impl_->primary_idle = timeout;
    if (!impl_->active[0]) primary_.set_idle_timeout(timeout);
}

void EnginePool::set_model_policy(ModelPolicy policy) {
    // Settle requests bound to the previous primary before adopting recovered defaults.
    std::uint64_t epoch;
    primary_.engine_status(&epoch);
    account_primary_failure(epoch);
    const bool format_changed = policy.weight_format != impl_->policy.weight_format;
    if (format_changed ||
        policy.default_model != impl_->policy.default_model ||
        (!policy.allow_secondary && impl_->policy.allow_secondary)) park_secondary();
    impl_->policy = std::move(policy);
    if (format_changed && primary_.model_status().state == ModelState::Ready) restart_engine();
}

void EnginePool::schedule_preload(Json options) {
    if (options.is_object()) options["weight_format"] = impl_->policy.weight_format;
    primary_.schedule_preload(std::move(options));
}

std::uint32_t EnginePool::configure_models(ModelsAction action, std::string path) {
    if (busy()) return XSPEAK_BUSY;
    const auto status = primary_.configure_models(action, std::move(path));
    if (status == XSPEAK_OK) park_secondary();
    return status;
}

void EnginePool::set_ui_strings(Json strings) {
    impl_->ui_strings = std::move(strings);
    primary_.set_ui_strings(impl_->ui_strings);
    if (impl_->secondary) impl_->secondary->set_ui_strings(impl_->ui_strings);
}

bool EnginePool::busy() const {
    return !impl_->queue.empty() || impl_->active_count() != 0 || primary_.busy();
}
}
