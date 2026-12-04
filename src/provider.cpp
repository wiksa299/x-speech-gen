#include "folder_picker.hpp"
#include "locale.hpp"
#include "player.hpp"
#include "plugin.hpp"
#include "speech_profile.hpp"
#include "preference_writer.hpp"
#include "ui_feedback.hpp"
#include "window.hpp"

#include <XPLMDataAccess.h>
#include <XPLMMenus.h>
#include <XPLMProcessing.h>
#include <XPLMUtilities.h>
#include <imgui_internal.h>
#include <misc/cpp/imgui_stdlib.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <deque>
#include <fstream>
#include <future>
#include <limits>
#include <memory>
#include <map>
#include <optional>
#include <thread>
#include <tuple>
#include <type_traits>
#include <utility>

namespace {
using namespace xspeak;
Locale ui;
constexpr int local_client = -100;
using Clock = std::chrono::steady_clock;
constexpr auto memory_sample_interval = std::chrono::seconds(2);
constexpr auto card_flags = ImGuiChildFlags_AlwaysUseWindowPadding | ImGuiChildFlags_AutoResizeY;
constexpr float paired_engine_fields_min_width = 430.f;
constexpr float paired_model_fields_min_width = 470.f;
constexpr ImVec4 primary_button{0.16f, 0.36f, 0.57f, 1.f};
constexpr ImVec4 enable_button{0.18f, 0.34f, 0.27f, 1.f};
constexpr ImVec4 disable_button{0.40f, 0.23f, 0.25f, 1.f};
constexpr std::array cache_choices{0u, 16u, 32u, 64u, 256u};
constexpr std::uint64_t bytes_per_mib = 1024 * 1024;
constexpr ImU32 status_green = IM_COL32(135, 211, 164, 255);
constexpr ImU32 status_gray = IM_COL32(137, 147, 159, 255);

struct SpokenLanguage {
    const char* code;
    const char* name;
    const char* sample;
};
constexpr SpokenLanguage languages[] = {
    {"en", "language.en", "The cabin is ready for departure."},
    {"fr", "language.fr", "La cabine est prête pour le départ."},
    {"es", "language.es", "La cabina está lista para la salida."},
    {"de", "language.de", "Die Kabine ist bereit für den Abflug."},
    {"pt", "language.pt", "A cabine está pronta para a partida."},
};

const char* model_key(const std::string& id) {
    if (id == "phonon-31m-en") return "model.en31";
    if (id == "phonon-40m-en") return "model.en40";
    if (id == "phonon-40m-multilingual") return "model.multi";
    return "voice.model";
}

std::string model_with_format(const std::string& id, const std::string& format) {
    std::string label = ui.text(model_key(id));
    if (format == "q8") label += " · Q8";
    if (format == "safetensors") label += " · F32";
    return label;
}

std::string engine_memory_text(std::optional<std::uint64_t> bytes) {
    if (!bytes) return "—";
    const auto mib = (*bytes + bytes_per_mib / 2) / bytes_per_mib;
    return ui.format("engine.memory_value", {{"size", std::to_string(mib)}});
}

std::string cache_status_text(const std::optional<CacheStatus>& cache) {
    if (!cache) return "—";
    return ui.format("engine.cache_value", {
        {"used", std::to_string((cache->used_bytes + bytes_per_mib / 2) / bytes_per_mib)},
        {"limit", std::to_string(cache->budget_mib * cache->helpers)}});
}

std::string local_time(std::chrono::system_clock::time_point point) {
    const auto time = std::chrono::system_clock::to_time_t(point);
    char label[16]{};
    std::tm local{};
#ifdef _WIN32
    if (localtime_s(&local, &time) == 0)
#else
    if (localtime_r(&time, &local))
#endif
        std::strftime(label, sizeof(label), "%H:%M:%S", &local);
    return label;
}

const char* model_state_key(ModelState state) {
    if (state == ModelState::Ready) return "models.ready";
    if (state == ModelState::Loading) return "models.loading";
    return "models.unloaded";
}

const char* engine_state_key(const EngineStatus& engine) {
    if (engine.mode == EngineMode::Disabled) return "engine.disabled";
    if (engine.mode == EngineMode::Suspended) return "engine.suspended";
    if (engine.restarting) return "engine.restarting";
    if (engine.sleeping) return "engine.sleeping";
    if (engine.failure != EngineFailure::None) return "engine.unavailable";
    return engine.ready ? "status.ready" : "engine.starting";
}

const char* engine_failure_key(EngineFailure failure) {
    switch (failure) {
    case EngineFailure::Launch: return "engine.retry_launch";
    case EngineFailure::Connection: return "engine.retry_connection";
    case EngineFailure::Timeout: return "engine.retry_timeout";
    case EngineFailure::Internal: return "engine.internal_failure";
    case EngineFailure::None: return nullptr;
    }
    return nullptr;
}

FeedbackTone engine_failure_tone(EngineFailure failure) {
    return failure == EngineFailure::Internal ? FeedbackTone::Error : FeedbackTone::Warning;
}

struct EnginePreferences {
    bool enabled = true;
    HelperSettings helper;
    unsigned synthesis_limit = 1;
    SynthesisTimeouts timeouts;
};

EnginePreferences read_engine_preferences(const fs::path& path, unsigned available) {
    EnginePreferences result;
    result.helper.threads = std::min(result.helper.threads, available);
    std::ifstream file(path, std::ios::binary);
    char bytes[1024];
    if (!file || file.read(bytes, sizeof(bytes)) || !file.eof() || file.bad()) return result;
    const auto json = Json::parse(bytes, bytes + file.gcount(), nullptr, false);
    if (!json.is_object()) return result;
    if (const auto saved = json.find("enabled"); saved != json.end() && saved->is_boolean())
        result.enabled = saved->get<bool>();
    if (available >= 2 && json.value("synthesis_limit", Json()) == 2) result.synthesis_limit = 2;
    const auto maximum = std::uint64_t(available / result.synthesis_limit);
    if (const auto saved = json.find("threads_per_helper"); saved != json.end() && saved->is_number_unsigned()) {
        result.helper.threads = static_cast<unsigned>(std::clamp(saved->get<std::uint64_t>(), std::uint64_t(1), maximum));
    } else if (const auto total = json.find("cpu_threads"); total != json.end() && total->is_number_unsigned()) {
        result.helper.threads = static_cast<unsigned>(
            std::clamp(total->get<std::uint64_t>() / result.synthesis_limit, std::uint64_t(1), maximum));
    } else {
        result.helper.threads = std::min(result.helper.threads, static_cast<unsigned>(maximum));
    }
    if (const auto saved = json.find("xn_cache_mib"); saved != json.end() && saved->is_number_unsigned()) {
        const auto size = saved->get<std::uint64_t>();
        if (std::find(cache_choices.begin(), cache_choices.end(), size) != cache_choices.end())
            result.helper.cache_mib = static_cast<unsigned>(size);
    }
    const auto read_timeout = [&](const char* key, int& seconds) {
        const auto saved = json.find(key);
        if (saved == json.end() || !saved->is_number_unsigned()) return;
        const auto value = saved->get<std::uint64_t>();
        if (value > 0 && value <= std::numeric_limits<int>::max()) seconds = static_cast<int>(value);
    };
    read_timeout("first_audio_timeout_seconds", result.timeouts.first_audio_seconds);
    read_timeout("audio_gap_timeout_seconds", result.timeouts.audio_gap_seconds);
    return result;
}

Json encode_engine_preferences(const EnginePreferences& preferences) {
    return {{"enabled", preferences.enabled}, {"threads_per_helper", preferences.helper.threads},
            {"xn_cache_mib", preferences.helper.cache_mib},
            {"synthesis_limit", preferences.synthesis_limit},
            {"first_audio_timeout_seconds", preferences.timeouts.first_audio_seconds},
            {"audio_gap_timeout_seconds", preferences.timeouts.audio_gap_seconds}};
}

void status_line(const char* label, ImU32 color) {
    const auto pos = ImGui::GetCursorScreenPos();
    const float height = ImGui::GetTextLineHeight();
    ImGui::GetWindowDrawList()->AddCircleFilled({pos.x + 4.f, pos.y + height / 2}, 3.5f, color);
    ImGui::Dummy({8.f, height});
    ImGui::SameLine(0.f, 6.f);
    ImGui::TextWrapped("%s", label);
}

void status_heading(Window& window, const char* heading, const char* label, ImU32 color) {
    const auto room = ImGui::GetContentRegionAvail().x;
    const auto right = ImGui::GetCursorPosX() + room;
    window.section_heading(heading);
    const auto width = ImGui::CalcTextSize(label).x + 14.f;
    if (ImGui::GetItemRectSize().x + width + ImGui::GetStyle().ItemSpacing.x <= room)
        ImGui::SameLine(right - width);
    status_line(label, color);
}

void same_line_if_fits(float width) {
    const auto right = ImGui::GetCursorScreenPos().x + ImGui::GetContentRegionAvail().x;
    if (ImGui::GetItemRectMax().x + ImGui::GetStyle().ItemSpacing.x + width <= right)
        ImGui::SameLine();
}

bool next_action_button(const char* label) {
    same_line_if_fits(ImGui::CalcTextSize(label, nullptr, true).x + 2 * ImGui::GetStyle().FramePadding.x);
    return ImGui::Button(label);
}

struct RequestActivity {
    XPLMPluginID client;
    std::string name;
    std::string time;
    std::uint32_t delivery;
    Clock::time_point accepted;
    bool cancelled = false;
    double first_ms = -1.;
    std::size_t chunks = 0, samples = 0;
    double queue_ms = -1., total_ms = 0.;
    std::uint32_t status = XSPEAK_OK;
    std::string detail;
    bool expanded = false;

    double elapsed_ms() const {
        return std::chrono::duration<double, std::milli>(Clock::now() - accepted).count();
    }
};

struct TestTimings {
    std::string model, format;
    double queue_ms, setup_ms, first_ms, total_ms;
};

std::optional<TestTimings> test_timings(const Event& event) {
    const auto model = event.stats.find("model");
    if (model == event.stats.end() || !model->is_string() || model->get_ref<const std::string&>().empty())
        return std::nullopt;
    const auto duration = [&](const char* key) {
        const auto value = event.stats.find(key);
        if (value == event.stats.end() || !value->is_number()) return -1.;
        const auto ms = value->get<double>();
        return std::isfinite(ms) && ms >= 0. ? ms : -1.;
    };
    const auto format = event.stats.find("weight_format");
    return TestTimings{model->get<std::string>(),
        format != event.stats.end() && format->is_string() ? format->get<std::string>() : "",
        event.queue_ms, duration("setup_ms"), duration("first_ms"), duration("total_ms")};
}

std::string timing_label(double milliseconds) {
    if (!std::isfinite(milliseconds) || milliseconds < 0.) return "—";
    char text[48]{};
    std::snprintf(text, sizeof(text), "%.0f ms", milliseconds);
    return text;
}

enum class LocalAction { Pronunciation, Listen, Voice };
enum class LoadPolicy { FirstUse, Activation };
enum class UnloadPolicy { AfterUse, Deactivation, Inactivity };
constexpr int default_idle_minutes = 5;

const char* unload_key(UnloadPolicy policy) {
    switch (policy) {
    case UnloadPolicy::AfterUse: return "after_use";
    case UnloadPolicy::Deactivation: return "deactivation";
    case UnloadPolicy::Inactivity: return "inactivity";
    }
    return "inactivity";
}

std::optional<std::chrono::milliseconds> idle_timeout(UnloadPolicy policy, int minutes) {
    if (policy == UnloadPolicy::Deactivation) return std::nullopt;
    if (policy == UnloadPolicy::AfterUse) return std::chrono::milliseconds(0);
    return std::chrono::minutes(minutes);
}

struct GenerationDefaults {
    float temperature = synthesis_defaults::temperature;
    std::uint64_t seed = synthesis_defaults::seed;
    float duration = synthesis_defaults::duration;
    int tokens = synthesis_defaults::tokens;
    float gain = synthesis_defaults::gain;

    bool operator==(const GenerationDefaults& other) const {
        return temperature == other.temperature && seed == other.seed && duration == other.duration &&
            tokens == other.tokens && gain == other.gain;
    }

    void read(const Json& profile, std::string& invalid_setting) {
        const auto read = [&](const char* name, auto& field, auto validate) {
            if (const auto value = profile.find(name); value != profile.end()) {
                if (validate(*value)) field = value->get<std::decay_t<decltype(field)>>();
                else if (invalid_setting.empty()) invalid_setting = name;
            }
        };
        const auto in_range = [](SynthesisRange<float> range) {
            return [range](const Json& value) { return value.is_number() && range.contains(value.get<float>()); };
        };
        read("temperature", temperature, in_range(synthesis_limits::temperature));
        read("seed", seed, [](const Json& value) { return value.is_number_unsigned(); });
        read("duration_delta", duration, in_range(synthesis_limits::duration));
        read("max_tokens_per_chunk", tokens, [](const Json& value) {
            return value.is_number_integer() && value >= synthesis_limits::tokens.minimum &&
                value <= synthesis_limits::tokens.maximum;
        });
        read("gain_db", gain, in_range(synthesis_limits::gain));
    }
};

void settings_label(const char* label, const char* tooltip = nullptr) {
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, {ImGui::GetStyle().ItemSpacing.x, field_label_gap});
    ImGui::TextWrapped("%s", ui.text(label));
    ImGui::PopStyleVar();
    if (tooltip) wrapped_item_tooltip(ui.text(tooltip));
}

bool begin_paired_fields(const char* id, float minimum_width) {
    if (ImGui::GetContentRegionAvail().x < minimum_width) return false;
    ImGui::PushStyleVar(ImGuiStyleVar_CellPadding, {ImGui::GetStyle().CellPadding.x, field_label_gap * .5f});
    if (ImGui::BeginTable(id, 2, ImGuiTableFlags_NoPadOuterX | ImGuiTableFlags_SizingStretchSame)) return true;
    ImGui::PopStyleVar();
    return false;
}

void end_paired_fields() {
    ImGui::EndTable();
    ImGui::PopStyleVar();
}

struct SynthesisPreferences {
    SpeechProfile speech;
    std::string weight_format = "q8";
    bool faa = false;
    LoadPolicy load_policy = LoadPolicy::FirstUse;
    UnloadPolicy unload_policy = UnloadPolicy::Inactivity;
    UnloadPolicy secondary_unload = UnloadPolicy::AfterUse;
    bool allow_secondary = false;
    int idle_minutes = default_idle_minutes;
    int secondary_idle_minutes = default_idle_minutes;
    GenerationDefaults generation;

    auto routing() const { return std::tie(speech.current.model, weight_format, allow_secondary, secondary_unload, secondary_idle_minutes); }
    auto selection() const { return std::tie(speech.current.model, weight_format, speech.current.language, speech.current.voice, load_policy); }
    auto primary_unload() const { return std::tie(unload_policy, idle_minutes); }

    void read(const Json& saved, std::string& invalid_setting);

    Json options() const { return options(speech.current); }
    Json options(const SpeechSelection& selection) const {
        return {{"model",selection.model}, {"language",selection.language}, {"voice",selection.voice},
                {"radio_profile",faa ? "faa" : "sera"}, {"temperature",generation.temperature},
                {"seed",generation.seed}, {"duration_delta",generation.duration}, {"gain_db",generation.gain},
                {"max_tokens_per_chunk",generation.tokens}};
    }
    Json serialize() const {
        auto saved = options(speech.preferred);
        saved["model_load"] = load_policy == LoadPolicy::Activation ? "activation" : "first_use";
        saved["model_unload"] = unload_key(unload_policy);
        saved["model_idle_minutes"] = idle_minutes;
        saved["weight_format"] = weight_format;
        saved["allow_secondary_model"] = allow_secondary;
        saved["secondary_unload"] = unload_key(secondary_unload);
        saved["secondary_idle_minutes"] = secondary_idle_minutes;
        return saved;
    }
};

void SynthesisPreferences::read(const Json& saved, std::string& invalid_setting) {
    const auto read = [&](const char* key, auto assign) {
        if (const auto value = saved.find(key); value != saved.end() && !assign(*value)) {
            if (invalid_setting.empty()) invalid_setting = key;
        }
    };
    const auto load_string = [&](const char* key, std::string& setting) {
        read(key, [&](const Json& value) {
            if (!value.is_string()) return false;
            setting = value.get<std::string>();
            return true;
        });
    };
    load_string("model", speech.preferred.model);
    load_string("language", speech.preferred.language);
    load_string("voice", speech.preferred.voice);
    read("radio_profile", [&](const Json& value) {
        if (value != "sera" && value != "faa") return false;
        faa = value == "faa";
        return true;
    });
    read("model_load", [&](const Json& value) {
        if (value != "first_use" && value != "activation") return false;
        load_policy = value == "activation" ? LoadPolicy::Activation : LoadPolicy::FirstUse;
        return true;
    });
    read("weight_format", [&](const Json& value) {
        if (value != "q8" && value != "safetensors") return false;
        weight_format = value.get<std::string>();
        return true;
    });
    read("allow_secondary_model", [&](const Json& value) {
        if (!value.is_boolean()) return false;
        allow_secondary = value.get<bool>();
        return true;
    });
    const auto read_unload = [&](const char* key, UnloadPolicy& policy) {
        read(key, [&](const Json& value) {
            for (const auto candidate : {UnloadPolicy::AfterUse, UnloadPolicy::Deactivation, UnloadPolicy::Inactivity}) {
                if (value == unload_key(candidate)) {
                    policy = candidate;
                    return true;
                }
            }
            return false;
        });
    };
    read_unload("model_unload", unload_policy);
    read_unload("secondary_unload", secondary_unload);
    const auto read_minutes = [&](const char* key, int& minutes) {
        read(key, [&](const Json& value) {
            if (!value.is_number_integer() || value < 1 || value > 60) return false;
            minutes = value.get<int>();
            return true;
        });
    };
    read_minutes("model_idle_minutes", idle_minutes);
    read_minutes("secondary_idle_minutes", secondary_idle_minutes);
    generation.read(saved, invalid_setting);
}

struct SettingsDraft {
    std::string pending_model, pending_weight_format;
    int idle_minutes_draft = default_idle_minutes;
    int secondary_idle_draft = default_idle_minutes;
    GenerationDefaults generation_draft;
    SynthesisTimeouts timeout_draft;
};

class Provider : public std::enable_shared_from_this<Provider> {
public:
    void enable();
    void disable();
    void poll();
    void draw();
    void request(XPLMPluginID client, XSpeakRequest& request);

private:
    void load_profile();
    void draw_settings(bool ready);
    void draw_engine_settings();
    void draw_models_folder(bool ready);
    bool draw_model_settings(bool ready);
    void draw_generation_settings(bool ready);
    void apply_unload_policy();
    void apply_model_policy();
    void schedule_preload();
    void draw_test(bool ready);
    void draw_activity();
    void draw_diagnostic();
    void request_interface_language(int selection);
    void apply_interface_language();
    void apply_engine_preferences(const EnginePreferences& updated);
    void apply_synthesis_preferences(const SynthesisPreferences& previous, bool speech_selected);
    void draw_listen(LocalAction action, bool ready);
    void start_local(LocalAction action);
    std::shared_ptr<PreferenceWriter> preference_writer;
    std::unique_ptr<EnginePool> service;
#ifdef _WIN32
    std::unique_ptr<FolderPicker> folder_picker;
#endif
    std::unique_ptr<Window> window;
    std::unique_ptr<Player> player;
    std::map<std::uint64_t, RequestActivity> owners;
    std::deque<std::pair<std::uint64_t, RequestActivity>> activity;
    std::uint64_t pressed_activity_request = 0;
    std::map<XPLMPluginID, std::string> clients;
    std::shared_future<bool> clipboard_copy;
    std::optional<bool> clipboard_result;
    XPLMMenuID menu = nullptr;
    int menu_item = -1;
    int settings_item = -1;
    fs::path locale_root, locale_preferences, engine_preferences_path;
    const unsigned available_threads = std::max(1u, std::thread::hardware_concurrency());
    EnginePreferences engine_preferences;
    Clock::time_point next_memory_sample = Clock::time_point::min();
    PreferenceWriter::Revision engine_write = 0;
    bool engine_preferences_failed = false;
    int xplane_version = 0, sdk_version = 0;
    int interface_language = 0, requested_language = 0;
    bool language_save_failed = false;
    PreferenceWriter::Revision language_write = 0;
    SynthesisPreferences synthesis;
    SettingsDraft draft;
    std::string search, prepared, folder_draft, invalid_setting;
    Feedback info, voice_info, folder_feedback;
    std::string text = "Maintain {speed:300} knots. Contact tower on {frequency:118.050}.";
    bool profile_loaded = false, accepting = false;
    Json catalog_cache;
    std::uint64_t catalog_revision = 0;
    std::uint64_t local_request = 0;
    LocalAction local_action = LocalAction::Pronunciation;
    bool cancelling_preview = false;
    bool stopped_listen = false;
    std::optional<TestTimings> last_test;
    int test_profile = XSPEAK_DEFAULT_RADIO_PROFILE;

    const SpokenLanguage& selected_language() const {
        const auto found = std::find_if(std::begin(languages), std::end(languages),
            [&](const auto& value) { return synthesis.speech.current.language == value.code; });
        return found == std::end(languages) ? languages[0] : *found;
    }
    static float tick(float, float, int, void* ref) {
        auto provider = static_cast<Provider*>(ref)->shared_from_this();
        try { provider->poll(); } catch (const std::exception&) {
            XPLMDebugString("X-Speech Speak: event dispatch failed\n");
        }
        return -1.f;
    }
    static void menu_click(void* ref, void*) {
        auto& provider = *static_cast<Provider*>(ref);
        if (!provider.window->visible()) provider.next_memory_sample = Clock::time_point::min();
        provider.window->show("X-Speech Speak");
    }
};

std::shared_ptr<Provider> provider;

void Provider::enable() {
    char file[2048]{}, prefs[2048]{};
    XPLMGetPrefsPath(prefs);
    XPLMGetPluginInfo(XPLMGetMyID(), nullptr, file, nullptr, nullptr);
    auto root = fs::u8path(file).parent_path().parent_path();
#ifdef _WIN32
    auto executable = root / "bin" / "xspeak-engine.exe";
#else
    auto executable = root / "bin" / "xspeak-engine";
#endif
    locale_root = root;
    locale_preferences = interface_preferences_path();
    interface_language = requested_language = read_interface_language(locale_preferences);
    auto models = root;
    if (const char* override_root = std::getenv("XSPEAK_MODEL_ROOT")) models = fs::u8path(override_root);
    window = std::make_unique<Window>([this] { draw(); }, 720, 610, root / "NotoSans-Regular.ttf",
                                      true, 480, WindowScroll::Tabs);
    window->load_locale(ui, root, interface_language);
    player = std::make_unique<Player>();
    auto preferences = fs::u8path(prefs).parent_path() / "X-Speech-Speak.json";
    engine_preferences_path = preferences.parent_path() / "X-Speech-Speak-engine.json";
    engine_preferences = read_engine_preferences(engine_preferences_path, available_threads);
    draft.timeout_draft = engine_preferences.timeouts;
    XPLMHostApplicationID host{};
    XPLMGetVersions(&xplane_version, &sdk_version, &host);
    preference_writer = std::make_shared<PreferenceWriter>();
#ifdef _WIN32
    folder_picker = std::make_unique<FolderPicker>(executable);
#endif
    service = std::make_unique<EnginePool>(std::move(executable), std::move(models), preferences, ui.engine_strings(),
        engine_preferences.enabled ? EngineMode::Enabled : EngineMode::Disabled, engine_preferences.helper,
        engine_preferences.synthesis_limit, preference_writer);
    service->set_synthesis_timeouts(engine_preferences.timeouts);
    accepting = true;
    menu_item = XPLMAppendMenuItem(XPLMFindPluginsMenu(), "X-Speech Speak", nullptr, 0);
    menu = XPLMCreateMenu("X-Speech Speak", XPLMFindPluginsMenu(), menu_item, menu_click, this);
    settings_item = XPLMAppendMenuItem(menu, ui.text("menu.settings"), nullptr, 0);
    XPLMRegisterFlightLoopCallback(tick, -1.f, this);
}

void Provider::disable() {
    accepting = false;
    XPLMUnregisterFlightLoopCallback(tick, this);
    if (menu) XPLMDestroyMenu(menu);
    if (menu_item >= 0) XPLMRemoveMenuItem(XPLMFindPluginsMenu(), menu_item);
    for (const auto& entry : owners) {
        if (!XPLMIsPluginEnabled(entry.second.client)) continue;
        XSpeakEvent update{XSPEAK_ABI_VERSION, sizeof(XSpeakEvent), XSPEAK_DONE, XSPEAK_ENGINE_LOST, entry.first, 0, nullptr, 0, nullptr};
        XPLMSendMessageToPlugin(entry.second.client, XSPEAK_MESSAGE_EVENT, &update);
    }
    owners.clear();
#ifdef _WIN32
    folder_picker.reset();
#endif
    service.reset();
    preference_writer.reset();
    player.reset();
    window.reset();
}

void Provider::request(XPLMPluginID client, XSpeakRequest& input) {
    if (!accepting || !service) { input.status = XSPEAK_UNAVAILABLE; return; }
    load_profile();
    if (!profile_loaded && input.operation == XSPEAK_SPEAK) { input.status = XSPEAK_UNAVAILABLE; return; }
    const auto accepted = Clock::now();
    const auto status = service->request(client, input, synthesis.options());
    input.status = status;
    if (status == XSPEAK_OK && input.operation == XSPEAK_CANCEL) {
        const auto it = owners.find(input.request_id);
        if (it != owners.end()) it->second.cancelled = true;
    }
    if (status == XSPEAK_OK && input.operation == XSPEAK_SPEAK) {
        char name[256]{};
        XPLMGetPluginInfo(client, name, nullptr, nullptr, nullptr);
        clients.insert_or_assign(client, name);
        owners.emplace(input.request_id, RequestActivity{client,
            *name ? std::string(name) : ui.format("activity.client", {{"id", std::to_string(client)}}),
            local_time(std::chrono::system_clock::now()), input.delivery, accepted});
    }
}

void Provider::load_profile() {
    if (!service->ready()) return;
    if (!profile_loaded) {
        const auto saved = service->profile();
        if (saved.is_object()) {
            synthesis.read(saved, invalid_setting);
            draft.idle_minutes_draft = synthesis.idle_minutes;
            draft.secondary_idle_draft = synthesis.secondary_idle_minutes;
            draft.generation_draft = synthesis.generation;
        }
        profile_loaded = true;
        apply_unload_policy();
    }
    const auto revision = service->catalog_revision();
    if (!profile_loaded || revision == catalog_revision) return;
    catalog_revision = revision;
    catalog_cache = service->installed_catalog();
    folder_draft = service->models_folder().path;
    window->include_glyphs(folder_draft);
    folder_feedback.clear();
    synthesis.speech.refresh(catalog_cache, synthesis.weight_format);
    const auto& models = catalog_cache.at("models");
    const auto available = [&](const Json& entry) { return model_has_format(entry, synthesis.weight_format); };
    if (!draft.pending_model.empty() && std::none_of(models.begin(), models.end(), [&](const Json& entry) {
        return available(entry) && entry.value("id", "") == draft.pending_model;
    })) draft.pending_model.clear();
    apply_model_policy();
    schedule_preload();
}

void Provider::apply_unload_policy() {
    service->set_idle_timeout(idle_timeout(synthesis.unload_policy, synthesis.idle_minutes));
}

void Provider::apply_model_policy() {
    service->set_model_policy({synthesis.speech.current.model, synthesis.weight_format, synthesis.allow_secondary, idle_timeout(synthesis.secondary_unload, synthesis.secondary_idle_minutes)});
}

void Provider::schedule_preload() {
    const auto& models = catalog_cache.at("models");
    const bool available = std::any_of(models.begin(), models.end(), [&](const auto& entry) {
        return model_has_format(entry, synthesis.weight_format) && entry.value("id", "") == synthesis.speech.current.model;
    });
    service->schedule_preload(synthesis.load_policy == LoadPolicy::Activation && available ? synthesis.options() : Json());
}

void Provider::apply_engine_preferences(const EnginePreferences& updated) {
    if (updated.enabled != engine_preferences.enabled &&
        !service->set_engine_mode(updated.enabled ? EngineMode::Enabled : EngineMode::Disabled)) return;
    if (updated.helper.threads != engine_preferences.helper.threads ||
        updated.helper.cache_mib != engine_preferences.helper.cache_mib) service->set_helper_settings(updated.helper);
    if (updated.synthesis_limit != engine_preferences.synthesis_limit) service->set_synthesis_limit(updated.synthesis_limit);
    if (updated.timeouts.first_audio_seconds != engine_preferences.timeouts.first_audio_seconds ||
        updated.timeouts.audio_gap_seconds != engine_preferences.timeouts.audio_gap_seconds)
        service->set_synthesis_timeouts(updated.timeouts);
    engine_preferences = updated;
    engine_write = preference_writer->write(engine_preferences_path, encode_engine_preferences(updated));
}

void Provider::apply_synthesis_preferences(const SynthesisPreferences& previous, bool speech_selected) {
    if (!profile_loaded) return;
    const bool preference_changed = speech_selected && synthesis.speech.confirm();
    if (!speech_selected && previous.weight_format != synthesis.weight_format)
        synthesis.speech.refresh(catalog_cache, synthesis.weight_format);
    const bool route_changed = synthesis.routing() != previous.routing();
    const bool selection_changed = synthesis.selection() != previous.selection();
    const bool unload_changed = synthesis.primary_unload() != previous.primary_unload();
    if (!(preference_changed || route_changed || selection_changed || unload_changed ||
        synthesis.faa != previous.faa || !(synthesis.generation == previous.generation))) return;
    if (unload_changed) apply_unload_policy();
    if (route_changed) apply_model_policy();
    if (selection_changed) schedule_preload();
    prepared.clear();
    info.clear();
    voice_info.clear();
    invalid_setting.clear();
    service->save_profile(synthesis.serialize());
}

void Provider::request_interface_language(int selection) {
    language_write = preference_writer->write(locale_preferences,
        {{"interface_language", interface_languages.at(selection)}});
    requested_language = selection;
}

void Provider::apply_interface_language() {
    if (!language_write) return;
    const auto result = preference_writer->result(locale_preferences);
    if (result.revision != language_write) return;
    language_write = 0;
    language_save_failed = !result.saved;
    if (!result.saved) {
        requested_language = interface_language;
        return;
    }
    if (requested_language == interface_language) return;
    interface_language = requested_language;
    window->load_locale(ui, locale_root, interface_language);
    service->set_ui_strings(ui.engine_strings());
    info.clear();
    voice_info.clear();
    folder_feedback.clear();
    XPLMSetMenuItemName(menu, settings_item, ui.text("menu.settings"), 0);
    const auto diagnostic = XPLMFindPluginBySignature(diagnostic_signature);
    if (diagnostic != XPLM_NO_PLUGIN_ID && XPLMIsPluginEnabled(diagnostic))
        XPLMSendMessageToPlugin(diagnostic, locale_changed_message, nullptr);
}

void Provider::poll() {
    apply_interface_language();
    if (engine_write) {
        const auto result = preference_writer->result(engine_preferences_path);
        if (result.revision == engine_write) {
            engine_preferences_failed = !result.saved;
            engine_write = 0;
        }
    }
    load_profile();
#ifdef _WIN32
    if (auto selection = folder_picker->take()) {
        folder_feedback = {std::move(selection->error), FeedbackTone::Error};
        if (!selection->path.empty()) {
            folder_draft = std::move(selection->path);
            window->include_glyphs(folder_draft);
            if (folder_draft != service->models_folder().path) folder_feedback = {ui.text("folder.selected")};
        }
    }
#endif
    for (auto it = owners.begin(); it != owners.end();) {
        if (XPLMIsPluginEnabled(it->second.client)) { ++it; continue; }
        service->cancel(it->second.client, it->first);
        it = owners.erase(it);
    }
    service->advance();
    const auto deadline = Clock::now() + std::chrono::milliseconds(2);
    constexpr unsigned events_per_frame = 8;
    bool finished = false;
    for (unsigned count = 0; accepting && count < events_per_frame && (count == 0 || Clock::now() < deadline); ++count) {
        const auto pending_event = service->next_event();
        if (!pending_event) break;
        const auto& event = *pending_event;
        finished |= event.kind == XSPEAK_DONE || event.kind == preview_event;
        if (event.client == local_client) {
            if (event.id != local_request) continue;
            auto& feedback = local_action == LocalAction::Voice ? voice_info : info;
            const bool preview_finished = event.kind == preview_event;
            const bool cancelled_preview = preview_finished && cancelling_preview && event.status == XSPEAK_CANCELLED;
            if (event.kind != XSPEAK_AUDIO && event.status != XSPEAK_OK && !cancelled_preview)
                feedback = {event.detail.empty() ? ui.text(status_key(event.status)) : event.detail,
                            request_feedback_tone(event.status)};
            if (event.kind == XSPEAK_AUDIO) player->append(event.samples.data(), event.samples.size());
            else if (preview_finished) {
                if (!cancelling_preview && event.status == XSPEAK_OK) prepared = event.detail;
                local_request = 0;
                cancelling_preview = false;
            } else if (event.kind == prepared_event) {
                prepared = event.detail;
            } else {
                player->finish(event.status == XSPEAK_OK);
                if (local_action == LocalAction::Listen && event.status == XSPEAK_OK && !stopped_listen) {
                    if (auto timings = test_timings(event)) last_test = std::move(timings);
                }
                local_request = 0;
            }
            if ((event.kind == prepared_event || event.kind == preview_event) && event.status == XSPEAK_OK)
                window->include_glyphs(prepared);
            continue;
        }
        const auto found = owners.find(event.id);
        if (found == owners.end() || found->second.client != event.client || !XPLMIsPluginEnabled(event.client)) continue;
        auto& row = found->second;
        const XSpeakEvent update{XSPEAK_ABI_VERSION, sizeof(XSpeakEvent), event.kind, event.status, event.id, event.offset,
            event.samples.data(), std::uint32_t(event.samples.size()), event.detail.empty() ? nullptr : event.detail.c_str()};
        if (event.kind == XSPEAK_AUDIO) {
            if (row.cancelled) continue;
            if (!row.chunks) row.first_ms = row.elapsed_ms();
            ++row.chunks;
            row.samples += event.samples.size();
        } else if (event.kind == XSPEAK_DONE) {
            row.total_ms = row.elapsed_ms();
            row.queue_ms = event.queue_ms;
            row.status = event.status;
            row.detail = event.detail;
            if (activity.size() == 12) activity.pop_back();
            activity.emplace_front(event.id, std::move(row));
            owners.erase(found);
        }
        XPLMSendMessageToPlugin(event.client, XSPEAK_MESSAGE_EVENT, const_cast<XSpeakEvent*>(&update));
    }
    if (accepting && finished) service->advance();
}

void Provider::start_local(LocalAction action) {
    const bool voice_preview = action == LocalAction::Voice;
    const bool prepare_only = action == LocalAction::Pronunciation;
    auto selected = synthesis.options();
    if (!voice_preview && test_profile != XSPEAK_DEFAULT_RADIO_PROFILE)
        selected["radio_profile"] = test_profile == XSPEAK_FAA ? "faa" : "sera";
    auto& feedback = voice_preview ? voice_info : info;
    feedback.clear();
    if (!voice_preview) prepared.clear();
    const auto mode = prepare_only ? SynthesisMode::PrepareOnly :
        voice_preview ? SynthesisMode::Speak : SynthesisMode::SpeakWithPreparedText;
    const auto status = service->submit(local_client, voice_preview ? selected_language().sample : text,
        std::move(selected), prepare_only ? XSPEAK_COMPLETE : XSPEAK_STREAM, local_request, mode);
    if (status == XSPEAK_OK) {
        local_action = action;
        stopped_listen = false;
        if (!prepare_only) player->begin();
    } else {
        feedback = {ui.text(status_key(status)), request_feedback_tone(status)};
    }
}

void Provider::draw_listen(LocalAction action, bool ready) {
    const bool playing = player->playing();
    const bool stopping = local_action == action && (local_request || playing);
    ImGui::BeginDisabled(!stopping && (!ready || local_request || playing));
    if (!stopping) ImGui::PushStyleColor(ImGuiCol_Button, primary_button);
    const char* listen_key = action == LocalAction::Voice ? "voice.listen_default" : "voice.listen";
    const bool clicked = ImGui::Button(ui.label(stopping ? "voice.stop" : listen_key));
    if (!stopping) ImGui::PopStyleColor();
    if (clicked) {
        if (stopping) {
            if (local_request) service->cancel(local_client, local_request);
            if (action == LocalAction::Listen) stopped_listen = true;
            player->finish(false);
        } else {
            start_local(action);
        }
    }
    ImGui::EndDisabled();
    const auto& feedback = action == LocalAction::Voice ? voice_info : info;
    feedback.draw();
    if (local_action == action) {
        const auto audio_error = player->error();
        if (!audio_error.empty()) draw_feedback(ui.text(audio_error.c_str()), FeedbackTone::Error);
    }
}

void Provider::draw_models_folder(bool ready) {
    if (ImGui::BeginChild("models-folder", {}, card_flags)) {
        const auto folder = service->models_folder();
        window->section_heading(ui.text("folder.title"), true);
        const auto change = [&](ModelsAction action) {
            const auto status = service->configure_models(action, action == ModelsAction::Apply ? folder_draft : "");
            if (status == XSPEAK_OK) folder_feedback.clear();
            else folder_feedback = {ui.text(status == XSPEAK_BUSY ? "folder.wait" : status_key(status)),
                                    request_feedback_tone(status)};
        };
        const bool controls_disabled = !ready || service->busy();
        ImGui::BeginDisabled(controls_disabled);
        ImGui::SetNextItemWidth(-1);
        window->edit_text("##models-path", folder_draft, 0, ui.text("folder.hint"));
        ImGui::EndDisabled();
        if (!folder.path.empty() && folder_draft != folder.path) {
            const auto active = ui.format("folder.active", {{"path", folder.path}});
            draw_feedback(active.c_str());
        }
        ImGui::BeginDisabled(controls_disabled);
        ImGui::BeginDisabled(folder_draft.empty() || folder_draft == folder.path);
        if (ImGui::Button(ui.label("folder.apply"))) change(ModelsAction::Apply);
        ImGui::EndDisabled();
        ImGui::EndDisabled();
#ifdef _WIN32
        ImGui::BeginDisabled(folder.pending || folder_picker->pending());
        if (next_action_button(ui.label("folder.browse"))) {
            folder_feedback.clear();
            folder_picker->open(ui.engine_strings());
        }
        ImGui::EndDisabled();
#endif
        ImGui::BeginDisabled(controls_disabled);
        if (next_action_button(ui.label("folder.rescan"))) change(ModelsAction::Rescan);
        if (next_action_button(ui.label("folder.reset"))) change(ModelsAction::Default);
        ImGui::EndDisabled();
        if (folder.pending) draw_feedback(ui.text("folder.pending"));
        else if (!folder_feedback.text.empty()) folder_feedback.draw();
        else if (!folder.error.empty()) draw_feedback(folder.error.c_str(), FeedbackTone::Error);
        else if (ready && catalog_cache.is_object()) {
            const auto& models = catalog_cache.at("models");
            if (std::none_of(models.begin(), models.end(), [](const Json& entry) { return entry.value("available", false); }))
                draw_feedback(ui.text("folder.empty"), FeedbackTone::Warning);
        }
    }
    ImGui::EndChild();
}

void Provider::draw_engine_settings() {
    auto updated = engine_preferences;
    bool edited = false;
    if (ImGui::BeginChild("engine-settings", {}, card_flags)) {
        const auto engine = service->engine_status();
        const bool enabled = engine.mode != EngineMode::Disabled;
        const bool suspended = engine.mode == EngineMode::Suspended;
        const auto color = !enabled || suspended || engine.sleeping ? status_gray :
            engine.failure != EngineFailure::None ? status_red : engine.ready && !engine.restarting ? status_green : status_amber;
        std::string status = ui.text(engine_state_key(engine));
        if (engine.ready && !engine.sleeping) status += " · Phonon";
        status_heading(*window, ui.text("diagnostic.engine"), status.c_str(), color);
        if (const auto* detail = engine_failure_key(engine.failure))
            draw_feedback(ui.text(detail), engine_failure_tone(engine.failure));
        const bool idle = !local_request && !player->playing() && owners.empty();
        ImGui::BeginDisabled(!idle || !engine.can_change_mode);
        const auto power_color = enabled ? disable_button : enable_button;
        ImGui::PushStyleColor(ImGuiCol_Button, power_color);
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, {power_color.x + .08f, power_color.y + .08f, power_color.z + .08f, 1.f});
        ImGui::PushStyleColor(ImGuiCol_ButtonActive, {power_color.x - .04f, power_color.y - .04f, power_color.z - .04f, 1.f});
        if (ImGui::Button(ui.label(enabled ? "engine.disable_action" : "engine.enabled"))) {
            updated.enabled = !enabled;
            edited = true;
        }
        ImGui::PopStyleColor(3);
        ImGui::BeginDisabled(!enabled);
        if (next_action_button(ui.label(suspended ? "engine.resume" : "engine.suspend")))
            service->set_engine_mode(suspended ? EngineMode::Enabled : EngineMode::Suspended);
        ImGui::EndDisabled();
        ImGui::BeginDisabled(!engine.can_restart);
        if (next_action_button(ui.label("engine.restart"))) service->restart_engine();
        ImGui::EndDisabled();
        ImGui::EndDisabled();

        ImGui::BeginDisabled(!enabled || suspended || engine.restarting || !idle);
        const bool columns = begin_paired_fields("engine-limits", paired_engine_fields_min_width);
        if (columns) {
            ImGui::TableNextColumn();
            settings_label("engine.threads", "engine.threads_hint");
            ImGui::TableNextColumn();
            settings_label("engine.synthesis_limit", "engine.parallel_hint");
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
        } else {
            settings_label("engine.threads", "engine.threads_hint");
        }
        ImGui::SetNextItemWidth(std::min(180.f, ImGui::GetContentRegionAvail().x));
        const auto threads_label = std::to_string(updated.helper.threads);
        if (ImGui::BeginCombo("##cpu-threads", threads_label.c_str())) {
            for (unsigned threads = 1; threads <= available_threads / updated.synthesis_limit; ++threads) {
                if (ImGui::Selectable(std::to_string(threads).c_str(), threads == updated.helper.threads) &&
                    threads != updated.helper.threads) {
                    updated.helper.threads = threads;
                    edited = true;
                }
            }
            ImGui::EndCombo();
        }
        const auto total = ui.format("engine.thread_total", {
            {"count", std::to_string(updated.helper.threads * updated.synthesis_limit)},
            {"available", std::to_string(available_threads)}});
        same_line_if_fits(ImGui::CalcTextSize(total.c_str()).x);
        ImGui::TextDisabled("%s", total.c_str());
        if (columns) ImGui::TableNextColumn();
        else settings_label("engine.synthesis_limit", "engine.parallel_hint");
        ImGui::SetNextItemWidth(std::min(180.f, ImGui::GetContentRegionAvail().x));
        const char* limits[] = {"1", "2"};
        int limit = static_cast<int>(updated.synthesis_limit) - 1;
        if (ImGui::Combo("##synthesis-limit", &limit, limits, available_threads >= 2 ? 2 : 1)) {
            updated.synthesis_limit = static_cast<unsigned>(limit + 1);
            updated.helper.threads = std::min(updated.helper.threads, available_threads / updated.synthesis_limit);
            edited = true;
        }
        if (columns) end_paired_fields();

        settings_label("engine.cache", "engine.cache_hint");
        ImGui::SetNextItemWidth(std::min(180.f, ImGui::GetContentRegionAvail().x));
        const auto cache_label = engine_memory_text(std::uint64_t(updated.helper.cache_mib) * bytes_per_mib);
        if (ImGui::BeginCombo("##xn-cache", cache_label.c_str())) {
            for (const auto size : cache_choices) {
                const auto label = engine_memory_text(std::uint64_t(size) * bytes_per_mib);
                if (ImGui::Selectable(label.c_str(), size == updated.helper.cache_mib) && size != updated.helper.cache_mib) {
                    updated.helper.cache_mib = size;
                    edited = true;
                }
            }
            ImGui::EndCombo();
        }
        if (engine.ready && !engine.sleeping && service->settings_pending()) {
            draw_feedback(ui.text("engine.restart_hint"), FeedbackTone::Warning);
        }
        ImGui::EndDisabled();
        ImGui::BeginDisabled(!enabled || suspended || engine.restarting);
        struct TimeoutField {
            const char* label;
            const char* tooltip;
            const char* id;
            int& draft;
            int& saved;
        };
        const TimeoutField fields[] = {
            {"engine.first_audio_timeout", "engine.first_audio_timeout_hint", "##first-audio-timeout",
                draft.timeout_draft.first_audio_seconds, updated.timeouts.first_audio_seconds},
            {"engine.audio_gap_timeout", "engine.audio_gap_timeout_hint", "##audio-gap-timeout",
                draft.timeout_draft.audio_gap_seconds, updated.timeouts.audio_gap_seconds}
        };
        bool timeouts_changed = false;
        const auto draw_timeout = [&](const TimeoutField& field) {
            ImGui::SetNextItemWidth(84.f);
            ImGui::InputInt(field.id, &field.draft, 0);
            const bool commit = ImGui::IsItemDeactivatedAfterEdit();
            ImGui::SameLine();
            ImGui::TextUnformatted("s");
            if (!commit) return;
            if (field.draft < 1) field.draft = field.saved;
            if (field.draft == field.saved) return;
            field.saved = field.draft;
            timeouts_changed = true;
        };
        if (begin_paired_fields("synthesis-timeouts", paired_engine_fields_min_width)) {
            for (const auto& field : fields) {
                ImGui::TableNextColumn();
                settings_label(field.label, field.tooltip);
            }
            ImGui::TableNextRow();
            for (const auto& field : fields) {
                ImGui::TableNextColumn();
                draw_timeout(field);
            }
            end_paired_fields();
        } else {
            for (const auto& field : fields) {
                settings_label(field.label, field.tooltip);
                draw_timeout(field);
            }
        }
        edited |= timeouts_changed;
        ImGui::EndDisabled();
        const auto memory = engine_memory_text(engine.resident_bytes);
        draw_feedback(ui.text("engine.memory"));
        same_line_if_fits(ImGui::CalcTextSize(memory.c_str()).x);
        ImGui::TextUnformatted(memory.c_str());
        if (engine_preferences_failed) draw_feedback(ui.text("error.preferences"), FeedbackTone::Error);
    }
    ImGui::EndChild();
    if (edited) apply_engine_preferences(updated);
}

bool Provider::draw_model_settings(bool ready) {
    auto& speech = synthesis.speech.current;
    bool model_selected = false;
    if (ImGui::BeginChild("model-settings", {}, card_flags)) {
        const auto room = ImGui::GetContentRegionAvail().x;
        const auto right_edge = ImGui::GetCursorPosX() + room;
        const auto status = service->model_status();
        const auto secondary_status = service->secondary_model_status();
        const auto line_width = [&](const std::string& label) {
            return std::min(room, ImGui::CalcTextSize(label.c_str()).x + 16.f);
        };
        const bool loaded = status.state == ModelState::Ready;
        const auto label = loaded ? model_with_format(status.loaded_model, status.weight_format) : ui.text(model_state_key(status.state));
        window->section_heading(ui.text("models.title"));
        const auto width = line_width(label);
        if (ImGui::GetItemRectSize().x + width + ImGui::GetStyle().ItemSpacing.x <= room)
            ImGui::SameLine(right_edge - width);
        else ImGui::SetCursorPosX(right_edge - width);
        status_line(label.c_str(), status.state == ModelState::Loading ? status_amber : loaded ? status_green : status_gray);
        if (secondary_status.state != ModelState::Unloaded) {
            const bool secondary_loaded = secondary_status.state == ModelState::Ready;
            const auto secondary_label = secondary_loaded ?
                ui.format("models.secondary_status", {{"model", model_with_format(secondary_status.loaded_model, secondary_status.weight_format)}}) :
                ui.text("models.secondary_loading");
            ImGui::SetCursorPosX(right_edge - line_width(secondary_label));
            status_line(secondary_label.c_str(), secondary_loaded ? status_green : status_amber);
        }
        ImGui::BeginDisabled(!ready || local_request || player->playing());
        const bool columns = begin_paired_fields("model-selection", paired_model_fields_min_width);
        const auto& format = draft.pending_weight_format.empty() ? synthesis.weight_format : draft.pending_weight_format;
        if (columns) {
            ImGui::TableNextColumn();
            settings_label("models.primary");
            ImGui::TableNextColumn();
            settings_label("models.weight_format", "models.quantization_hint");
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
        } else {
            settings_label("models.primary");
        }
        ImGui::SetNextItemWidth(-1);
        if (catalog_cache.is_object()) {
            const auto& candidate = draft.pending_model.empty() ? speech.model : draft.pending_model;
            const auto& models = catalog_cache.at("models");
            if (ImGui::BeginCombo("##model", ui.text(model_key(candidate)))) {
                for (const auto& entry : models) {
                    if (!model_has_format(entry, format)) continue;
                    const auto id = entry.value("id", "");
                    if (ImGui::Selectable(ui.label(model_key(id)), id == candidate))
                        draft.pending_model = id == speech.model && id == synthesis.speech.preferred.model ? std::string{} : id;
                }
                ImGui::EndCombo();
            }
        } else if (ImGui::BeginCombo("##model", "—")) ImGui::EndCombo();
        if (columns) ImGui::TableNextColumn();
        else settings_label("models.weight_format", "models.quantization_hint");
        ImGui::SetNextItemWidth(-1);
        const char* formats[] = {"Q8", "F32"};
        int format_index = format == "q8" ? 0 : 1;
        if (ImGui::Combo("##weight-format", &format_index, formats, IM_ARRAYSIZE(formats))) {
            const std::string requested = format_index == 0 ? "q8" : "safetensors";
            draft.pending_weight_format = requested == synthesis.weight_format ? std::string{} : requested;
        }
        if (columns) end_paired_fields();
        if (catalog_cache.is_object() && (!draft.pending_model.empty() || !draft.pending_weight_format.empty())) {
            const auto& candidate = draft.pending_model.empty() ? speech.model : draft.pending_model;
            const auto& pending_format = draft.pending_weight_format.empty() ? synthesis.weight_format : draft.pending_weight_format;
            const auto& models = catalog_cache.at("models");
            const auto selected = std::find_if(models.begin(), models.end(), [&](const Json& entry) {
                return model_has_format(entry, pending_format) && entry.value("id", "") == candidate;
            });
            ImGui::BeginDisabled(selected == models.end() || service->busy() || !owners.empty());
            ImGui::PushStyleColor(ImGuiCol_Button, primary_button);
            if (ImGui::Button(ui.label(draft.pending_model.empty() ? "models.apply_format" : "models.use")) &&
                selected != models.end()) {
                if (!draft.pending_model.empty()) {
                    speech.model = std::exchange(draft.pending_model, {});
                    model_selected = true;
                }
                if (!draft.pending_weight_format.empty()) synthesis.weight_format = std::exchange(draft.pending_weight_format, {});
                const auto& supported = selected->at("languages");
                if (std::find(supported.begin(), supported.end(), speech.language) == supported.end()) {
                    speech.language = "en";
                    speech.voice = "default";
                }
            }
            ImGui::PopStyleColor();
            ImGui::EndDisabled();
            if (selected == models.end()) draw_feedback(ui.text("models.format_unavailable"), FeedbackTone::Warning);
        }

        const auto load_labels = std::array{ui.text("models.first_use"), ui.text("models.activation")};
        const auto unload_labels = std::array{ui.text("models.after_use"), ui.text("models.deactivation"),
                                             ui.text("models.inactivity")};
        const bool two_columns = begin_paired_fields("model-policies", paired_model_fields_min_width);
        if (two_columns) ImGui::TableNextColumn();
        settings_label("models.load");
        if (two_columns) {
            ImGui::TableNextColumn();
            settings_label("models.unload");
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
        }
        int load = static_cast<int>(synthesis.load_policy), unload = static_cast<int>(synthesis.unload_policy);
        ImGui::SetNextItemWidth(-1);
        if (ImGui::Combo("##load-model", &load, load_labels.data(), int(load_labels.size())))
            synthesis.load_policy = static_cast<LoadPolicy>(load);
        if (two_columns) ImGui::TableNextColumn();
        else settings_label("models.unload");
        ImGui::SetNextItemWidth(-1);
        if (ImGui::Combo("##unload-model", &unload, unload_labels.data(), int(unload_labels.size())))
            synthesis.unload_policy = static_cast<UnloadPolicy>(unload);
        if (two_columns) end_paired_fields();
        if (synthesis.unload_policy == UnloadPolicy::Inactivity) {
            settings_label("models.primary_idle_minutes");
            ImGui::SetNextItemWidth(-1);
            ImGui::SliderInt("##model-idle-minutes", &draft.idle_minutes_draft, 1, 60);
            if (ImGui::IsItemDeactivatedAfterEdit()) synthesis.idle_minutes = draft.idle_minutes_draft;
        }
        const bool secondary_columns = begin_paired_fields("secondary-model-policies", paired_model_fields_min_width);
        if (secondary_columns) ImGui::TableNextColumn();
        settings_label("models.allow_secondary", "models.secondary_hint");
        if (secondary_columns) {
            ImGui::TableNextColumn();
            ImGui::BeginDisabled(!synthesis.allow_secondary);
            settings_label("models.secondary_unload");
            ImGui::EndDisabled();
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
        }
        ImGui::BeginDisabled(service->busy() || !owners.empty());
        const auto permissions = std::array{ui.text("models.secondary_blocked"), ui.text("models.secondary_allowed")};
        int permission = synthesis.allow_secondary ? 1 : 0;
        ImGui::SetNextItemWidth(-1);
        if (ImGui::Combo("##secondary-permission", &permission, permissions.data(), int(permissions.size())))
            synthesis.allow_secondary = permission == 1;
        ImGui::EndDisabled();

        if (secondary_columns) ImGui::TableNextColumn();
        ImGui::BeginDisabled(!synthesis.allow_secondary);
        if (!secondary_columns) settings_label("models.secondary_unload");
        int secondary = static_cast<int>(synthesis.secondary_unload);
        ImGui::SetNextItemWidth(-1);
        if (ImGui::Combo("##secondary-unload", &secondary, unload_labels.data(), int(unload_labels.size())))
            synthesis.secondary_unload = static_cast<UnloadPolicy>(secondary);
        ImGui::EndDisabled();
        if (secondary_columns) end_paired_fields();

        if (synthesis.allow_secondary && synthesis.secondary_unload == UnloadPolicy::Inactivity) {
            settings_label("models.secondary_idle_minutes");
            ImGui::SetNextItemWidth(-1);
            ImGui::SliderInt("##secondary-idle-minutes", &draft.secondary_idle_draft, 1, 60);
            if (ImGui::IsItemDeactivatedAfterEdit()) synthesis.secondary_idle_minutes = draft.secondary_idle_draft;
        }
        ImGui::EndDisabled();
        draw_feedback(status.error.c_str(), FeedbackTone::Error);
    }
    ImGui::EndChild();
    return model_selected;
}

void Provider::draw_generation_settings(bool ready) {
    if (ImGui::BeginChild("generation-settings", {}, card_flags)) {
        window->help_heading(ui.text("generation.title"), ui.text("generation.defaults_hint"));
        ImGui::BeginDisabled(!ready);
        const bool columns = begin_paired_fields("generation-options", paired_engine_fields_min_width);
        const auto draw_pair = [&](const char* left, const char* left_hint, const char* right, const char* right_hint,
                                   auto draw_left, auto draw_right) {
            if (columns) {
                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                settings_label(left, left_hint);
                ImGui::TableNextColumn();
                settings_label(right, right_hint);
                ImGui::TableNextRow();
                ImGui::TableNextColumn();
            } else {
                settings_label(left, left_hint);
            }
            ImGui::SetNextItemWidth(std::min(180.f, ImGui::GetContentRegionAvail().x));
            draw_left();
            if (columns) ImGui::TableNextColumn();
            else settings_label(right, right_hint);
            ImGui::SetNextItemWidth(std::min(180.f, ImGui::GetContentRegionAvail().x));
            draw_right();
        };
        const auto draw_float = [&](const char* id, float& saved, float& draft, SynthesisRange<float> range) {
            ImGui::InputFloat(id, &draft, 0.f, 0.f, "%.3f");
            if (ImGui::IsItemDeactivatedAfterEdit()) {
                if (range.contains(draft)) saved = draft;
                else draft = saved;
            }
        };
        draw_pair("generation.temperature", "generation.temperature_hint", "generation.seed", "generation.seed_hint", [&] {
            draw_float("##temperature", synthesis.generation.temperature,
                       draft.generation_draft.temperature, synthesis_limits::temperature);
        }, [&] {
            ImGui::InputScalar("##seed", ImGuiDataType_U64, &draft.generation_draft.seed);
            if (ImGui::IsItemDeactivatedAfterEdit()) synthesis.generation.seed = draft.generation_draft.seed;
        });
        draw_pair("generation.duration", "generation.duration_hint", "generation.tokens", "generation.tokens_hint", [&] {
            draw_float("##duration", synthesis.generation.duration,
                       draft.generation_draft.duration, synthesis_limits::duration);
        }, [&] {
            ImGui::InputInt("##max-tokens", &draft.generation_draft.tokens, 0);
            if (ImGui::IsItemDeactivatedAfterEdit()) {
                if (synthesis_limits::tokens.contains(draft.generation_draft.tokens))
                    synthesis.generation.tokens = draft.generation_draft.tokens;
                else draft.generation_draft.tokens = synthesis.generation.tokens;
            }
        });
        draw_pair("generation.gain", "generation.gain_hint", "generation.guidance", "generation.guidance_hint", [&] {
            draw_float("##gain", synthesis.generation.gain,
                       draft.generation_draft.gain, synthesis_limits::gain);
        }, [&] {
            int guidance = 1;
            ImGui::InputInt("##guidance", &guidance, 0, 0, ImGuiInputTextFlags_ReadOnly);
        });
        if (columns) end_paired_fields();
        if (ImGui::Button(ui.label("generation.reset"))) synthesis.generation = draft.generation_draft = GenerationDefaults{};
        ImGui::EndDisabled();
    }
    ImGui::EndChild();
}

void Provider::draw_settings(bool ready) {
    auto& speech = synthesis.speech.current;
    draw_engine_settings();
    ready = ready && service->ready();
    const auto previous = synthesis;
    bool speech_selected = draw_model_settings(ready);
    draw_models_folder(ready);
    if (ImGui::BeginChild("voice-settings", {}, card_flags)) {
        window->help_heading(ui.text("voice.title"), ui.text("voice.default_help"));
        ImGui::BeginDisabled(!ready || local_request || player->playing());
        const bool paired = begin_paired_fields("voice-selection", paired_model_fields_min_width);
        const bool catalog_available = catalog_cache.is_object();
        const bool language_available = catalog_available && speech.model == "phonon-40m-multilingual" &&
            std::any_of(catalog_cache.at("voices").begin(), catalog_cache.at("voices").end(),
                [](const Json& voice) { return voice.at("language") != "en"; });
        if (paired) ImGui::TableNextColumn();
        ImGui::BeginDisabled(!language_available);
        settings_label("voice.language");
        ImGui::EndDisabled();
        if (paired) {
            ImGui::TableNextColumn();
            settings_label("voice.selection");
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
        }
        ImGui::BeginDisabled(!language_available);
        ImGui::SetNextItemWidth(-1);
        if (ImGui::BeginCombo("##voice-language", catalog_available ? ui.text(selected_language().name) : "—")) {
            for (const auto& item : languages) {
                if (!language_has_voice(catalog_cache.at("voices"), item.code)) continue;
                if (ImGui::Selectable(ui.label(item.name), speech.language == item.code)) {
                    speech_selected = true;
                    if (speech.language == item.code) continue;
                    speech.language = item.code;
                    speech.voice = "default";
                }
            }
            ImGui::EndCombo();
        }
        ImGui::EndDisabled();
        if (paired) ImGui::TableNextColumn();
        else settings_label("voice.selection");
        ImGui::SetNextItemWidth(-1);
        if (catalog_available) {
            const auto& voices = catalog_cache.at("voices");
            const auto selected = speech.voice == "default" ? voices.end() :
                std::find_if(voices.begin(), voices.end(), [&](const auto& entry) {
                    return entry.value("voice_id", "") == speech.voice;
                });
            const std::string current_voice_name = selected == voices.end() ?
                ui.text("voice.default") : selected->value("name", "");
            if (ImGui::BeginCombo("##default-voice", current_voice_name.c_str())) {
                window->edit_text("##voice-search", search, 0, ui.text("voice.search"));
                if (ImGui::Selectable(ui.label("voice.default"), speech.voice == "default")) {
                    speech.voice = "default";
                    speech_selected = true;
                }
                auto folded = [](std::string value) {
                    for (auto& ch : value) if (ch >= 'A' && ch <= 'Z') ch += 'a' - 'A';
                    return value;
                };
                const auto query = folded(search);
                for (const auto& entry : voices) {
                    if (entry.value("language", "") != speech.language) continue;
                    const auto name = entry.value("name", "") + " (" + entry.value("locale", "") + ")";
                    const auto id = entry.value("voice_id", "");
                    if (folded(name).find(query) == std::string::npos && folded(id).find(query) == std::string::npos)
                        continue;
                    if (ImGui::Selectable((name + "###" + id).c_str(), id == speech.voice)) {
                        speech.voice = id;
                        speech_selected = true;
                    }
                }
                ImGui::EndCombo();
            }
        } else {
            ImGui::BeginDisabled();
            if (ImGui::BeginCombo("##default-voice", "—")) ImGui::EndCombo();
            ImGui::EndDisabled();
        }
        if (paired) end_paired_fields();
        ImGui::EndDisabled();
        draw_listen(LocalAction::Voice, ready);
    }
    ImGui::EndChild();

    draw_generation_settings(ready);
    if (ImGui::BeginChild("radio-settings", {}, card_flags)) {
        window->help_heading(ui.text("radio.default"), ui.text("radio.hint"));
        ImGui::BeginDisabled(!ready || local_request);
        const auto radio_size = push_compact_control_style();
        if (ImGui::RadioButton(ui.label("radio.sera"), !synthesis.faa)) synthesis.faa = false;
        const auto* faa_label = ui.label("radio.faa");
        same_line_if_fits(radio_size + compact_control_label_gap + ImGui::CalcTextSize(faa_label, nullptr, true).x);
        if (ImGui::RadioButton(faa_label, synthesis.faa)) synthesis.faa = true;
        pop_compact_control_style();
        ImGui::EndDisabled();
        const auto error = service->preferences_error();
        draw_feedback(error.c_str(), FeedbackTone::Error);
        if (!invalid_setting.empty()) {
            const auto warning = ui.format("error.profile_setting", {{"setting", invalid_setting}});
            draw_feedback(warning.c_str(), FeedbackTone::Warning);
        }
    }
    ImGui::EndChild();
    if (ImGui::BeginChild("interface-settings", {}, card_flags)) {
        window->section_heading(ui.text("interface.language"), true);
        const char* choices[] = {ui.text("interface.auto"), "English", "Français", "Español"};
        ImGui::SetNextItemWidth(-1);
        int selection = requested_language;
        if (ImGui::Combo("##interface.language", &selection, choices, IM_ARRAYSIZE(choices)))
            request_interface_language(selection);
        if (language_save_failed) draw_feedback(ui.text("error.preferences"), FeedbackTone::Error);
    }
    ImGui::EndChild();
    apply_synthesis_preferences(previous, speech_selected);
}

void Provider::draw_test(bool ready) {
    if (ImGui::BeginChild("pronunciation-card", {}, card_flags)) {
        window->section_heading(ui.text("test.title"));
        ImGui::BeginDisabled(!ready || local_request != 0);
        const char* profiles[] = {synthesis.faa ? ui.text("radio.inherit_faa") : ui.text("radio.inherit_sera"),
                                  ui.text("radio.sera"), ui.text("radio.faa")};
        if (ImGui::Combo("###test.profile", &test_profile, profiles, IM_ARRAYSIZE(profiles))) {
            prepared.clear();
            info.clear();
        }
        settings_label("test.sample", "test.hint");
        if (window->edit_text("##sample", text, 92)) {
            prepared.clear();
            info.clear();
        }
        ImGui::EndDisabled();
        settings_label("test.prepared");
        const bool preparing = local_request && local_action == LocalAction::Pronunciation;
        if (preparing) {
            const auto* state = cancelling_preview ? "test.cancelling" :
                service->request_queued(local_client, local_request) ? "test.waiting" : "test.preparing";
            draw_feedback(ui.text(state));
        } else if (prepared.empty()) draw_feedback("—");
        else ImGui::TextWrapped("%s", prepared.c_str());
        if (preparing) {
            ImGui::BeginDisabled(cancelling_preview);
            if (ImGui::Button(ui.label("test.cancel"))) {
                // The request may already have completed on the worker. Discard its result in either case.
                service->cancel(local_client, local_request);
                cancelling_preview = true;
            }
            ImGui::EndDisabled();
        } else {
            ImGui::BeginDisabled(!ready || local_request || player->playing());
            if (ImGui::Button(ui.label("test.prepare"))) start_local(LocalAction::Pronunciation);
            ImGui::EndDisabled();
        }
        ImGui::SameLine();
        draw_listen(LocalAction::Listen, ready);
    }
    ImGui::EndChild();
}

void Provider::draw_activity() {
    const auto room = ImGui::GetContentRegionAvail().x;
    const auto right = ImGui::GetCursorPosX() + room;
    window->section_heading(ui.text("activity.title"));
    const auto enabled = [](const auto& client) { return XPLMIsPluginEnabled(client.first) != 0; };
    const auto count = std::count_if(clients.begin(), clients.end(), enabled);
    const auto client_label = ui.format("activity.clients", {{"count", std::to_string(count)}}) + "###client-list";
    const auto& style = ImGui::GetStyle();
    const float arrow_width = ImGui::GetFontSize();
    const float width = ImGui::CalcTextSize(client_label.c_str(), nullptr, true).x +
        2 * style.FramePadding.x + 8.f + arrow_width;
    if (ImGui::GetItemRectSize().x + width + style.ItemSpacing.x <= room)
        ImGui::SameLine(right - width);
    else if (width <= room)
        ImGui::SetCursorPosX(right - width);
    ImGui::PushStyleVar(ImGuiStyleVar_ButtonTextAlign, {0.f, .5f});
    if (ImGui::Button(client_label.c_str(), {width, 0.f})) ImGui::OpenPopup("client-list-popup");
    ImGui::PopStyleVar();
    const auto corner = ImGui::GetItemRectMax();
    draw_disclosure_triangle(ImGui::IsPopupOpen("client-list-popup"));
    ImGui::SetNextWindowPos({corner.x, corner.y + 6.f}, ImGuiCond_Appearing, {1.f, 0.f});
    ImGui::SetNextWindowSizeConstraints({std::min(240.f, room), 0.f}, {std::min(360.f, room), 300.f});
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, {style.ItemSpacing.x, 7.f});
    if (ImGui::BeginPopup("client-list-popup")) {
        ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + std::max(1.f, std::min(328.f, room - 24.f)));
        draw_feedback(ui.text(count ? "activity.clients_help" : "activity.clients_empty"));
        for (const auto& client : clients) {
            if (!enabled(client)) continue;
            const auto& [id, name] = client;
            ImGui::Separator();
            ImGui::TextWrapped("%s", name.empty() ?
                ui.format("activity.client", {{"id", std::to_string(id)}}).c_str() : name.c_str());
        }
        ImGui::PopTextWrapPos();
        ImGui::EndPopup();
    }
    ImGui::PopStyleVar();
    constexpr auto mouse_button = ImGuiMouseButton_Left;
    const bool clicked = ImGui::IsMouseClicked(mouse_button);
    const bool released = ImGui::IsMouseReleased(mouse_button);
    if (clicked || (!released && !ImGui::IsMouseDown(mouse_button))) pressed_activity_request = 0;
    for (auto& entry : activity) {
        auto& row = entry.second;
        const bool stream = row.delivery == XSPEAK_STREAM;
        const auto id = std::to_string(entry.first);
        ImGui::PushID(id.c_str());
        const char* status = row.status == XSPEAK_OK ? ui.text("activity.completed") :
                             row.chunks && row.status != XSPEAK_CANCELLED ? ui.text("activity.interrupted") : ui.text(status_key(row.status));
        const auto color = row.status == XSPEAK_OK ? status_green :
                           row.status == XSPEAK_CANCELLED ? IM_COL32(179, 189, 202, 255) : status_red;
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, {style.WindowPadding.x, 12.f});
        const bool visible = ImGui::BeginChild("request", {}, card_flags);
        ImGui::PopStyleVar();
        if (visible) {
            bool open = false;
            bool over_heading = false;
            const auto indent = ImGui::GetTreeNodeToLabelSpacing();
            const auto status_width = ImGui::CalcTextSize(status).x;
            const auto status_column = std::min(status_width + 2.f, ImGui::GetContentRegionAvail().x * .45f);
            ImGui::PushStyleVar(ImGuiStyleVar_CellPadding, {style.CellPadding.x, 0.f});
            if (ImGui::BeginTable("request-heading", 2, ImGuiTableFlags_NoPadOuterX)) {
                ImGui::TableSetupColumn("##client", ImGuiTableColumnFlags_WidthStretch);
                ImGui::TableSetupColumn("##status", ImGuiTableColumnFlags_WidthFixed, status_column);
                ImGui::TableNextColumn();
                const bool clipped = ImGui::CalcTextSize(row.name.c_str()).x + indent > ImGui::GetContentRegionAvail().x;
                ImGui::PushStyleColor(ImGuiCol_HeaderHovered, IM_COL32(0, 0, 0, 0));
                ImGui::PushStyleColor(ImGuiCol_HeaderActive, IM_COL32(0, 0, 0, 0));
                ImGui::SetNextItemOpen(row.expanded, ImGuiCond_Always);
                open = ImGui::TreeNodeEx("detail", ImGuiTreeNodeFlags_SpanAllColumns | ImGuiTreeNodeFlags_NoTreePushOnOpen,
                                         "%s", row.name.c_str());
                row.expanded = open;
                over_heading = ImGui::IsMouseHoveringRect(ImGui::GetItemRectMin(), ImGui::GetItemRectMax(), false);
                ImGui::PopStyleColor(2);
                if (clipped) wrapped_item_tooltip(row.name.c_str());
                ImGui::TableNextColumn();
                const auto offset = ImGui::GetContentRegionAvail().x - status_width;
                ImGui::PushStyleColor(ImGuiCol_Text, color);
                if (offset >= 0.f) {
                    ImGui::SetCursorPosX(ImGui::GetCursorPosX() + offset);
                    ImGui::TextUnformatted(status);
                } else {
                    ImGui::TextWrapped("%s", status);
                }
                ImGui::PopStyleColor();
                ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, {style.ItemSpacing.x, 6.f});
                ImGui::EndTable();
                ImGui::PopStyleVar();
            }
            ImGui::PopStyleVar();
            ImGui::Indent(indent);
            ImGui::TextDisabled("%s  ·  %s", stream ? ui.text("activity.stream") : ui.text("activity.complete"), row.time.c_str());
            if (open) {
                const auto timing = [](const char* label, double value) {
                    ImGui::TextDisabled("%s", label);
                    ImGui::TextUnformatted(timing_label(value).c_str());
                };
                if (ImGui::BeginTable("timings", 3)) {
                    ImGui::TableNextColumn();
                    timing(ui.text("activity.queue"), row.queue_ms);
                    ImGui::TableNextColumn();
                    timing(ui.text("activity.first"), row.first_ms);
                    ImGui::TableNextColumn();
                    timing(ui.text("activity.total"), row.total_ms);
                    ImGui::EndTable();
                }
                if (row.chunks) {
                    char seconds[32]{};
                    std::snprintf(seconds, sizeof(seconds), "%.2f", double(row.samples) / XSPEAK_SAMPLE_RATE);
                    const auto summary = ui.format(stream ? "activity.blocks" : "activity.buffer",
                        {{"count", std::to_string(row.chunks)}, {"seconds", seconds}});
                    draw_feedback(summary.c_str());
                }
                if (row.status != XSPEAK_OK) {
                    ImGui::PushStyleColor(ImGuiCol_Text, color);
                    ImGui::TextWrapped("%s", row.detail.empty() ? ui.text(status_key(row.status)) : row.detail.c_str());
                    ImGui::PopStyleColor();
                }
            }
            ImGui::Unindent(indent);
            // The tree node handles clicks on the heading and keyboard activation.
            if ((clicked || released) &&
                ImGui::IsWindowHovered(ImGuiHoveredFlags_ChildWindows | ImGuiHoveredFlags_NoPopupHierarchy)) {
                if (clicked && !over_heading) pressed_activity_request = entry.first;
                if (released && pressed_activity_request == entry.first &&
                    !ImGui::IsMouseDragPastThreshold(mouse_button)) row.expanded = !open;
            }
        }
        ImGui::EndChild();
        if (&entry != &activity.back())
            ImGui::SetCursorPosY(ImGui::GetCursorPosY() - style.ItemSpacing.y + 8.f);
        ImGui::PopID();
    }
    if (released) pressed_activity_request = 0;
    draw_feedback(ui.text(activity.empty() ? "activity.empty" : "activity.hint"));
}

void Provider::draw_diagnostic() {
    const auto engine = service->engine_status();
    const auto model_status = service->model_status();
    std::string engine_label = ui.text(engine_state_key(engine));
    if (const auto* detail = engine_failure_key(engine.failure)) engine_label += std::string(" · ") + ui.text(detail);
    const auto loaded_model = model_status.state == ModelState::Ready ?
        model_with_format(model_status.loaded_model, model_status.weight_format) : "—";
    const auto secondary = service->secondary_model_status();
    const auto secondary_label = secondary.state == ModelState::Ready ? model_with_format(secondary.loaded_model, secondary.weight_format) :
        secondary.state == ModelState::Loading ? ui.text("models.secondary_loading") :
        ui.text(!synthesis.allow_secondary && engine.synthesis_limit == 1 ? "models.secondary_blocked" : "models.secondary_unloaded");
    const bool storage_failed = engine_preferences_failed || language_save_failed || !service->preferences_error().empty();
    std::string engine_version;
    if (!engine.phonon_version.empty()) engine_version = "Phonon " + engine.phonon_version;
    if (!engine.version.empty()) {
        if (!engine_version.empty()) engine_version += " · ";
        engine_version += "xspeak-engine " + engine.version;
    }
    struct Field {
        const char* label;
        std::string value;
        std::optional<FeedbackTone> tone = std::nullopt;
    };
    const Field fields[] = {
        {"X-Speech Speak", XSPEAK_VERSION},
        {"X-Plane / SDK", std::to_string(xplane_version) + " / " + std::to_string(sdk_version)},
        {"ABI", std::to_string(XSPEAK_ABI_VERSION)},
        {ui.text("diagnostic.engine"), engine_label, engine.failure == EngineFailure::None ?
            std::nullopt : std::optional{engine_failure_tone(engine.failure)}},
        {ui.text("diagnostic.engine_version"), engine_version.empty() ? "—" : engine_version},
        {ui.text("engine.threads"), engine.threads ? std::to_string(engine.threads) : "—"},
        {ui.text("engine.synthesis_limit_effective"), engine.ready && !engine.sleeping ?
                                                   std::to_string(engine.synthesis_limit) : "—"},
        {ui.text("engine.cache_used"), cache_status_text(engine.cache)},
        {ui.text("engine.memory"), engine_memory_text(engine.resident_bytes)},
        {ui.text("models.primary"), loaded_model},
        {ui.text("diagnostic.model_state"), ui.text(model_state_key(model_status.state))},
        {ui.text("models.secondary"), secondary_label, secondary.state == ModelState::Unloaded ?
            std::optional{FeedbackTone::Neutral} : std::nullopt},
        {ui.text("diagnostic.audio"), ui.format("diagnostic.audio_format", {{"rate", std::to_string(XSPEAK_SAMPLE_RATE)}})},
        {ui.text("diagnostic.settings_storage"), storage_failed ? ui.text("error.preferences") : "OK",
            storage_failed ? FeedbackTone::Error : FeedbackTone::Neutral}
    };
    std::array<Field, 4> timing_fields{};
    std::string tested_model;
    if (last_test) {
        tested_model = model_with_format(last_test->model, last_test->format);
        timing_fields = {{
            {ui.text("activity.queue"), timing_label(last_test->queue_ms)},
            {ui.text("diagnostic.test_setup"), timing_label(last_test->setup_ms)},
            {ui.text("diagnostic.test_first_audio"), timing_label(last_test->first_ms)},
            {ui.text("diagnostic.test_total"), timing_label(last_test->total_ms)}
        }};
    }
    const auto incidents = service->recent_incidents();
    const auto incident_lines = [&](const Incident& incident) {
        const auto* code = incident.status == XSPEAK_ENGINE_LOST ? "XSPEAK_ENGINE_LOST" :
            incident.status == XSPEAK_TIMEOUT ? "XSPEAK_TIMEOUT" : "XSPEAK_ENGINE_ERROR";
        const auto* message = incident.source == IncidentSource::Model ? "diagnostic.preload_failed" :
            incident.source == IncidentSource::Pronunciation ? "diagnostic.preparation_failed" :
            status_key(incident.status);
        return std::pair{local_time(incident.time) + " · " + code, ui.text(message)};
    };
    if (clipboard_copy.valid() && clipboard_copy.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
        try { clipboard_result = clipboard_copy.get(); }
        catch (const std::exception&) { clipboard_result = false; }
        clipboard_copy = {};
    }

    ImGui::BeginDisabled(clipboard_copy.valid());
    if (ImGui::Button(ui.label("diagnostic.copy"))) {
        std::string report;
        for (const auto& field : fields) report += std::string(field.label) + ": " + field.value + "\n";
        if (last_test) {
            report += std::string("\n") + ui.text("diagnostic.last_test_timings") + "\n" + tested_model + "\n";
            for (const auto& field : timing_fields) report += std::string(field.label) + ": " + field.value + "\n";
        }
        if (!incidents.empty()) {
            report += std::string("\n") + ui.text("diagnostic.incidents") + "\n";
            for (const auto& incident : incidents) {
                const auto [heading, description] = incident_lines(incident);
                report += heading + " · " + description + "\n";
            }
        }
        clipboard_result.reset();
        try {
            clipboard_copy = window->copy_text(std::move(report));
        } catch (const std::exception&) { clipboard_result = false; }
    }
    ImGui::EndDisabled();
    if (clipboard_result) {
        draw_feedback(ui.text(*clipboard_result ? "diagnostic.copied" : "diagnostic.copy_failed"),
                      *clipboard_result ? FeedbackTone::Neutral : FeedbackTone::Error);
    }
    const auto draw_fields = [](const char* table, const auto& rows) {
        const auto label_width = std::min(174.f, ImGui::GetContentRegionAvail().x * 0.44f);
        if (ImGui::BeginTable(table, 2, ImGuiTableFlags_NoPadOuterX)) {
            ImGui::TableSetupColumn("##label", ImGuiTableColumnFlags_WidthFixed, label_width);
            ImGui::TableSetupColumn("##value", ImGuiTableColumnFlags_WidthStretch);
            for (const auto& [label, value, tone] : rows) {
                ImGui::TableNextColumn();
                draw_feedback(label);
                ImGui::TableNextColumn();
                if (tone) draw_feedback(value.c_str(), *tone);
                else ImGui::TextWrapped("%s", value.c_str());
            }
            ImGui::EndTable();
        }
    };
    if (ImGui::BeginChild("diagnostic-state", {}, card_flags)) {
        window->section_heading(ui.text("diagnostic.state"));
        draw_fields("diagnostic-fields", fields);
    }
    ImGui::EndChild();

    if (ImGui::BeginChild("diagnostic-test", {}, card_flags)) {
        window->section_heading(ui.text("diagnostic.last_test_timings"));
        if (last_test) {
            draw_feedback(tested_model.c_str());
            draw_fields("test-timing-fields", timing_fields);
        } else {
            draw_feedback(ui.text("diagnostic.no_test"));
        }
    }
    ImGui::EndChild();

    if (ImGui::BeginChild("diagnostic-incidents", {}, card_flags)) {
        window->section_heading(ui.text("diagnostic.incidents"));
        if (incidents.empty()) draw_feedback(ui.text("diagnostic.no_incidents"));
        for (const auto& incident : incidents) {
            const auto [heading, description] = incident_lines(incident);
            draw_feedback(heading.c_str());
            draw_feedback(description, FeedbackTone::Error);
        }
    }
    ImGui::EndChild();
}

void Provider::draw() {
    const auto now = Clock::now();
    if (now >= next_memory_sample) {
        service->request_engine_memory_sample();
        next_memory_sample = now + memory_sample_interval;
    }
    load_profile();
    const bool ready = profile_loaded && service->ready();
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, {12, 14});
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, {10, 6});
    ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 6.f);
    ImGui::PushStyleVar(ImGuiStyleVar_PopupRounding, 6.f);
    ImGui::PushStyleVar(ImGuiStyleVar_TabRounding, 5.f);
    ImGui::PushStyleVar(ImGuiStyleVar_TabBarOverlineSize, 2.f);
    ImGui::PushStyleColor(ImGuiCol_ChildBg, {0.164f, 0.176f, 0.199f, 1.f});
    ImGui::PushStyleColor(ImGuiCol_PopupBg, {0.16f, 0.176f, 0.199f, 1.f});
    ImGui::PushStyleColor(ImGuiCol_Border, {0.25f, 0.27f, 0.30f, 1.f});
    ImGui::PushStyleColor(ImGuiCol_FrameBg, {0.207f, 0.226f, 0.267f, 1.f});
    ImGui::PushStyleColor(ImGuiCol_Button, {0.205f, 0.256f, 0.330f, 1.f});
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, {0.23f, 0.45f, 0.68f, 1.f});
    ImGui::PushStyleColor(ImGuiCol_Tab, {0.165f, 0.187f, 0.225f, 1.f});
    ImGui::PushStyleColor(ImGuiCol_TabSelected, {0.21f, 0.32f, 0.48f, 1.f});
    ImGui::PushStyleColor(ImGuiCol_TabSelectedOverline, IM_COL32(66, 150, 250, 255));
    if (begin_settings_tabs("settings-tabs")) {
        if (begin_settings_tab(ui.label("menu.settings"))) {
            if (begin_scroll_page("settings-scroll"))
                draw_settings(ready);
            ImGui::EndChild();
            ImGui::EndTabItem();
        }
        if (begin_settings_tab(ui.label("tab.test"))) {
            if (begin_scroll_page("test-scroll"))
                draw_test(ready);
            ImGui::EndChild();
            ImGui::EndTabItem();
        }
        if (begin_settings_tab(ui.label("tab.activity"))) {
            if (begin_scroll_page("activity-scroll"))
                draw_activity();
            ImGui::EndChild();
            ImGui::EndTabItem();
        }
        if (begin_settings_tab(ui.label("tab.diagnostic"))) {
            if (begin_scroll_page("diagnostic-scroll"))
                draw_diagnostic();
            ImGui::EndChild();
            ImGui::EndTabItem();
        }
        end_settings_tabs();
    }
    ImGui::PopStyleColor(9);
    ImGui::PopStyleVar(6);
}

}

PLUGIN_API int XPluginStart(char* name, char* signature, char* description) {
    metadata(name, signature, description, "X-Speech Speak", XSPEAK_PROVIDER_SIGNATURE, "Offline text to speech for X-Plane plugins");
    XPLMEnableFeature("XPLM_USE_NATIVE_PATHS", 1);
    return 1;
}
PLUGIN_API void XPluginStop() {
    auto instance = std::exchange(provider, {});
    if (instance) instance->disable();
}
PLUGIN_API int XPluginEnable() {
    try {
        provider = std::make_shared<Provider>();
        provider->enable();
        return 1;
    } catch (const std::exception&) {
        if (provider) provider->disable();
        provider.reset();
        XPLMDebugString("X-Speech Speak: enable failed\n");
        return 0;
    }
}
PLUGIN_API void XPluginDisable() { XPluginStop(); }
PLUGIN_API void XPluginReceiveMessage(XPLMPluginID sender, int message, void* parameter) {
    if (!provider || message != XSPEAK_MESSAGE_REQUEST || !parameter) return;
    // Inspect the stable header before interpreting the payload as this ABI's XSpeakRequest.
    std::uint32_t header[2];
    std::memcpy(header, parameter, sizeof(header));
    const auto [version, size] = header;
    constexpr auto status_offset = offsetof(XSpeakRequest, status);
    if (size < status_offset + sizeof(std::uint32_t)) return;
    if (version != XSPEAK_ABI_VERSION || size < sizeof(XSpeakRequest)) {
        const std::uint32_t status = XSPEAK_BAD_ABI;
        std::memcpy(static_cast<char*>(parameter) + status_offset, &status, sizeof(status));
        return;
    }
    try { provider->request(sender, *static_cast<XSpeakRequest*>(parameter)); }
    catch (const std::exception&) { XPLMDebugString("X-Speech Speak: request failed\n"); }
}
