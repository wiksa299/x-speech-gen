// Minimal SDK host for the provider and the diagnostic module.
#include <XPLMDefs.h>
#if defined(_WIN32) || defined(__APPLE__)
// Export the mock SDK without enabling X-Plane's private FMOD headers.
#undef XPLM_API
#ifdef _WIN32
#define XPLM_API __declspec(dllexport)
#else
#define XPLM_API __attribute__((visibility("default")))
#endif
#endif
#include "plugin.hpp"
#ifdef __linux__
#include "locale.hpp"
#include <imgui_internal.h>
#include <nlohmann/json.hpp>
#include "window.hpp"
#include <signal.h>
#include <unistd.h>
#endif
#include <XPLMDisplay.h>
#include <XPLMMenus.h>
#include <XPLMPanelGraphics.h>
#include <XPLMProcessing.h>
#include <XPLMUtilities.h>
#include <imgui.h>

#include <array>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <thread>

#ifndef _WIN32
#include <dlfcn.h>
#endif

namespace {
namespace fs = std::filesystem;
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;
const auto started = Clock::now();
int current = 1;
XPLMLanguageCode sim_language = xplm_Language_English;
unsigned locale_warnings = 0;
fs::path root;
unsigned draw_calls = 0;
int provider_minimum_width = 0;
int mouse_x = 0, mouse_y = 0;
XPLMWindowID keyboard_focus = nullptr;
std::set<std::uint32_t> provider_colors;
struct Plugin {
    void* module = nullptr;
    std::string name;
    std::string signature;
    std::string menu_entry;
    fs::path path;
    XPLMFlightLoop_f flight = nullptr;
    XPLMMenuHandler_f menu = nullptr;
    void* flight_ref = nullptr;
    void* menu_ref = nullptr;
    XPLMCreateWindow_t window{};
    bool enabled = false;
    int (*enable)() = nullptr;
    void (*disable)() = nullptr;
    void (*stop)() = nullptr;
    void (*receive)(int, int, void*) = nullptr;
};
std::array<Plugin, 5> plugins;
struct Result {
    int owner = 0;
    std::uint64_t samples = 0;
    unsigned chunks = 0, status = XSPEAK_UNAVAILABLE;
    bool done = false;
    double energy = 0.;
    std::string detail;
};
std::map<std::uint64_t, Result> results;
std::uint64_t cancel_at_first_audio = 0;
std::optional<unsigned> callbacks_this_frame;

void require(bool condition, const char* message) {
    if (!condition) { std::cerr << message << '\n'; std::exit(1); }
}
template <typename T> T symbol(void* module, const char* name) {
#ifdef _WIN32
    auto result = reinterpret_cast<T>(GetProcAddress(static_cast<HMODULE>(module), name));
#else
    auto result = reinterpret_cast<T>(dlsym(module, name));
#endif
    require(result != nullptr, name);
    return result;
}
void load(int id, const char* binary, fs::path apparent) {
    current = id;
    auto& plugin = plugins[id];
    plugin.path = std::move(apparent);
#ifdef _WIN32
    auto location = fs::absolute(fs::u8path(binary));
    plugin.module = LoadLibraryW(location.make_preferred().c_str());
    if (!plugin.module) {
        const auto error = "Could not load " + std::string(binary) + " (Windows error " + std::to_string(GetLastError()) + ")";
        require(false, error.c_str());
    }
#else
    plugin.module = dlopen(binary, RTLD_NOW | RTLD_LOCAL);
    if (!plugin.module) require(false, dlerror());
#endif
    char name[256]{}, signature[256]{}, description[256]{};
    require(symbol<int(*)(char*, char*, char*)>(plugin.module, "XPluginStart")(name, signature, description) == 1, "start");
    plugin.name = name;
    plugin.signature = signature;
    plugin.enable = symbol<int(*)()>(plugin.module, "XPluginEnable");
    plugin.disable = symbol<void(*)()>(plugin.module, "XPluginDisable");
    plugin.stop = symbol<void(*)()>(plugin.module, "XPluginStop");
    plugin.receive = symbol<void(*)(int, int, void*)>(plugin.module, "XPluginReceiveMessage");
    require(plugin.enable() == 1, "enable");
    plugin.enabled = true;
}
void pump() {
    current = 1;
    auto& provider = plugins[1];
    callbacks_this_frame = 0;
    provider.flight(-1.f, -1.f, 0, provider.flight_ref);
    require(*callbacks_this_frame <= 8, "X-Plane frame exceeded the audio delivery event budget");
    callbacks_this_frame.reset();
}
template<class Predicate> void wait_for(Predicate ready, const char* error) {
    const auto deadline = Clock::now() + 30s;
    while (Clock::now() < deadline) {
        pump();
        if (ready()) return;
        std::this_thread::sleep_for(5ms);
    }
    require(false, error);
}
XSpeakRequest request(int sender, XSpeakRequest input) {
    current = sender;
    XPLMSendMessageToPlugin(1, XSPEAK_MESSAGE_REQUEST, &input);
    return input;
}
void show(int id) {
    current = id;
    auto& plugin = plugins[id];
    plugin.menu(plugin.menu_ref, nullptr);
    plugin.window.drawWindowFunc(reinterpret_cast<XPLMWindowID>(&plugin.window), plugin.window.refcon);
}
#ifdef __linux__
pid_t find_worker_pid() {
    for (const auto& task : fs::directory_iterator("/proc/self/task")) {
        std::ifstream children(task.path() / "children");
        pid_t candidate;
        while (children >> candidate) {
            std::error_code error;
            const auto executable = fs::read_symlink(fs::path("/proc") / std::to_string(candidate) / "exe", error);
            if (!error && executable.filename() == "xspeak-engine") return candidate;
        }
    }
    return -1;
}
#endif
}

extern "C" {
XPLMPluginID XPLMGetMyID() { return current; }
int XPLMIsPluginEnabled(XPLMPluginID id) { return id > 0 && id < int(plugins.size()) && plugins[id].enabled; }
XPLMPluginID XPLMFindPluginBySignature(const char* signature) {
    for (unsigned i = 1; i < plugins.size(); ++i) if (plugins[i].signature == signature) return int(i);
    return XPLM_NO_PLUGIN_ID;
}
void XPLMGetPluginInfo(XPLMPluginID id, char*, char* path, char*, char*) {
    if (path) std::strcpy(path, plugins[id].path.u8string().c_str());
}
void XPLMGetPrefsPath(char* path) { std::strcpy(path, (root / "X-Plane.prf").u8string().c_str()); }
void XPLMGetSystemPath(char* path) { std::strcpy(path, root.u8string().c_str()); }
void XPLMEnableFeature(const char*, int) {}
void XPLMDebugString(const char* message) {
    if (std::strstr(message, "/locales/") || std::strstr(message, "\\locales\\")) ++locale_warnings;
    std::cerr << message;
}
void XPLMSendMessageToPlugin(XPLMPluginID id, int message, void* parameter) {
    if (!XPLMIsPluginEnabled(id)) return;
    const int sender = current;
    current = id;
    if (plugins[id].receive) plugins[id].receive(sender, message, parameter);
    else {
        require(sender == 1 && message == XSPEAK_MESSAGE_EVENT, "Unexpected event");
        if (callbacks_this_frame) ++*callbacks_this_frame;
        const auto& event = *static_cast<const XSpeakEvent*>(parameter);
        auto& result = results.at(event.request_id);
        require(result.owner == id && !result.done, "Unowned or duplicate event");
        if (event.kind == XSPEAK_AUDIO) {
            require(event.offset == result.samples && event.sample_count > 0 && event.samples, "Invalid audio");
            if (event.request_id == cancel_at_first_audio) {
                require(result.chunks == 0, "Audio delivered after CANCEL was accepted");
                auto cancel = make_request(XSPEAK_CANCEL);
                cancel.request_id = event.request_id;
                require(request(id, cancel).status == XSPEAK_OK, "Reentrant cancel rejected");
            }
            ++result.chunks;
            result.samples += event.sample_count;
            for (std::uint32_t i = 0; i < event.sample_count; ++i)
                result.energy += static_cast<double>(event.samples[i]) * event.samples[i];
        } else {
            require(event.kind == XSPEAK_DONE, "Unknown event kind");
            result.done = true;
            result.status = event.status;
            if (event.detail) result.detail = event.detail;
        }
    }
    current = sender;
}
XPLMLanguageCode XPLMGetLanguage() { return sim_language; }
void XPLMGetVersions(int* xplane, int* sdk, XPLMHostApplicationID* host) {
    *xplane = 12440;
    *sdk = 440;
    *host = xplm_Host_XPlane;
}
float XPLMGetElapsedTime() { return std::chrono::duration<float>(Clock::now() - started).count(); }
XPLMMenuID XPLMFindPluginsMenu() { return reinterpret_cast<XPLMMenuID>(&plugins); }
int XPLMAppendMenuItem(XPLMMenuID menu, const char* label, void*, int) {
    if (menu == reinterpret_cast<XPLMMenuID>(&plugins[current])) plugins[current].menu_entry = label;
    return 0;
}
void XPLMRemoveMenuItem(XPLMMenuID, int) {}
void XPLMSetMenuItemName(XPLMMenuID menu, int, const char* label, int) {
    if (menu == reinterpret_cast<XPLMMenuID>(&plugins[current])) plugins[current].menu_entry = label;
}
XPLMMenuID XPLMCreateMenu(const char*, XPLMMenuID, int, XPLMMenuHandler_f handler, void* ref) {
    plugins[current].menu = handler;
    plugins[current].menu_ref = ref;
    return reinterpret_cast<XPLMMenuID>(&plugins[current]);
}
void XPLMDestroyMenu(XPLMMenuID) {}
void XPLMRegisterFlightLoopCallback(XPLMFlightLoop_f callback, float, void* ref) {
    plugins[current].flight = callback;
    plugins[current].flight_ref = ref;
}
void XPLMUnregisterFlightLoopCallback(XPLMFlightLoop_f, void*) { plugins[current].flight = nullptr; }
void XPLMGetScreenBoundsGlobal(int* left, int* top, int* right, int* bottom) {
    *left = 0; *top = 900; *right = 1200; *bottom = 0;
}
void XPLMGetMouseLocationGlobal(int* x, int* y) { *x = mouse_x; *y = mouse_y; }
XPLMWindowID XPLMCreateWindowEx(XPLMCreateWindow_t* params) {
    plugins[current].window = *params;
    return reinterpret_cast<XPLMWindowID>(&plugins[current].window);
}
void XPLMSetWindowResizingLimits(XPLMWindowID window, int min_width, int, int, int) {
    if (window == reinterpret_cast<XPLMWindowID>(&plugins[1].window)) provider_minimum_width = min_width;
}
void XPLMDestroyWindow(XPLMWindowID) {}
int XPLMGetWindowIsVisible(XPLMWindowID window) { return reinterpret_cast<XPLMCreateWindow_t*>(window)->visible; }
void XPLMSetWindowIsVisible(XPLMWindowID window, int visible) { reinterpret_cast<XPLMCreateWindow_t*>(window)->visible = visible; }
void XPLMBringWindowToFront(XPLMWindowID) {}
void XPLMSetWindowTitle(XPLMWindowID, const char*) {}
void XPLMTakeKeyboardFocus(XPLMWindowID id) { keyboard_focus = id; }
void XPLMGetWindowGeometry(XPLMWindowID window, int* left, int* top, int* right, int* bottom) {
    const auto& w = *reinterpret_cast<XPLMCreateWindow_t*>(window);
    *left = w.left; *top = w.top; *right = w.right; *bottom = w.bottom;
}
void* XPLMCreateTexture(const unsigned char*, int width, int height) {
    require(width > 0 && height > 0, "Missing font texture");
    return &plugins;
}
void XPLMDestroyTexture(void*) {}
void XPLMTransformPush() {}
void XPLMTransformPop() {}
void XPLMTransformTranslate(float, float) {}
void XPLMTransformScale(float, float) {}
void XPLMDrawCalls(const XPLMMesh_t* mesh, int count, const XPLMDrawCall_t*) {
    draw_calls += unsigned(count);
    if (current != 1) return;
    for (int i = 0; i < mesh->vertex_count; ++i) {
        std::uint32_t color;
        std::memcpy(&color, mesh->vertices + 5 * i + 4, sizeof(color));
        provider_colors.insert(color);
    }
}
}

#ifdef __linux__
void check_model_folder_recovery(const fs::path& assets) {
    current = 1;
    plugins[1].disable();
    const auto fallback = root / "bundled";
    fs::create_directories(fallback / "models");
    fs::create_directory_symlink(assets / "models/phonon-31m-en", fallback / "models/phonon-31m-en");
    setenv("XSPEAK_MODEL_ROOT", fallback.c_str(), 1);
    const auto custom = root / "external";
    const std::string voice = "FXxJ9mANRq6BCTX5";
    const auto profile = root / "X-Speech-Speak.json";
    using Json = nlohmann::json;
    const Json saved{{"model", "phonon-40m-multilingual"}, {"language", "fr"}, {"voice", voice},
                     {"model_root", custom.u8string()}};
    std::ofstream(profile) << saved;

    auto defaults_match = [](const std::string& model, const std::string& language, const std::string& voice) {
        auto query = request(3, make_request(XSPEAK_GET_CAPABILITIES));
        if (query.status != XSPEAK_OUTPUT_LIMIT) return false;
        std::string bytes(query.result_bytes, '\0');
        query.result = bytes.data();
        query.result_capacity = query.result_bytes;
        if (request(3, query).status != XSPEAK_OK) return false;
        const auto catalog = Json::parse(bytes.c_str());
        return catalog.at("default_model") == model && catalog.at("default_language") == language &&
            catalog.at("default_voice") == voice;
    };
    require(plugins[1].enable() == 1, "Could not enable fallback fixture");
    wait_for([&] { return defaults_match("phonon-31m-en", "en", "default"); }, "Bundled fallback was not used");
    current = 1;
    plugins[1].disable(); // Flush any pending preference writes before inspecting the file.
    std::ifstream file(profile);
    require(Json::parse(file) == saved, "Fallback overwrote saved speech settings");
    require(plugins[1].enable() == 1, "Could not restart fallback fixture");
    wait_for([&] { return defaults_match("phonon-31m-en", "en", "default"); }, "Fallback did not survive restart");

    // Public-model CI has only 31M. The complete model suite also exercises reconnection in a live provider.
    if (fs::exists(assets / "models/phonon-40m-multilingual/model.q8.gguf") &&
        fs::exists(assets / "voices" / (voice + ".safetensors"))) {
        fs::create_directory_symlink(assets, custom);
        const auto pid = find_worker_pid();
        require(pid > 0 && kill(pid, SIGKILL) == 0, "Could not restart the helper after reconnecting the folder");
        wait_for([&] { return defaults_match("phonon-40m-multilingual", "fr", voice); },
            "Reload did not restore the saved French model and voice");
    }
}
#endif

void check_locales(const fs::path& catalogs) {
    auto reload = [&](XPLMLanguageCode language, const char* settings, const char* diagnostic) {
        sim_language = language;
        for (int id : {2, 1}) {
            current = id;
            plugins[id].disable();
            plugins[id].enabled = false;
        }
        for (int id : {1, 2}) {
            current = id;
            require(plugins[id].enable() == 1, "Cannot reactivate localized plugin");
            plugins[id].enabled = true;
            show(id);
        }
        require(plugins[1].menu_entry == settings, "Incorrect provider menu translation");
        require(plugins[2].menu_entry == diagnostic, "Incorrect diagnostic menu translation");
    };
    reload(xplm_Language_French, "Paramètres", "Client de test");
    wait_for([] { return request(3, make_request(XSPEAK_GET_STATUS)).ready != 0; }, "French engine unavailable");
    const std::string invalid = "{unknown:1}";
    auto speak = make_request(XSPEAK_SPEAK);
    speak.text = view(invalid);
    speak = request(3, speak);
    require(speak.status == XSPEAK_OK, "Localized error test rejected");
    results[speak.request_id].owner = 3;
    wait_for([&] { return results[speak.request_id].done; }, "Missing localized error");
    require(results[speak.request_id].detail == "Balise aéronautique inconnue : unknown", "Wrong engine error language");
    results.erase(speak.request_id);
    reload(xplm_Language_Spanish, "Ajustes", "Cliente de prueba");
    const auto preference = root / "X-Speech-Speak-ui.json";
    std::ofstream(preference) << R"({"interface_language":"fr"})";
    reload(xplm_Language_Spanish, "Paramètres", "Client de test");
    std::ofstream(preference) << R"({"interface_language":"en"})";
    reload(xplm_Language_Spanish, "Settings", "Test client");
    std::ofstream(preference) << R"({"interface_language":123})";
    reload(xplm_Language_Spanish, "Ajustes", "Cliente de prueba");
    fs::remove(preference);
    reload(xplm_Language_Unknown, "Settings", "Test client");
    std::ofstream(root / "locales/fr.json") << R"({"menu.settings":"Paramètres personnalisés"})";
    reload(xplm_Language_French, "Paramètres personnalisés", "Test client");
    std::ofstream(root / "locales/fr.json") << "{";
    const auto before = locale_warnings;
    reload(xplm_Language_French, "Settings", "Test client");
    show(1);
    show(2);
    require(locale_warnings == before + 2, "Expected one invalid-file warning per module");
    fs::remove(root / "locales/en.json");
    reload(xplm_Language_English, "Settings", "Test client");
    fs::copy(catalogs, root / "locales", fs::copy_options::recursive | fs::copy_options::overwrite_existing);
}

#ifdef __linux__
void check_scroll_page() {
    current = 0;
    bool long_page = false;
    float page_width = 0.f, content_width = 0.f, scrollbar_width = 0.f;
    float scroll = 0.f, scroll_max = 0.f;
    bool inset_track = false, stays_in_window = false, separator_visible = false;
    bool rounded_track = false, thumb_over_track = false, inset_thumb = false;
    xspeak::Window editor([&] {
        require(xspeak::begin_settings_tabs("test-tabs"), "Missing tabs in scroll test");
        auto* parent_draw = ImGui::GetWindowDrawList();
        const auto bar = ImGui::GetCurrentTabBar()->BarRect;
        const auto bottom = ImGui::GetWindowPos().y + ImGui::GetWindowHeight();
        stays_in_window = !ImGui::GetCurrentWindow()->ScrollbarY && ImGui::GetScrollMaxY() == 0.f;
        if (!xspeak::begin_settings_tab("Test")) {
            xspeak::end_settings_tabs();
            return;
        }
        const auto first_index = parent_draw->IdxBuffer.Size;
        if (xspeak::begin_scroll_page("test-scroll")) {
            page_width = ImGui::GetWindowWidth();
            content_width = ImGui::GetContentRegionAvail().x;
            scrollbar_width = ImGui::GetStyle().ScrollbarSize;
            rounded_track = thumb_over_track = inset_track = inset_thumb = false;
            auto* page = ImGui::GetCurrentWindow();
            scroll = ImGui::GetScrollY();
            scroll_max = ImGui::GetScrollMaxY();
            if (page->ScrollbarY) {
                const auto track = ImGui::GetWindowScrollbarRect(page, ImGuiAxis_Y);
                inset_track = track.Min.y - bar.Max.y == 8.f && bottom - track.Max.y == 8.f;
                constexpr auto background = IM_COL32(33, 33, 36, 255);
                constexpr auto grab = IM_COL32(88, 88, 92, 255);
                ImRect thumb{track.Max, track.Min};
                bool left_edge = false, square_corner = false;
                for (int i = first_index; i < parent_draw->IdxBuffer.Size; ++i) {
                    const auto& vertex = parent_draw->VtxBuffer[parent_draw->IdxBuffer[i]];
                    if (vertex.col == background && vertex.pos.x <= track.Min.x + 1.5f) {
                        left_edge = true;
                        square_corner |= vertex.pos.y <= track.Min.y + 1.5f || vertex.pos.y >= track.Max.y - 1.5f;
                    }
                    if (vertex.col == grab) {
                        thumb.Add(vertex.pos);
                        thumb_over_track |= left_edge;
                    }
                }
                rounded_track = left_edge && !square_corner;
                const auto near_three = [](float margin) { return std::abs(margin - 3.f) <= .75f; };
                const auto end_gap = scroll == 0.f ? thumb.Min.y - track.Min.y : track.Max.y - thumb.Max.y;
                inset_thumb = !thumb.IsInverted() && near_three(end_gap) &&
                    near_three(thumb.Min.x - track.Min.x) && near_three(track.Max.x - thumb.Max.x);
            }
            ImGui::Dummy({content_width, long_page ? 1000.f : 20.f});
        }
        ImGui::EndChild();
        ImGui::EndTabItem();
        const auto separator_start = parent_draw->VtxBuffer.Size;
        const auto border = ImGui::GetColorU32(ImGuiCol_Border);
        xspeak::end_settings_tabs();
        separator_visible = parent_draw->VtxBuffer.Size == separator_start + 4 &&
            parent_draw->VtxBuffer[separator_start].col == border &&
            parent_draw->VtxBuffer[separator_start].pos.x == bar.Min.x &&
            parent_draw->VtxBuffer[separator_start].pos.y == bar.Max.y - 1.f &&
            parent_draw->VtxBuffer[separator_start + 2].pos.x == bar.Max.x &&
            parent_draw->VtxBuffer[separator_start + 2].pos.y == bar.Max.y;
    }, 720, 610, {}, false, 480, xspeak::WindowScroll::Tabs);
    editor.show("Scroll test");
    auto& window = plugins[0].window;
    const auto draw = [&] {
        for (int frame = 0; frame < 3; ++frame)
            window.drawWindowFunc(reinterpret_cast<XPLMWindowID>(&window), window.refcon);
    };
    for (const int width : {720, 480}) {
        window.right = window.left + width;
        long_page = false;
        draw();
        require(page_width > 0.f && content_width == page_width, "Short page reserved space for a scrollbar");
        require(!inset_track && stays_in_window && separator_visible, "Short tab layout changed");
        long_page = true;
        draw();
        require(content_width == page_width - scrollbar_width - 8.f, "Missing 8-unit gutter beside the scrollbar");
        require(inset_track && stays_in_window, "The scroll track must stop 8 units from both window edges");
        require(rounded_track, "Scrollbar track has a square left corner");
        require(thumb_over_track, "Scrollbar thumb color or draw order differs from the mockup");
        require(inset_thumb, "Scrollbar thumb is not inset at the start of the track");
        require(separator_visible, "A tab overlaps the neutral separator");
        mouse_x = window.left + 100;
        mouse_y = window.top - 100;
        draw();
        const auto wheel = [&](int clicks) {
            window.handleMouseWheelFunc(reinterpret_cast<XPLMWindowID>(&window), mouse_x, mouse_y, 0,
                                        clicks, window.refcon);
            draw();
        };
        wheel(-100);
        require(scroll == scroll_max && scroll_max > 0.f, "Could not scroll to the bottom of the tab");
        require(inset_thumb, "Scrollbar thumb is not inset at the end of the track");
        wheel(100);
        require(scroll == 0.f, "Could not scroll back to the top of the tab");
        mouse_x = mouse_y = 0;
        long_page = false;
        draw();
        require(content_width == page_width, "Page retained a gutter after its scrollbar disappeared");
    }
}

void check_help_marker_focus() {
    current = 0;
    ImVec2 min{}, max{};
    std::unique_ptr<xspeak::Window> editor;
    editor = std::make_unique<xspeak::Window>([&] {
        editor->help_heading("Default Voice", "Client plugins can override the default voice per request.");
        min = ImGui::GetItemRectMin();
        max = ImGui::GetItemRectMax();
    });
    editor->show("Help marker");
    auto& window = plugins[0].window;
    auto id = reinterpret_cast<XPLMWindowID>(&window);
    const auto draw = [&] { window.drawWindowFunc(id, window.refcon); };
    draw();
    draw();
    require(max.x - min.x == 16.f, "Help marker has the wrong width");
    require(!keyboard_focus, "Help marker acquired focus without user input");
    mouse_x = window.left + int((min.x + max.x) / 2.f);
    mouse_y = window.top - int((min.y + max.y) / 2.f);
    window.handleMouseClickFunc(id, mouse_x, mouse_y, xplm_MouseDown, window.refcon);
    draw();
    require(keyboard_focus == id, "Help marker did not acquire keyboard focus");
    window.handleMouseClickFunc(id, mouse_x, mouse_y, xplm_MouseUp, window.refcon);
    draw();
    window.handleKeyFunc(id, 0, xplm_DownFlag, XPLM_VK_ESCAPE, window.refcon, 0);
    draw();
    require(!keyboard_focus, "Escape did not release keyboard focus");
    mouse_x = mouse_y = 0;
}

void check_clipboard() {
    const auto paste = root / "bin/wl-paste";
    std::ofstream(paste) << "#!/bin/sh\n"
        "touch \"$XSPEAK_TEST_CLIPBOARD_STARTED\"\n"
        "while [ ! -f \"$XSPEAK_TEST_CLIPBOARD_RELEASE\" ]; do sleep 0.01; done\n"
        "printf '%s' 'Confirmation différée'\n";
    fs::permissions(paste, fs::perms::owner_exec, fs::perm_options::add);
    const auto started = root / "clipboard-started";
    const auto release = root / "clipboard-release";
    const auto* path = std::getenv("PATH");
    const auto test_path = (root / "bin").string() + ':' + (path ? path : "/usr/bin:/bin");
    setenv("PATH", test_path.c_str(), 1);
    setenv("WAYLAND_DISPLAY", "test", 1);
    unsetenv("DISPLAY");
    setenv("XSPEAK_TEST_CLIPBOARD_STARTED", started.c_str(), 1);
    setenv("XSPEAK_TEST_CLIPBOARD_RELEASE", release.c_str(), 1);

    current = 0;
    xspeak::Locale locale;
    std::string sample = "Sample";
    bool focus = true;
    std::unique_ptr<xspeak::Window> editor;
    editor = std::make_unique<xspeak::Window>([&] {
        if (std::exchange(focus, false)) ImGui::SetKeyboardFocusHere();
        editor->edit_text("##sample", sample);
    });
    editor->load_locale(locale, root, 1);
    editor->show("Clipboard");
    auto& window = plugins[0].window;
    auto id = reinterpret_cast<XPLMWindowID>(&window);
    const auto draw = [&] { window.drawWindowFunc(id, window.refcon); };
    const auto shortcut = [&](char key) {
        window.handleKeyFunc(id, key, xplm_ControlFlag | xplm_DownFlag, key, window.refcon, 0);
        draw();
        window.handleKeyFunc(id, 0, xplm_UpFlag, key, window.refcon, 0);
        draw();
    };
    const auto until = [&](auto predicate, const char* message) {
        const auto deadline = Clock::now() + 1s;
        while (!predicate() && Clock::now() < deadline) {
            draw();
            std::this_thread::sleep_for(2ms);
        }
        require(predicate(), message);
    };
    draw();
    draw();
    shortcut('A');
    shortcut('V');
    until([&] { return fs::exists(started); }, "Paste helper did not start");
    require(sample == "Sample", "Field changed before the clipboard helper responded");
    std::ofstream(release) << '\n';
    until([&] { return sample == "Confirmation différée"; }, "Deferred paste did not replace the selection");
    shortcut('Z');
    require(sample == "Sample", "Deferred paste could not be undone");
    fs::remove(started);
    fs::remove(release);
    shortcut('V');
    until([&] { return fs::exists(started); }, "Slow clipboard fixture did not start");
    const auto shutdown = Clock::now();
    editor.reset();
    require(Clock::now() - shutdown < 500ms, "Window destruction waited for the clipboard timeout");

}
#endif

#if defined(_WIN32) || defined(__APPLE__)
PLUGIN_API int xspeak_native_host(int argc, char** argv) {
#else
int main(int argc, char** argv) {
#endif
    require(argc == 5 || argc == 6, "Expected provider, diagnostic, engine and asset root");
    root = fs::temp_directory_path() / ("xspeak-native-" + std::to_string(Clock::now().time_since_epoch().count()));
    require(fs::create_directory(root), "Cannot create test directory");
    if (argc == 6) fs::copy(fs::u8path(argv[5]), root / "locales", fs::copy_options::recursive);
#ifdef __linux__
    check_scroll_page();
    check_help_marker_focus();
#endif
    fs::create_directories(root / "bin");
    const auto engine = fs::absolute(fs::u8path(argv[3]));
#ifdef __linux__
    fs::create_symlink(engine, root / "bin/xspeak-engine");
    setenv("XSPEAK_MODEL_ROOT", argv[4], 1);
#elif defined(_WIN32)
    fs::copy_file(engine, root / "bin/xspeak-engine.exe");
#else
    fs::copy_file(engine, root / "bin/xspeak-engine");
#endif
#ifndef __linux__
    fs::create_directory(root / "models");
    fs::copy(fs::u8path(argv[4]) / "models/phonon-31m-en", root / "models/phonon-31m-en", fs::copy_options::recursive);
#endif
    std::ofstream(root / "X-Speech-Speak.json") << R"({
        "model": "phonon-31m-en", "language": "fr", "voice": null,
        "radio_profile": "faa", "model_load": "first_use",
        "model_unload": "inactivity", "model_idle_minutes": 12,
        "weight_format": "q8", "allow_secondary_model": true,
        "secondary_unload": "inactivity", "secondary_idle_minutes": 4,
        "temperature": "broken", "seed": 42, "duration_delta": 0, "max_tokens_per_chunk": 50, "gain_db": -6
    })";
    const auto engine_preferences = root / "X-Speech-Speak-engine.json";
    std::ofstream(engine_preferences) << R"({"enabled":false,"cpu_threads":1})";
    load(1, argv[1], root / "64" / fs::u8path(argv[1]).filename());
    const auto& provider_window = plugins[1].window;
    require(provider_window.right - provider_window.left == 720 &&
        provider_window.top - provider_window.bottom == 610 && provider_minimum_width == 480,
        "Provider window must open at 720 by 610 and keep a minimum width of 480");
    plugins[3].enabled = true;
    for (int attempt = 0; attempt < 30; ++attempt) {
        pump();
        require(request(3, make_request(XSPEAK_GET_STATUS)).ready == 0, "Persistently disabled provider became ready");
#ifdef __linux__
        require(find_worker_pid() < 0, "Persistently disabled provider spawned a helper");
#endif
        std::this_thread::sleep_for(5ms);
    }
    current = 1;
    plugins[1].disable();
    fs::remove(engine_preferences);
    require(plugins[1].enable() == 1, "Could not enable the provider after restoring its startup setting");
    load(2, argv[2], root / "diagnostic/64" / fs::u8path(argv[2]).filename());
    require(plugins[1].name == "X-Speech Speak" && plugins[2].name == "X-Speech Speak Diagnostic",
        "Plugin names must match the names in the package");
    current = 3;
    require(XPLMFindPluginBySignature("wiksa.x-speech-speak") == 1, "Provider signature must identify X-Speech Speak");
    require(XPLMFindPluginBySignature("wiksa.x-speech-speak-diagnostic") == 2, "Diagnostic signature must identify X-Speech Speak");
    require(plugins[1].menu_entry == "Settings", "Provider menu entry must be Settings");
    plugins[3].enabled = plugins[4].enabled = true;
    if (argc == 6) check_locales(argv[5]);
    // Exercise the message boundary with raw request headers and no valid current payload.
    current = 3;
    auto unrelated = make_request(XSPEAK_GET_STATUS);
    XPLMSendMessageToPlugin(1, 0x58535001, &unrelated);
    require(unrelated.status == XSPEAK_UNAVAILABLE, "Unrecognized message modified a request");
    std::array<std::uint32_t, 48> unsupported{};
    unsupported[0] = XSPEAK_ABI_VERSION + 1;
    unsupported[1] = sizeof(unsupported);
    unsupported[2] = XSPEAK_SPEAK;
    unsupported[3] = XSPEAK_UNAVAILABLE;
    const auto unsupported_payload = unsupported;
    XPLMSendMessageToPlugin(1, XSPEAK_MESSAGE_REQUEST, unsupported.data());
    require(unsupported[3] == XSPEAK_BAD_ABI, "Unsupported ABI was not rejected");
    unsupported[3] = XSPEAK_UNAVAILABLE;
    require(unsupported == unsupported_payload, "ABI rejection modified the unsupported payload");
    std::array<std::uint32_t, 4> short_request = {
        XSPEAK_ABI_VERSION, sizeof(short_request), XSPEAK_SPEAK, XSPEAK_UNAVAILABLE};
    XPLMSendMessageToPlugin(1, XSPEAK_MESSAGE_REQUEST, short_request.data());
    require(short_request[3] == XSPEAK_BAD_ABI, "Short request was not rejected");
    short_request[1] = 3 * sizeof(std::uint32_t);
    short_request[3] = XSPEAK_UNAVAILABLE;
    XPLMSendMessageToPlugin(1, XSPEAK_MESSAGE_REQUEST, short_request.data());
    require(short_request[3] == XSPEAK_UNAVAILABLE, "Rejection wrote beyond the declared request size");

    auto ready = [] { return request(3, make_request(XSPEAK_GET_STATUS)).ready != 0; };
    wait_for(ready, "Provider did not start");
    auto sequence = make_request(XSPEAK_GET_CAPABILITIES);
    sequence = request(3, sequence);
    require(sequence.status == XSPEAK_OUTPUT_LIMIT && sequence.result_bytes > 100, "Capability size probe");
    std::string catalog(sequence.result_bytes, '\0');
    sequence.result = catalog.data();
    sequence.result_capacity = sequence.result_bytes;
    require(request(3, sequence).status == XSPEAK_OK && catalog.find("phonon-40m-en") != std::string::npos &&
        catalog.find("\"allow_secondary_model\":true") != std::string::npos &&
        catalog.find("\"weight_format\":\"q8\"") != std::string::npos, "Capability content or saved model settings");
    require(catalog.find("\"default_radio_profile\":\"faa\"") != std::string::npos &&
        catalog.find("\"default_language\":\"en\"") != std::string::npos &&
        catalog.find("\"default_voice\":\"default\"") != std::string::npos &&
        catalog.find("\"default_model_ready\":true") != std::string::npos &&
        catalog.find("\"synthesis_defaults\":{") != std::string::npos &&
        catalog.find("\"gain_db\":-6.0") != std::string::npos, "Provider did not report its effective settings");
    show(1);
    show(1);
    show(2);
    require(draw_calls > 0, "No Panel Graphics calls");
    require(provider_colors.count(IM_COL32(128, 189, 255, 255)), "Section heading blue missing");
    require(provider_colors.count(IM_COL32(54, 82, 122, 255)), "Selected tab theme missing");
    require(provider_colors.count(IM_COL32(53, 58, 68, 255)), "Dropdown field theme missing");

    const std::string text = "Heading {heading:270}, runway {runway:09L}, speed {speed:300}.";
    auto speak = make_request(XSPEAK_SPEAK);
    const std::string bad_text("Invalid \xc3x");
    speak.text = view(bad_text);
    const auto rejected = request(3, speak);
    require(rejected.status == XSPEAK_BAD_REQUEST && rejected.request_id == 0,
        "Malformed UTF-8 was accepted");
    speak.text = view(text);
    speak.options = XSPEAK_SEED;
    speak.seed = 42;
    speak.delivery = XSPEAK_STREAM;
    const auto first = request(3, speak);
    speak.delivery = XSPEAK_COMPLETE;
    speak.radio_profile = XSPEAK_FAA;
    speak.options |= XSPEAK_GAIN_DB;
    const auto other = request(4, speak);
    speak.radio_profile = XSPEAK_SERA;
    speak.options = XSPEAK_SEED;
    const auto sera = request(3, speak);
    require(first.status == XSPEAK_OK && other.status == XSPEAK_OK && sera.status == XSPEAK_OK, "Native requests rejected");
    results[first.request_id].owner = 3;
    results[other.request_id].owner = 4;
    results[sera.request_id].owner = 3;
    wait_for([&] { return results[first.request_id].done && results[other.request_id].done &&
        results[sera.request_id].done; }, "Requests did not terminate");
    require(results[first.request_id].status == XSPEAK_OK && results[other.request_id].status == XSPEAK_OK &&
        results[first.request_id].chunks > 1 && results[other.request_id].chunks == 1, "Audio delivery");
    require(results[first.request_id].samples == results[other.request_id].samples &&
        results[sera.request_id].status == XSPEAK_OK &&
        results[sera.request_id].samples != results[first.request_id].samples, "Saved FAA default or SERA override ignored");
    const auto default_energy = results[first.request_id].energy;
    const auto override_energy = results[other.request_id].energy;
    require(default_energy > override_energy * 0.23 && default_energy < override_energy * 0.29,
        "Saved gain or request override was ignored");

    std::string longer;
    for (int i = 0; i < 16; ++i) longer += "Hold short of runway {runway:09L}. ";
    speak.delivery = XSPEAK_STREAM;
    speak.text = view(longer);
    const auto cancel_test = request(3, speak);
    require(cancel_test.status == XSPEAK_OK, "Cancellation test rejected");
    results[cancel_test.request_id].owner = 3;
    cancel_at_first_audio = cancel_test.request_id;
    std::this_thread::sleep_for(400ms);
    wait_for([&] { return results[cancel_test.request_id].done; }, "Cancellation did not finish");
    require(results[cancel_test.request_id].status == XSPEAK_CANCELLED, "Wrong cancelled status");

#ifdef __linux__
    auto worker_pid = [] {
        const auto child = find_worker_pid();
        require(child > 0, "No worker PID");
        return child;
    };
    const auto interrupted = request(3, speak);
    require(interrupted.status == XSPEAK_OK, "Recovery request rejected");
    results[interrupted.request_id].owner = 3;
    wait_for([&] { return results[interrupted.request_id].chunks > 0; }, "No audio before interruption");
    require(!results[interrupted.request_id].done, "Request completed before the interruption");
    require(kill(worker_pid(), SIGKILL) == 0, "Could not simulate worker loss");
    wait_for([&] { return results[interrupted.request_id].done && ready(); }, "Worker did not recover");
    require(results[interrupted.request_id].status == XSPEAK_ENGINE_LOST, "Wrong worker loss status");

    const auto stalled = request(3, speak);
    require(stalled.status == XSPEAK_OK, "Stalled request rejected");
    results[stalled.request_id].owner = 3;
    wait_for([&] { return results[stalled.request_id].chunks > 0; }, "No audio before cancellation");
    require(kill(worker_pid(), SIGSTOP) == 0, "Could not suspend test worker");
    const auto waiting = request(4, speak);
    require(waiting.status == XSPEAK_OK, "Queued request rejected");
    results[waiting.request_id].owner = 4;
    auto cancel = make_request(XSPEAK_CANCEL);
    cancel.request_id = stalled.request_id;
    require(request(3, cancel).status == XSPEAK_OK, "Cancel rejected");
    wait_for([&] { return results[waiting.request_id].done && results[stalled.request_id].done && ready(); },
             "No recovery after cancellation timeout");
    require(results[stalled.request_id].status == XSPEAK_CANCELLED &&
            results[waiting.request_id].status == XSPEAK_ENGINE_LOST, "Incorrect per-client timeout status");
    check_model_folder_recovery(fs::absolute(fs::u8path(argv[4])));
#endif

    for (int id : {2, 1}) {
        current = id;
        plugins[id].disable();
        plugins[id].enabled = false;
        plugins[id].stop();
#ifdef _WIN32
        FreeLibrary(static_cast<HMODULE>(plugins[id].module));
#else
        dlclose(plugins[id].module);
#endif
    }
#ifdef __linux__
    if (argc == 6) check_clipboard();
#endif
    fs::remove_all(root);
    std::cout << "Loaded both modules and tested SDK callbacks and two clients\n";
    return 0;
}
