#pragma once

#include "process.hpp"
#include "xspeech_speak.h"

#include <chrono>
#include <cstddef>
#include <optional>
#include <utility>

namespace xspeak {
struct Event {
    int client;
    std::uint64_t id;
    std::uint32_t kind;
    std::uint32_t status = XSPEAK_OK;
    std::uint64_t offset = 0;
    std::vector<float> samples;
    std::string detail;
    Json stats;
    double queue_ms = -1.;
};

constexpr std::uint32_t prepared_event = 3;
constexpr std::uint32_t preview_event = 4;
constexpr std::size_t max_samples = XSPEAK_SAMPLE_RATE * 60;

enum class ModelsAction { Apply, Default, Rescan };

struct ModelsFolder {
    std::string path;
    std::string error;
    bool pending = false;
};

enum class ModelState { Unloaded, Loading, Ready };
struct ModelStatus {
    ModelState state;
    std::string error;
    std::string loaded_model;
    std::string weight_format;
};

enum class EngineMode { Enabled, Suspended, Disabled };
enum class EngineFailure { None, Launch, Connection, Timeout, Internal };
struct HelperSettings {
    unsigned threads = 2;
    unsigned cache_mib = 16;
};

struct CacheStatus {
    std::uint64_t used_bytes;
    unsigned budget_mib;
    unsigned helpers = 1;
};

struct EngineStatus {
    bool ready;
    bool restarting;
    bool can_restart;
    EngineMode mode;
    bool sleeping;
    bool can_change_mode;
    std::string version;
    std::string phonon_version;
    unsigned threads;
    EngineFailure failure;
    std::optional<std::uint64_t> resident_bytes;
    std::optional<CacheStatus> cache;
    unsigned synthesis_limit = 1;
};

enum class IncidentSource { Engine, Model, Synthesis, Pronunciation };
struct Incident {
    std::chrono::system_clock::time_point time;
    IncidentSource source;
    std::uint32_t status;
};

template<typename T>
struct SynthesisRange {
    T minimum, maximum;
    constexpr bool contains(T value) const { return value >= minimum && value <= maximum; }
};

namespace synthesis_limits {
inline constexpr SynthesisRange<float> temperature{0.f, 2.f}, guidance{1.f, 5.f};
inline constexpr SynthesisRange<float> duration{-.5f, .5f}, gain{-24.f, 12.f};
inline constexpr SynthesisRange<int> tokens{1, 200};
}

namespace synthesis_defaults {
inline constexpr float temperature = 0.3f, guidance = 1.f, duration = 0.f, gain = 0.f;
inline constexpr std::uint64_t seed = 42;
inline constexpr int tokens = 50;
}

struct SynthesisTimeouts {
    int first_audio_seconds = 6;
    int audio_gap_seconds = 3;
};

enum class SynthesisMode { Speak, SpeakWithPreparedText, PrepareOnly };

struct SynthesisJob;
struct InstalledCatalog;
class PreferenceWriter;

class Service {
public:
    static constexpr auto default_idle_timeout = std::chrono::minutes(5);
    Service(fs::path engine, fs::path root, fs::path preferences = {},
            std::chrono::milliseconds idle_timeout = default_idle_timeout, Json ui_strings = Json::object(),
            EngineMode engine_mode = EngineMode::Enabled, HelperSettings helper = {},
            std::shared_ptr<PreferenceWriter> writer = {});
    ~Service();
    Service(const Service&) = delete;
    Service& operator=(const Service&) = delete;

    std::uint32_t request(int client, XSpeakRequest& request, const Json& defaults,
                          SynthesisMode mode = SynthesisMode::Speak);
    std::uint32_t submit(int client, std::string text, Json options, std::uint32_t delivery,
                         std::uint64_t& id, SynthesisMode mode = SynthesisMode::Speak);
    std::uint32_t cancel(int client, std::uint64_t id);
    bool request_queued(int client, std::uint64_t id) const;
    std::vector<Event> drain();
    Json catalog() const;
    std::uint64_t catalog_revision() const;
    ModelsFolder models_folder() const;
    ModelStatus model_status() const;
    EngineStatus engine_status(std::uint64_t* epoch = nullptr) const;
    void request_engine_memory_sample();
    bool restart_engine();
    bool set_engine_mode(EngineMode mode);
    void set_helper_settings(HelperSettings settings);
    void set_synthesis_timeouts(SynthesisTimeouts timeouts);
    std::vector<Incident> recent_incidents() const;
    void set_idle_timeout(std::optional<std::chrono::milliseconds> timeout);
    void schedule_preload(Json options);
    std::uint32_t configure_models(ModelsAction action, std::string path = {});
    Json profile() const;
    void save_profile(Json profile);
    void set_ui_strings(Json strings);
    std::string preferences_error() const;
    bool ready() const;
    bool busy() const;

private:
    friend class EnginePool;
    std::optional<Event> take_event();
    std::uint32_t validate_options(const Json& options, std::uint64_t* epoch = nullptr) const;
    std::shared_ptr<const InstalledCatalog> catalog_snapshot() const;
    void set_launch_catalog(std::shared_ptr<const InstalledCatalog> catalog);
    bool enqueue(SynthesisJob&& job, const Service& primary, std::uint64_t primary_epoch);
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

bool language_has_voice(const Json& voices, const std::string& language);
bool model_has_format(const Json& model, const std::string& format);

struct ModelPolicy {
    std::string default_model = "phonon-40m-en";
    std::string weight_format = "q8";
    bool allow_secondary = false;
    std::optional<std::chrono::milliseconds> secondary_idle = std::chrono::milliseconds(0);

    bool permits(const std::string& model) const { return allow_secondary || model == default_model; }
};

// The provider calls this scheduler on the XPLM thread. Each Service owns its
// own worker thread, process, deadlines and audio buffer.
class EnginePool {
public:
    EnginePool(fs::path engine, fs::path root, fs::path preferences, Json ui_strings,
               EngineMode mode, HelperSettings helper, unsigned synthesis_limit,
               std::shared_ptr<PreferenceWriter> writer = {});
    ~EnginePool();

    std::uint32_t request(int client, XSpeakRequest& request, const Json& defaults);
    std::uint32_t submit(int client, std::string text, Json options, std::uint32_t delivery,
                         std::uint64_t& id, SynthesisMode mode = SynthesisMode::Speak);
    std::uint32_t cancel(int client, std::uint64_t id);
    bool request_queued(int client, std::uint64_t id) const;
    void advance();
    std::optional<Event> next_event();
    std::vector<Event> drain();
    Json catalog() const;
    Json installed_catalog() const { return primary_.catalog(); }
    std::uint64_t catalog_revision() const { return primary_.catalog_revision(); }
    ModelsFolder models_folder() const { return primary_.models_folder(); }
    ModelStatus model_status() const { return primary_.model_status(); }
    ModelStatus secondary_model_status() const;
    EngineStatus engine_status() const;
    void request_engine_memory_sample();
    bool restart_engine();
    bool set_engine_mode(EngineMode mode);
    void set_helper_settings(HelperSettings settings);
    void set_synthesis_limit(unsigned limit);
    bool settings_pending() const;
    void set_synthesis_timeouts(SynthesisTimeouts timeouts);
    std::vector<Incident> recent_incidents() const;
    void set_idle_timeout(std::optional<std::chrono::milliseconds> timeout);
    void set_model_policy(ModelPolicy policy);
    void schedule_preload(Json options);
    std::uint32_t configure_models(ModelsAction action, std::string path = {});
    Json profile() const { return primary_.profile(); }
    void save_profile(Json profile) { primary_.save_profile(std::move(profile)); }
    void set_ui_strings(Json strings);
    std::string preferences_error() const { return primary_.preferences_error(); }
    bool ready() const { return primary_.ready(); }
    bool busy() const;

private:
    struct Impl;
    Service primary_;
    std::unique_ptr<Impl> impl_;
    struct Route {
        std::uint32_t status;
        bool secondary_only;
        std::uint64_t primary_epoch;
    };

    Route route(const Json& options, bool preview = false) const;
    bool secondary_available(const EngineStatus& primary) const;
    void account_primary_failure(std::uint64_t epoch);
    void dispatch();
    void apply_engine_settings();
    std::uint32_t prepare_secondary(const std::shared_ptr<const InstalledCatalog>& catalog);
    void park_secondary();
};
}
