#include "clipboard.hpp"
#include "locale.hpp"
#include "player.hpp"
#include "plugin.hpp"
#include "service.hpp"
#include "window.hpp"

#include <XPLMDataAccess.h>
#include <XPLMMenus.h>
#include <XPLMProcessing.h>
#include <XPLMUtilities.h>
#include <misc/cpp/imgui_stdlib.h>

#include <algorithm>
#include <array>
#include <chrono>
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
#include <utility>

namespace {
using namespace xspeak;
Locale ui;
const char* default_model = "phonon-40m-en";
constexpr int local_client = -100;
using Clock = std::chrono::steady_clock;
constexpr auto card_flags = ImGuiChildFlags_AlwaysUseWindowPadding | ImGuiChildFlags_AutoResizeY;
constexpr ImVec4 primary_button{0.16f, 0.36f, 0.57f, 1.f};
constexpr ImU32 status_green = IM_COL32(135, 211, 164, 255);
constexpr ImU32 status_amber = IM_COL32(230, 187, 130, 255);
constexpr ImU32 status_gray = IM_COL32(137, 147, 159, 255);
constexpr ImU32 status_red = IM_COL32(234, 146, 147, 255);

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

struct EnginePreferences {
    bool enabled = true;
    unsigned threads = 2;
    SynthesisTimeouts timeouts;
};

EnginePreferences read_engine_preferences(const fs::path& path, unsigned available) {
    EnginePreferences result;
    result.threads = std::min(2u, available);
    std::ifstream file(path, std::ios::binary);
    char bytes[1024];
    if (!file || file.read(bytes, sizeof(bytes)) || !file.eof() || file.bad()) return result;
    const auto json = Json::parse(bytes, bytes + file.gcount(), nullptr, false);
    if (!json.is_object()) return result;
    if (const auto saved = json.find("enabled"); saved != json.end() && saved->is_boolean())
        result.enabled = saved->get<bool>();
    if (const auto saved = json.find("cpu_threads"); saved != json.end() && saved->is_number_unsigned())
        result.threads = static_cast<unsigned>(std::clamp(saved->get<std::uint64_t>(), std::uint64_t(1), std::uint64_t(available)));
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

bool save_engine_preferences(const fs::path& path, EnginePreferences preferences) {
    auto temporary = path;
    temporary += ".tmp";
    std::ofstream file(temporary, std::ios::binary | std::ios::trunc);
    file << Json{{"enabled", preferences.enabled},
                 {"cpu_threads", preferences.threads},
                 {"first_audio_timeout_seconds", preferences.timeouts.first_audio_seconds},
                 {"audio_gap_timeout_seconds", preferences.timeouts.audio_gap_seconds}}.dump(2) << '\n';
    file.close();
    std::error_code error;
    if (file) {
        fs::rename(temporary, path, error);
        if (!error) return true;
    }
    fs::remove(temporary, error);
    return false;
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

    double elapsed_ms() const {
        return std::chrono::duration<double, std::milli>(Clock::now() - accepted).count();
    }
};

enum class LocalAction { Pronunciation, Listen, Voice };
enum class LoadPolicy { FirstUse, Activation };
enum class UnloadPolicy { AfterUse, Deactivation, Inactivity };
constexpr int default_idle_minutes = 5;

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
    void draw_model_settings(bool ready);
    void apply_unload_policy();
    void schedule_preload();
    void draw_test(bool ready);
    void draw_activity();
    void draw_diagnostic();
    void apply_interface_language();
    void draw_listen(LocalAction action, bool ready);
    void start_local(LocalAction action);
    std::unique_ptr<Service> service;
    std::unique_ptr<Window> window;
    std::unique_ptr<Player> player;
    std::map<std::uint64_t, RequestActivity> owners;
    std::deque<std::pair<std::uint64_t, RequestActivity>> activity;
    std::map<XPLMPluginID, std::string> clients;
    std::future<bool> clipboard_copy;
    std::optional<bool> clipboard_result;
    XPLMMenuID menu = nullptr;
    int menu_item = -1;
    int settings_item = -1;
    fs::path locale_root, locale_preferences, engine_preferences_path;
    const unsigned available_threads = std::max(1u, std::thread::hardware_concurrency());
    EnginePreferences engine_preferences;
    SynthesisTimeouts timeout_draft;
    bool engine_preferences_failed = false;
    int xplane_version = 0, sdk_version = 0;
    int interface_language = 0, requested_language = 0;
    bool language_save_failed = false;
    std::string model = default_model, language = "en", voice = "default";
    std::string pending_model;
    std::string search, prepared, info, voice_info;
    std::string folder_draft, folder_feedback;
    std::string text = "Maintain {speed:300} knots. Contact tower on {frequency:118.050}.";
    bool profile_loaded = false, accepting = false;
    bool faa = false;
    LoadPolicy load_policy = LoadPolicy::FirstUse;
    UnloadPolicy unload_policy = UnloadPolicy::Inactivity;
    int idle_minutes = default_idle_minutes;
    int idle_minutes_draft = default_idle_minutes;
    Json catalog_cache;
    std::uint64_t catalog_revision = 0;
    std::uint64_t local_request = 0;
    LocalAction local_action = LocalAction::Pronunciation;
    bool cancelling_preview = false;
    int test_profile = XSPEAK_DEFAULT_RADIO_PROFILE, activity_filter = 0;

    Json options() const {
        return {{"model",model}, {"language",language}, {"voice",voice},
                {"radio_profile",faa ? "faa" : "sera"}};
    }
    Json settings() const {
        auto saved = options();
        saved["model_load"] = load_policy == LoadPolicy::Activation ? "activation" : "first_use";
        saved["model_unload"] = unload_policy == UnloadPolicy::AfterUse ? "after_use" :
            unload_policy == UnloadPolicy::Deactivation ? "deactivation" : "inactivity";
        saved["model_idle_minutes"] = idle_minutes;
        return saved;
    }
    const SpokenLanguage& selected_language() const {
        const auto found = std::find_if(std::begin(languages), std::end(languages),
            [&](const auto& value) { return language == value.code; });
        return found == std::end(languages) ? languages[0] : *found;
    }
    static float tick(float, float, int, void* ref) {
        auto provider = static_cast<Provider*>(ref)->shared_from_this();
        try { provider->poll(); } catch (const std::exception&) {
            XPLMDebugString("X-Speech Speak: event dispatch failed\n");
        }
        return -1.f;
    }
    static void menu_click(void* ref, void*) { static_cast<Provider*>(ref)->window->show("X-Speech Speak"); }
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
    window = std::make_unique<Window>([this] { draw(); }, 660, 610, root / "NotoSans-Regular.ttf", true, 480);
    window->load_locale(ui, root, interface_language);
    player = std::make_unique<Player>();
    auto preferences = fs::u8path(prefs).parent_path() / "X-Speech-Speak.json";
    engine_preferences_path = preferences.parent_path() / "X-Speech-Speak-engine.json";
    engine_preferences = read_engine_preferences(engine_preferences_path, available_threads);
    timeout_draft = engine_preferences.timeouts;
    XPLMHostApplicationID host{};
    XPLMGetVersions(&xplane_version, &sdk_version, &host);
    service = std::make_unique<Service>(std::move(executable), std::move(models), preferences,
        Service::default_idle_timeout, ui.engine_strings(),
        engine_preferences.enabled ? EngineMode::Enabled : EngineMode::Disabled, engine_preferences.threads);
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
    service.reset();
    player.reset();
    window.reset();
}

void Provider::request(XPLMPluginID client, XSpeakRequest& input) {
    if (!accepting || !service) { input.status = XSPEAK_UNAVAILABLE; return; }
    load_profile();
    if (!profile_loaded && input.operation == XSPEAK_SPEAK) { input.status = XSPEAK_UNAVAILABLE; return; }
    const auto accepted = Clock::now();
    const auto status = service->request(client, input, options());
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
            const auto load_string = [&](const char* key, std::string& setting) {
                const auto value = saved.find(key);
                if (value != saved.end() && value->is_string()) setting = value->get<std::string>();
            };
            load_string("model", model);
            load_string("language", language);
            load_string("voice", voice);
            faa = saved.contains("radio_profile") && saved["radio_profile"] == "faa";
            if (saved.contains("model_load") && saved["model_load"] == "activation")
                load_policy = LoadPolicy::Activation;
            if (const auto value = saved.find("model_unload"); value != saved.end()) {
                if (*value == "after_use") unload_policy = UnloadPolicy::AfterUse;
                if (*value == "deactivation") unload_policy = UnloadPolicy::Deactivation;
            }
            if (const auto value = saved.find("model_idle_minutes"); value != saved.end() &&
                value->is_number_integer() && *value >= 1 && *value <= 60)
                idle_minutes = idle_minutes_draft = value->get<int>();
        }
        profile_loaded = true;
        apply_unload_policy();
    }
    const auto revision = service->catalog_revision();
    if (!profile_loaded || revision == catalog_revision) return;
    catalog_revision = revision;
    catalog_cache = service->catalog();
    folder_draft = service->models_folder().path;
    window->include_glyphs(folder_draft);
    folder_feedback.clear();
    const auto previous = options();
    const auto& models = catalog_cache.at("models");
    const auto available = [](const Json& entry) { return entry.value("available", false); };
    if (!pending_model.empty() && std::none_of(models.begin(), models.end(), [&](const Json& entry) {
        return available(entry) && entry.value("id", "") == pending_model;
    })) pending_model.clear();
    auto selected = std::find_if(models.begin(), models.end(), [&](const Json& entry) {
        return available(entry) && entry.value("id", "") == model;
    });
    if (selected == models.end()) {
        selected = std::find_if(models.begin(), models.end(), available);
        if (selected != models.end()) {
            model = selected->at("id").get<std::string>();
            language = "en";
            voice = "default";
        }
    }
    if (selected != models.end()) {
        const auto& supported = selected->at("languages");
        if (std::find(supported.begin(), supported.end(), language) == supported.end()) {
            language = "en";
            voice = "default";
        }
    }
    if (voice != "default") {
        const auto& voices = catalog_cache.at("voices");
        if (std::none_of(voices.begin(), voices.end(), [&](const Json& entry) {
            return entry.value("voice_id", "") == voice && entry.value("language", "") == language;
        })) voice = "default";
    }
    if (previous != options()) service->save_profile(settings());
    schedule_preload();
}

void Provider::apply_unload_policy() {
    switch (unload_policy) {
    case UnloadPolicy::AfterUse: service->set_idle_timeout(std::chrono::milliseconds(0)); break;
    case UnloadPolicy::Deactivation: service->set_idle_timeout(std::nullopt); break;
    case UnloadPolicy::Inactivity: service->set_idle_timeout(std::chrono::minutes(idle_minutes)); break;
    }
}

void Provider::schedule_preload() {
    const auto& models = catalog_cache.at("models");
    const bool available = std::any_of(models.begin(), models.end(), [&](const auto& entry) {
        return entry.value("available", false) && entry.value("id", "") == model;
    });
    service->schedule_preload(load_policy == LoadPolicy::Activation && available ? options() : Json());
}

void Provider::apply_interface_language() {
    if (requested_language == interface_language) return;
    language_save_failed = !save_interface_language(locale_preferences, requested_language);
    if (language_save_failed) {
        requested_language = interface_language;
        return;
    }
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
    load_profile();
    for (auto it = owners.begin(); it != owners.end();) {
        if (XPLMIsPluginEnabled(it->second.client)) { ++it; continue; }
        service->cancel(it->second.client, it->first);
        it = owners.erase(it);
    }
    for (const auto& event : service->drain()) {
        if (!accepting) break;
        if (event.client == local_client) {
            if (event.id != local_request) continue;
            auto& feedback = local_action == LocalAction::Voice ? voice_info : info;
            if (event.kind == XSPEAK_AUDIO) player->append(event.samples.data(), event.samples.size());
            else if (event.kind == preview_event || (event.kind == XSPEAK_DONE && local_action == LocalAction::Pronunciation)) {
                if (!cancelling_preview && event.status == XSPEAK_OK) prepared = event.detail;
                else if (event.status != XSPEAK_OK && !(cancelling_preview && event.status == XSPEAK_CANCELLED))
                    feedback = event.detail.empty() ? ui.text(status_key(event.status)) : event.detail;
                local_request = 0;
                cancelling_preview = false;
            } else if (event.kind == prepared_event) {
                if (event.status == XSPEAK_OK && local_action != LocalAction::Voice) prepared = event.detail;
                if (event.status != XSPEAK_OK) feedback = event.detail.empty() ? ui.text(status_key(event.status)) : event.detail;
            } else {
                player->finish(event.status == XSPEAK_OK);
                local_request = 0;
                if (event.status != XSPEAK_OK) feedback = event.detail.empty() ? ui.text(status_key(event.status)) : event.detail;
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
}

void Provider::start_local(LocalAction action) {
    const bool voice_preview = action == LocalAction::Voice;
    const bool prepare_only = action == LocalAction::Pronunciation;
    auto selected = options();
    if (!voice_preview && test_profile != XSPEAK_DEFAULT_RADIO_PROFILE)
        selected["radio_profile"] = test_profile == XSPEAK_FAA ? "faa" : "sera";
    auto& feedback = voice_preview ? voice_info : info;
    feedback.clear();
    if (!voice_preview) prepared.clear();
    const auto status = service->submit(local_client, voice_preview ? selected_language().sample : text,
        std::move(selected), prepare_only ? XSPEAK_COMPLETE : XSPEAK_STREAM, local_request, prepare_only);
    if (status == XSPEAK_OK) {
        local_action = action;
        if (!prepare_only) player->begin();
    } else {
        feedback = ui.text(status_key(status));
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
            player->finish(false);
        } else {
            start_local(action);
        }
    }
    ImGui::EndDisabled();
    const auto& feedback = action == LocalAction::Voice ? voice_info : info;
    if (!feedback.empty()) ImGui::TextWrapped("%s", feedback.c_str());
    if (local_action == action) {
        const auto audio_error = player->error();
        if (!audio_error.empty()) ImGui::TextWrapped("%s", ui.text(audio_error.c_str()));
    }
}

void Provider::draw_models_folder(bool ready) {
    if (ImGui::BeginChild("models-folder", {}, card_flags)) {
        const auto folder = service->models_folder();
        window->section_heading(ui.text("folder.title"));
        const auto change = [&](ModelsAction action) {
            const auto status = service->configure_models(action, action == ModelsAction::Apply ? folder_draft : "");
            folder_feedback = status == XSPEAK_OK ? "" :
                status == XSPEAK_BUSY ? ui.text("folder.wait") : ui.text(status_key(status));
        };
        const bool controls_disabled = !ready || service->busy();
        ImGui::BeginDisabled(controls_disabled);
        ImGui::SetNextItemWidth(-1);
        window->edit_text("##models-path", folder_draft, 0, ui.text("folder.hint"));
        ImGui::EndDisabled();
        if (!folder.path.empty() && folder_draft != folder.path) {
            const auto active = ui.format("folder.active", {{"path", folder.path}});
            ImGui::TextWrapped("%s", active.c_str());
        }
        ImGui::BeginDisabled(controls_disabled);
        ImGui::BeginDisabled(folder_draft.empty() || folder_draft == folder.path);
        if (ImGui::Button(ui.label("folder.apply"))) change(ModelsAction::Apply);
        ImGui::EndDisabled();
#ifdef _WIN32
        if (next_action_button(ui.label("folder.browse"))) change(ModelsAction::Browse);
#endif
        if (next_action_button(ui.label("folder.rescan"))) change(ModelsAction::Rescan);
        if (next_action_button(ui.label("folder.reset"))) change(ModelsAction::Default);
        ImGui::EndDisabled();
        if (folder.pending) ImGui::TextDisabled("%s", ui.text("folder.pending"));
        else if (!folder_feedback.empty()) ImGui::TextWrapped("%s", folder_feedback.c_str());
        else if (!folder.error.empty()) ImGui::TextWrapped("%s", folder.error.c_str());
        else if (ready && catalog_cache.is_object()) {
            const auto& models = catalog_cache.at("models");
            if (std::none_of(models.begin(), models.end(), [](const Json& entry) { return entry.value("available", false); }))
                ImGui::TextWrapped("%s", ui.text("folder.empty"));
        }
    }
    ImGui::EndChild();
}

void Provider::draw_engine_settings() {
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
            ImGui::TextWrapped("%s", ui.text(detail));
        const bool idle = !local_request && !player->playing() && owners.empty();
        ImGui::BeginDisabled(!idle || !engine.can_change_mode);
        bool requested = enabled;
        if (ImGui::Checkbox(ui.label("engine.enabled"), &requested) &&
            service->set_engine_mode(requested ? EngineMode::Enabled : EngineMode::Disabled)) {
            engine_preferences.enabled = requested;
            engine_preferences_failed = !save_engine_preferences(engine_preferences_path, engine_preferences);
        }
        ImGui::BeginDisabled(!enabled);
        if (next_action_button(ui.label(suspended ? "engine.resume" : "engine.suspend")))
            service->set_engine_mode(suspended ? EngineMode::Enabled : EngineMode::Suspended);
        ImGui::EndDisabled();
        ImGui::BeginDisabled(!engine.can_restart);
        if (next_action_button(ui.label("engine.restart"))) service->restart_engine();
        ImGui::EndDisabled();
        ImGui::EndDisabled();

        ImGui::BeginDisabled(!enabled || suspended || engine.restarting || !idle);
        ImGui::TextUnformatted(ui.text("engine.threads"));
        ImGui::SetNextItemWidth(180.f);
        const auto threads_label = std::to_string(engine_preferences.threads);
        if (ImGui::BeginCombo("##cpu-threads", threads_label.c_str())) {
            for (unsigned threads = 1; threads <= available_threads; ++threads) {
                if (ImGui::Selectable(std::to_string(threads).c_str(), threads == engine_preferences.threads)) {
                    engine_preferences.threads = threads;
                    service->set_engine_threads(threads);
                    engine_preferences_failed = !save_engine_preferences(engine_preferences_path, engine_preferences);
                }
            }
            ImGui::EndCombo();
        }
        const auto available = ui.format("engine.threads_available", {{"count", std::to_string(available_threads)}});
        same_line_if_fits(ImGui::CalcTextSize(available.c_str()).x);
        ImGui::TextWrapped("%s", available.c_str());
        ImGui::TextWrapped("%s", ui.text("engine.threads_hint"));
        ImGui::EndDisabled();
        ImGui::BeginDisabled(!enabled || suspended || engine.restarting);
        struct TimeoutField {
            const char* label;
            const char* id;
            int& draft;
            int& saved;
        };
        const TimeoutField fields[] = {
            {ui.text("engine.first_audio_timeout"), "##first-audio-timeout",
                timeout_draft.first_audio_seconds, engine_preferences.timeouts.first_audio_seconds},
            {ui.text("engine.audio_gap_timeout"), "##audio-gap-timeout",
                timeout_draft.audio_gap_seconds, engine_preferences.timeouts.audio_gap_seconds}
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
        if (ImGui::GetContentRegionAvail().x >= 430.f) {
            if (ImGui::BeginTable("synthesis-timeouts", 2, ImGuiTableFlags_NoPadOuterX | ImGuiTableFlags_SizingStretchSame)) {
                for (const auto& field : fields) {
                    ImGui::TableNextColumn();
                    ImGui::TextUnformatted(field.label);
                }
                ImGui::TableNextRow();
                for (const auto& field : fields) {
                    ImGui::TableNextColumn();
                    draw_timeout(field);
                }
                ImGui::EndTable();
            }
        } else {
            for (const auto& field : fields) {
                ImGui::TextUnformatted(field.label);
                draw_timeout(field);
            }
        }
        if (timeouts_changed) {
            service->set_synthesis_timeouts(engine_preferences.timeouts);
            engine_preferences_failed = !save_engine_preferences(engine_preferences_path, engine_preferences);
        }
        ImGui::TextWrapped("%s", ui.text("engine.timeout_hint"));
        ImGui::EndDisabled();
        if (engine_preferences_failed) ImGui::TextWrapped("%s", ui.text("error.preferences"));
    }
    ImGui::EndChild();
}

void Provider::draw_model_settings(bool ready) {
    if (ImGui::BeginChild("model-settings", {}, card_flags)) {
        const auto room = ImGui::GetContentRegionAvail().x;
        const auto status = service->model_status();
        const bool loaded = status.state == ModelState::Ready;
        const auto label = loaded ? ui.format("models.loaded_name", {{"model", ui.text(model_key(status.loaded_model))}}) :
            ui.text(model_state_key(status.state));
        status_heading(*window, ui.text("models.title"), label.c_str(), status.state == ModelState::Loading ?
            status_amber : loaded ? status_green : status_gray);
        ImGui::BeginDisabled(!ready || local_request || player->playing());
        ImGui::TextUnformatted(ui.text("voice.model"));
        ImGui::SetNextItemWidth(-1);
        if (catalog_cache.is_object()) {
            const auto& candidate = pending_model.empty() ? model : pending_model;
            const auto& models = catalog_cache.at("models");
            if (ImGui::BeginCombo("##model", ui.text(model_key(candidate)))) {
                for (const auto& entry : models) {
                    if (!entry.value("available", false)) continue;
                    const auto id = entry.value("id", "");
                    if (ImGui::Selectable(ui.label(model_key(id)), id == candidate))
                        pending_model = id == model ? std::string{} : id;
                }
                ImGui::EndCombo();
            }
            if (!pending_model.empty()) {
                const auto selected = std::find_if(models.begin(), models.end(), [&](const Json& entry) {
                    return entry.value("available", false) && entry.value("id", "") == pending_model;
                });
                ImGui::BeginDisabled(selected == models.end() || service->busy() || !owners.empty());
                ImGui::PushStyleColor(ImGuiCol_Button, primary_button);
                if (ImGui::Button(ui.label("models.use")) && selected != models.end()) {
                    model = std::exchange(pending_model, {});
                    const auto& supported = selected->at("languages");
                    if (std::find(supported.begin(), supported.end(), language) == supported.end()) {
                        language = "en";
                        voice = "default";
                    }
                }
                ImGui::PopStyleColor();
                ImGui::EndDisabled();
            }
        } else if (ImGui::BeginCombo("##model", "—")) ImGui::EndCombo();

        const auto load_labels = std::array{ui.text("models.first_use"), ui.text("models.activation")};
        const auto unload_labels = std::array{ui.text("models.after_use"), ui.text("models.deactivation"),
                                             ui.text("models.inactivity")};
        const float gap = ImGui::GetStyle().ItemSpacing.x;
        const bool two_columns = room >= 430.0f;
        const float column = (room - gap) / 2;
        const float right = ImGui::GetCursorPosX() + column + gap;
        ImGui::TextUnformatted(ui.text("models.load"));
        if (two_columns) {
            ImGui::SameLine(right);
            ImGui::TextUnformatted(ui.text("models.unload"));
        }
        int load = static_cast<int>(load_policy), unload = static_cast<int>(unload_policy);
        ImGui::SetNextItemWidth(two_columns ? column : -1);
        if (ImGui::Combo("##load-model", &load, load_labels.data(), int(load_labels.size())))
            load_policy = static_cast<LoadPolicy>(load);
        if (two_columns) ImGui::SameLine(right);
        else ImGui::TextUnformatted(ui.text("models.unload"));
        ImGui::SetNextItemWidth(-1);
        if (ImGui::Combo("##unload-model", &unload, unload_labels.data(), int(unload_labels.size())))
            unload_policy = static_cast<UnloadPolicy>(unload);
        if (unload_policy == UnloadPolicy::Inactivity) {
            ImGui::TextUnformatted(ui.text("models.idle_minutes"));
            ImGui::SetNextItemWidth(-1);
            ImGui::SliderInt("##model-idle-minutes", &idle_minutes_draft, 1, 60);
            if (ImGui::IsItemDeactivatedAfterEdit()) idle_minutes = idle_minutes_draft;
        }
        ImGui::EndDisabled();
        if (!status.error.empty()) ImGui::TextWrapped("%s", status.error.c_str());
    }
    ImGui::EndChild();
}

void Provider::draw_settings(bool ready) {
    draw_engine_settings();
    ready = ready && service->ready();
    const auto original = settings();
    draw_model_settings(ready);
    draw_models_folder(ready);
    if (ImGui::BeginChild("voice-settings", {}, card_flags)) {
        window->section_heading(ui.text("voice.title"));
        ImGui::BeginDisabled(!ready || local_request || player->playing());
        if (catalog_cache.is_object()) {
            ImGui::BeginDisabled(model != "phonon-40m-multilingual");
            if (ImGui::BeginCombo(ui.label("voice.language"), ui.text(selected_language().name))) {
                for (const auto& item : languages) {
                    if (ImGui::Selectable(ui.label(item.name), language == item.code) && language != item.code) {
                        language = item.code;
                        voice = "default";
                    }
                }
                ImGui::EndCombo();
            }
            ImGui::EndDisabled();
            const auto& voices = catalog_cache.at("voices");
            const auto selected = voice == "default" ? voices.end() :
                std::find_if(voices.begin(), voices.end(), [&](const auto& entry) {
                    return entry.value("voice_id", "") == voice;
                });
            const std::string current_voice_name = selected == voices.end() ?
                ui.text("voice.default") : selected->value("name", "");
            if (ImGui::BeginCombo(ui.label("voice.selection"), current_voice_name.c_str())) {
                window->edit_text("##voice-search", search, 0, ui.text("voice.search"));
                if (ImGui::Selectable(ui.label("voice.default"), voice == "default")) voice = "default";
                auto folded = [](std::string value) {
                    for (auto& ch : value) if (ch >= 'A' && ch <= 'Z') ch += 'a' - 'A';
                    return value;
                };
                const auto query = folded(search);
                for (const auto& entry : voices) {
                    if (entry.value("language", "") != language) continue;
                    const auto name = entry.value("name", "") + " (" + entry.value("locale", "") + ")";
                    const auto id = entry.value("voice_id", "");
                    if (folded(name).find(query) == std::string::npos && folded(id).find(query) == std::string::npos)
                        continue;
                    if (ImGui::Selectable((name + "###" + id).c_str(), id == voice)) voice = id;
                }
                ImGui::EndCombo();
            }
        } else {
            if (ImGui::BeginCombo(ui.label("voice.language"), "—")) ImGui::EndCombo();
            if (ImGui::BeginCombo(ui.label("voice.selection"), "—")) ImGui::EndCombo();
        }
        ImGui::EndDisabled();
        draw_listen(LocalAction::Voice, ready);
        ImGui::TextWrapped("%s", ui.text("voice.default_help"));
    }
    ImGui::EndChild();

    if (ImGui::BeginChild("radio-settings", {}, card_flags)) {
        window->section_heading(ui.text("radio.default"));
        ImGui::BeginDisabled(!ready || local_request);
        if (ImGui::RadioButton(ui.label("radio.sera"), !faa)) faa = false;
        ImGui::SameLine();
        if (ImGui::RadioButton(ui.label("radio.faa"), faa)) faa = true;
        ImGui::EndDisabled();
        ImGui::TextWrapped("%s", ui.text("radio.hint"));
        const auto error = service->preferences_error();
        if (!error.empty()) ImGui::TextWrapped("%s", error.c_str());
    }
    ImGui::EndChild();
    if (ImGui::BeginChild("interface-settings", {}, card_flags)) {
        window->section_heading(ui.text("interface.language"));
        const char* choices[] = {ui.text("interface.auto"), "English", "Français", "Español"};
        ImGui::SetNextItemWidth(-1);
        ImGui::Combo("##interface.language", &requested_language, choices, IM_ARRAYSIZE(choices));
        if (language_save_failed) ImGui::TextWrapped("%s", ui.text("error.preferences"));
    }
    ImGui::EndChild();
    auto updated = settings();
    if (profile_loaded && updated != original) {
        if (updated["model_unload"] != original["model_unload"] ||
            updated["model_idle_minutes"] != original["model_idle_minutes"])
            apply_unload_policy();
        if (updated["model_load"] != original["model_load"] || updated["model"] != original["model"] ||
            updated["language"] != original["language"] || updated["voice"] != original["voice"])
            schedule_preload();
        prepared.clear();
        info.clear();
        voice_info.clear();
        service->save_profile(std::move(updated));
    }
}

void Provider::draw_test(bool ready) {
    if (ImGui::BeginChild("pronunciation-card", {}, card_flags)) {
        window->section_heading(ui.text("test.title"));
        ImGui::BeginDisabled(!ready || local_request != 0);
        const char* profiles[] = {faa ? ui.text("radio.inherit_faa") : ui.text("radio.inherit_sera"),
                                  ui.text("radio.sera"), ui.text("radio.faa")};
        if (ImGui::Combo(ui.label("test.profile"), &test_profile, profiles, IM_ARRAYSIZE(profiles))) {
            prepared.clear();
            info.clear();
        }
        ImGui::TextUnformatted(ui.text("test.sample"));
        if (window->edit_text("##sample", text, 92)) {
            prepared.clear();
            info.clear();
        }
        ImGui::EndDisabled();
        ImGui::TextUnformatted(ui.text("test.prepared"));
        const bool preparing = local_request && local_action == LocalAction::Pronunciation;
        if (preparing) {
            const auto* state = cancelling_preview ? "test.cancelling" :
                service->request_queued(local_client, local_request) ? "test.waiting" : "test.preparing";
            ImGui::TextDisabled("%s", ui.text(state));
        } else if (prepared.empty()) ImGui::TextDisabled("%s", ui.text("test.hint"));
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
    const auto width = ImGui::CalcTextSize(client_label.c_str(), nullptr, true).x + 2 * style.FramePadding.x;
    if (ImGui::GetItemRectSize().x + width + style.ItemSpacing.x <= room)
        ImGui::SameLine(right - width);
    if (ImGui::Button(client_label.c_str())) ImGui::OpenPopup("client-list-popup");
    const auto corner = ImGui::GetItemRectMax();
    ImGui::SetNextWindowPos({corner.x, corner.y + 6.f}, ImGuiCond_Appearing, {1.f, 0.f});
    ImGui::SetNextWindowSizeConstraints({std::min(240.f, room), 0.f}, {std::min(360.f, room), 300.f});
    if (ImGui::BeginPopup("client-list-popup")) {
        ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + std::max(1.f, std::min(328.f, room - 24.f)));
        ImGui::TextDisabled("%s", ui.text(count ? "activity.clients_help" : "activity.clients_empty"));
        for (const auto& client : clients) {
            if (!enabled(client)) continue;
            const auto& [id, name] = client;
            ImGui::TextWrapped("%s", name.empty() ?
                ui.format("activity.client", {{"id", std::to_string(id)}}).c_str() : name.c_str());
        }
        ImGui::PopTextWrapPos();
        ImGui::EndPopup();
    }
    const char* modes[] = {ui.text("activity.all"), ui.text("activity.stream"), ui.text("activity.complete")};
    ImGui::SetNextItemWidth(std::min(220.f, room));
    ImGui::Combo(ui.label("activity.mode"), &activity_filter, modes, IM_ARRAYSIZE(modes));
    bool visible = false;
    for (const auto& entry : activity) {
        const auto& row = entry.second;
        const bool stream = row.delivery == XSPEAK_STREAM;
        if ((activity_filter == 1 && !stream) || (activity_filter == 2 && stream)) continue;
        visible = true;
        const auto id = std::to_string(entry.first);
        ImGui::PushID(id.c_str());
        const char* status = row.status == XSPEAK_OK ? ui.text("activity.completed") :
                             row.chunks && row.status != XSPEAK_CANCELLED ? ui.text("activity.interrupted") : ui.text(status_key(row.status));
        if (ImGui::BeginChild("request", {}, card_flags)) {
            const bool open = ImGui::TreeNodeEx("detail", ImGuiTreeNodeFlags_SpanAvailWidth,
                "%s  ·  %s", row.name.c_str(), status);
            ImGui::TextDisabled("%s  ·  %s", stream ? ui.text("activity.stream") : ui.text("activity.complete"), row.time.c_str());
            if (open) {
                const auto timing = [](const char* label, double value) {
                    ImGui::TextDisabled("%s", label);
                    if (value >= 0.) ImGui::Text("%.0f ms", value);
                    else ImGui::TextUnformatted("—");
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
                    ImGui::TextWrapped("%s", summary.c_str());
                }
                if (row.status != XSPEAK_OK)
                    ImGui::TextWrapped("%s", row.detail.empty() ? ui.text(status_key(row.status)) : row.detail.c_str());
                ImGui::TreePop();
            }
        }
        ImGui::EndChild();
        ImGui::PopID();
    }
    if (!visible) ImGui::TextDisabled("%s", ui.text("activity.empty"));
    else ImGui::TextWrapped("%s", ui.text("activity.hint"));
}

void Provider::draw_diagnostic() {
    const auto engine = service->engine_status();
    const auto model_status = service->model_status();
    std::string engine_label = ui.text(engine_state_key(engine));
    if (const auto* detail = engine_failure_key(engine.failure)) engine_label += std::string(" · ") + ui.text(detail);
    const auto* loaded_model = model_status.state == ModelState::Ready ?
        ui.text(model_key(model_status.loaded_model)) : "—";
    const bool storage_failed = engine_preferences_failed || language_save_failed || !service->preferences_error().empty();
    std::string engine_version;
    if (!engine.phonon_version.empty()) engine_version = "Phonon " + engine.phonon_version;
    if (!engine.version.empty()) {
        if (!engine_version.empty()) engine_version += " · ";
        engine_version += "xspeak-engine " + engine.version;
    }
    const std::pair<const char*, std::string> fields[] = {
        {"X-Speech Speak", XSPEAK_VERSION},
        {"X-Plane / SDK", std::to_string(xplane_version) + " / " + std::to_string(sdk_version)},
        {"ABI", std::to_string(XSPEAK_ABI_VERSION)},
        {ui.text("diagnostic.engine"), engine_label},
        {ui.text("diagnostic.engine_version"), engine_version.empty() ? "—" : engine_version},
        {ui.text("engine.threads"), engine.threads ? std::to_string(engine.threads) : "—"},
        {ui.text("voice.model"), loaded_model},
        {ui.text("diagnostic.model_state"), ui.text(model_state_key(model_status.state))},
        {ui.text("diagnostic.audio"), ui.format("diagnostic.audio_format", {{"rate", std::to_string(XSPEAK_SAMPLE_RATE)}})},
        {ui.text("diagnostic.settings_storage"), storage_failed ? ui.text("error.preferences") : "OK"}
    };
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
    }

    ImGui::BeginDisabled(clipboard_copy.valid());
    if (ImGui::Button(ui.label("diagnostic.copy"))) {
        std::string report;
        for (const auto& [label, value] : fields) report += std::string(label) + ": " + value + "\n";
        if (!incidents.empty()) {
            report += std::string("\n") + ui.text("diagnostic.incidents") + "\n";
            for (const auto& incident : incidents) {
                const auto [heading, description] = incident_lines(incident);
                report += heading + " · " + description + "\n";
            }
        }
        clipboard_result.reset();
        try {
            clipboard_copy = std::async(std::launch::async, [report = std::move(report)] {
                return copy_clipboard_text(report);
            });
        } catch (const std::exception&) { clipboard_result = false; }
    }
    ImGui::EndDisabled();
    if (clipboard_result)
        ImGui::TextWrapped("%s", ui.text(*clipboard_result ? "diagnostic.copied" : "diagnostic.copy_failed"));
    if (ImGui::BeginChild("diagnostic-state", {}, card_flags)) {
        window->section_heading(ui.text("diagnostic.state"));
        const auto label_width = std::min(174.f, ImGui::GetContentRegionAvail().x * 0.44f);
        if (ImGui::BeginTable("diagnostic-fields", 2, ImGuiTableFlags_NoPadOuterX)) {
            ImGui::TableSetupColumn("##label", ImGuiTableColumnFlags_WidthFixed, label_width);
            ImGui::TableSetupColumn("##value", ImGuiTableColumnFlags_WidthStretch);
            for (const auto& [label, value] : fields) {
                ImGui::TableNextColumn();
                ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
                ImGui::TextWrapped("%s", label);
                ImGui::PopStyleColor();
                ImGui::TableNextColumn();
                ImGui::TextWrapped("%s", value.c_str());
            }
            ImGui::EndTable();
        }
    }
    ImGui::EndChild();

    if (ImGui::BeginChild("diagnostic-incidents", {}, card_flags)) {
        window->section_heading(ui.text("diagnostic.incidents"));
        if (incidents.empty()) ImGui::TextDisabled("%s", ui.text("diagnostic.no_incidents"));
        for (const auto& incident : incidents) {
            const auto [heading, description] = incident_lines(incident);
            ImGui::TextDisabled("%s", heading.c_str());
            ImGui::TextWrapped("%s", description);
        }
    }
    ImGui::EndChild();
}

void Provider::draw() {
    load_profile();
    const bool ready = profile_loaded && service->ready();
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, {12, 12});
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, {10, 6});
    ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 6.f);
    ImGui::PushStyleVar(ImGuiStyleVar_PopupRounding, 6.f);
    ImGui::PushStyleColor(ImGuiCol_ChildBg, {0.164f, 0.176f, 0.199f, 1.f});
    ImGui::PushStyleColor(ImGuiCol_PopupBg, {0.16f, 0.176f, 0.199f, 1.f});
    ImGui::PushStyleColor(ImGuiCol_Border, {0.25f, 0.27f, 0.30f, 1.f});
    ImGui::PushStyleColor(ImGuiCol_FrameBg, {0.207f, 0.226f, 0.267f, 1.f});
    ImGui::PushStyleColor(ImGuiCol_Button, {0.205f, 0.256f, 0.330f, 1.f});
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, {0.23f, 0.45f, 0.68f, 1.f});
    ImGui::PushStyleColor(ImGuiCol_Tab, {0.165f, 0.187f, 0.225f, 1.f});
    ImGui::PushStyleColor(ImGuiCol_TabSelected, {0.21f, 0.32f, 0.48f, 1.f});
    if (ImGui::BeginTabBar("settings-tabs", ImGuiTabBarFlags_DrawSelectedOverline)) {
        if (ImGui::BeginTabItem(ui.label("menu.settings"))) {
            if (ImGui::BeginChild("settings-scroll", {}, ImGuiChildFlags_None, ImGuiWindowFlags_NoBackground))
                draw_settings(ready);
            ImGui::EndChild();
            ImGui::EndTabItem();
        }
        if (ImGui::BeginTabItem(ui.label("tab.test"))) {
            if (ImGui::BeginChild("test-scroll", {}, ImGuiChildFlags_None, ImGuiWindowFlags_NoBackground))
                draw_test(ready);
            ImGui::EndChild();
            ImGui::EndTabItem();
        }
        if (ImGui::BeginTabItem(ui.label("tab.activity"))) {
            if (ImGui::BeginChild("activity-scroll", {}, ImGuiChildFlags_None, ImGuiWindowFlags_NoBackground))
                draw_activity();
            ImGui::EndChild();
            ImGui::EndTabItem();
        }
        if (ImGui::BeginTabItem(ui.label("tab.diagnostic"))) {
            if (ImGui::BeginChild("diagnostic-scroll", {}, ImGuiChildFlags_None, ImGuiWindowFlags_NoBackground))
                draw_diagnostic();
            ImGui::EndChild();
            ImGui::EndTabItem();
        }
        ImGui::EndTabBar();
    }
    ImGui::PopStyleColor(8);
    ImGui::PopStyleVar(4);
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
