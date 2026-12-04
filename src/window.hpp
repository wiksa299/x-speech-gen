#pragma once

#include <XPLMDisplay.h>
#include <imgui.h>

#include <array>
#include <chrono>
#include <filesystem>
#include <functional>
#include <future>
#include <optional>
#include <set>
#include <atomic>
#include <string>
#include <string_view>
#include <utility>

namespace xspeak {

class Locale;

inline constexpr float field_label_gap = 8.f;
inline constexpr float compact_control_label_gap = 8.f;
float push_compact_control_style();
void pop_compact_control_style();
bool begin_scroll_page(const char* id);
bool begin_settings_tabs(const char* id);
bool begin_settings_tab(const char* label);
void end_settings_tabs();
void draw_disclosure_triangle(bool open);
void wrapped_item_tooltip(const char* text, bool focused = false);

enum class WindowScroll { Content, Tabs };

class Window {
public:
    explicit Window(std::function<void()> draw, int width = 690, int height = 680,
                    const std::filesystem::path& fallback_font = {}, bool section_headings = false,
                    int minimum_width = 0, WindowScroll scroll = WindowScroll::Content);
    ~Window();
    Window(const Window&) = delete;
    Window& operator=(const Window&) = delete;

    void show(const char* title);
    void set_title(const char* title);
    void hide();
    void load_locale(Locale& locale, const std::filesystem::path& root, int selection);
    std::shared_future<bool> copy_text(std::string text, bool notify = false);
    void include_glyphs(std::string_view text);
    bool edit_text(const char* label, std::string& value, float height = 0, const char* hint = nullptr);
    void section_heading(const char* text, bool field_label = false) const;
    void help_heading(const char* title, const char* help);
    bool visible() const;

private:
    static void draw_cb(XPLMWindowID window, void* data);
    static int click_cb(XPLMWindowID window, int x, int y, XPLMMouseStatus status, void* data);
    static int wheel_cb(XPLMWindowID window, int x, int y, int wheel, int clicks, void* data);
    static void key_cb(XPLMWindowID, char, XPLMKeyFlags, char, void*, int);
    static XPLMCursorStatus cursor_cb(XPLMWindowID, int, int, void*) { return xplm_CursorDefault; }
    void position(int x, int y);
    void draw();
    void build_fonts();
    void update_input_fonts();
    void poll_clipboard();
    void start_paste();
    void draw_clipboard_notice();
    void show_clipboard_error(const char* key);

    using FontFace = std::pair<std::filesystem::path, int>;
    struct InputFont {
        std::set<ImWchar> glyphs;
        ImVector<ImWchar> ranges;
        FontFace font;
    };
    std::function<void()> draw_content_;
    std::filesystem::path base_font_;
    bool section_headings_;
    WindowScroll scroll_;
    const Locale* locale_ = nullptr;
    FontFace locale_font_;
    ImVector<ImWchar> extra_glyphs_;
    std::array<InputFont, 2> input_fonts_;
    bool input_fonts_dirty_ = false;
    XPLMWindowID window_ = nullptr;
    ImGuiContext* imgui_ = nullptr;
    ImFont* heading_font_ = nullptr;
    std::filesystem::path clipboard_helper_;
    std::atomic_bool clipboard_stopping_{false};
    std::shared_future<bool> clipboard_copy_;
    bool clipboard_copy_notify_ = false;
    std::future<std::optional<std::string>> clipboard_read_;
    std::optional<std::string> paste_text_;
    ImGuiID paste_field_ = 0;
    const char* clipboard_notice_ = nullptr;
    std::chrono::steady_clock::time_point clipboard_notice_until_{};
    void* texture_ = nullptr;
    bool keyboard_ = false;
    bool keyboard_navigation_ = false;
    float frame_time_ = 0;
};

} // namespace xspeak
