// Panel Graphics wrapper adapted from X-Speech Rekon (MIT, copyright 2026 wiksa).
#include "window.hpp"
#include "clipboard.hpp"
#include "locale.hpp"
#include "ui_feedback.hpp"

#include <XPLMPanelGraphics.h>
#include <XPLMProcessing.h>
#include <XPLMUtilities.h>
#include <imgui_internal.h>
#include <misc/cpp/imgui_stdlib.h>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdlib>
#include <exception>
#include <stdexcept>
#include <utility>
#include <vector>

namespace xspeak {

namespace {
class Context {
public:
    explicit Context(ImGuiContext* context) : previous_(ImGui::GetCurrentContext()) { ImGui::SetCurrentContext(context); }
    ~Context() { ImGui::SetCurrentContext(previous_); }
private:
    ImGuiContext* previous_;
};

namespace fs = std::filesystem;
using FontFace = std::pair<fs::path, int>;
constexpr ImWchar base_glyphs[] = {0x0020, 0x052f, 0x2000, 0x206f, 0};
constexpr int max_window_extent = 32767;
constexpr std::size_t max_input_glyphs = 4096;
constexpr ImVec2 tab_padding{10.f, 7.f};

std::vector<FontFace> cjk_fonts(const std::string& code) {
#ifdef _WIN32
    const auto* windows = _wgetenv(L"WINDIR");
    const fs::path fonts = (windows ? fs::path(windows) : fs::path(L"C:/Windows")) / "Fonts";
    const auto* face = code == "ja" ? "meiryo.ttc" : code == "ko" ? "malgun.ttf" : "msyh.ttc";
    const auto* alternate = code == "ja" ? "msgothic.ttc" : code == "ko" ? "gulim.ttc" : "simsun.ttc";
    return {{fonts / face, 0}, {fonts / alternate, 0}};
#elif defined(__APPLE__)
    const fs::path fonts = "/System/Library/Fonts";
    const auto* face = code == "ja" ? "ヒラギノ角ゴシック W3.ttc" :
        code == "ko" ? "AppleSDGothicNeo.ttc" : "PingFang.ttc";
    return {{fonts / fs::u8path(face), 0}, {fonts / "Supplemental" / fs::u8path(face), 0},
            {fonts / "Hiragino Sans GB.ttc", 0}};
#else
    const int face = code == "ja" ? 0 : code == "ko" ? 1 : 2;
    std::vector<FontFace> fonts = {
        {"/usr/share/fonts/opentype/noto/NotoSansCJK-Regular.ttc", face},
        {"/usr/share/fonts/noto-cjk/NotoSansCJK-Regular.ttc", face},
        {"/usr/share/fonts/noto/NotoSansCJK-Regular.ttc", face}
    };
    if (code == "ja") fonts.emplace_back("/usr/share/fonts/droid/DroidSansJapanese.ttf", 0);
    fonts.emplace_back("/usr/share/fonts/droid/DroidSansFallbackFull.ttf", 0);
    return fonts;
#endif
}
}

float push_compact_control_style() {
    const float font_size = ImGui::GetFontSize();
    const float height = std::max(16.f, font_size);
    const auto& style = ImGui::GetStyle();
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, {style.FramePadding.x, (height - font_size) * 0.5f});
    ImGui::PushStyleVar(ImGuiStyleVar_ItemInnerSpacing, {compact_control_label_gap, style.ItemInnerSpacing.y});
    return height;
}

void pop_compact_control_style() {
    ImGui::PopStyleVar(2);
}

bool begin_scroll_page(const char* id) {
    constexpr float scrollbar_gap = 8.f;
    constexpr auto track_color = IM_COL32(33, 33, 36, 255);
    const auto tabs_bottom = ImGui::GetCurrentTabBar()->BarRect.Max.y;
    const auto page_top = tabs_bottom + scrollbar_gap;
    const auto page_bottom = ImGui::GetWindowPos().y + ImGui::GetWindowHeight() - scrollbar_gap;
    const auto top_padding = std::max(0.f, ImGui::GetCursorScreenPos().y - page_top);
    ImGui::SetCursorScreenPos({ImGui::GetCursorScreenPos().x, page_top});
    auto* parent_draw = ImGui::GetWindowDrawList();
    // ImGui may draw child decorations in the parent. Keep the track behind either draw list.
    parent_draw->ChannelsSplit(2);
    parent_draw->ChannelsSetCurrent(1);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, {0.f, top_padding});
    ImGui::PushStyleColor(ImGuiCol_ScrollbarBg, IM_COL32(0, 0, 0, 0));
    ImGui::PushStyleColor(ImGuiCol_ScrollbarGrab, IM_COL32(88, 88, 92, 255));
    const bool visible = ImGui::BeginChild(id, {0.f, std::max(1.f, page_bottom - page_top)},
                                          ImGuiChildFlags_AlwaysUseWindowPadding, ImGuiWindowFlags_NoBackground);
    ImGui::PopStyleColor(2);
    ImGui::PopStyleVar();
    auto& page = *ImGui::GetCurrentWindow();
    if (visible && page.ScrollbarY) {
        parent_draw->ChannelsSetCurrent(0);
        const auto track = ImGui::GetWindowScrollbarRect(&page, ImGuiAxis_Y);
        const float radius = std::min({5.f, track.GetWidth() * .5f, track.GetHeight() * .5f});
        parent_draw->AddRectFilled(track.Min, track.Max, track_color, radius);
        // Keep the content clear of the scrollbar without moving its left edge.
        if (ImGui::GetContentRegionAvail().x > scrollbar_gap) {
            page.WorkRect.Max.x -= scrollbar_gap;
            page.ParentWorkRect.Max.x -= scrollbar_gap;
            page.ContentRegionRect.Max.x -= scrollbar_gap;
        }
    }
    parent_draw->ChannelsMerge();
    return visible;
}

bool begin_settings_tabs(const char* id) {
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, tab_padding);
    ImGui::PushStyleVar(ImGuiStyleVar_TabBarBorderSize, 0.f);
    const bool visible = ImGui::BeginTabBar(id, ImGuiTabBarFlags_DrawSelectedOverline);
    ImGui::PopStyleVar(2);
    return visible;
}

void end_settings_tabs() {
    const auto rect = ImGui::GetCurrentTabBar()->BarRect;
    ImGui::EndTabBar();
    // Draw the neutral separator after the tabs so their fills cannot cover it.
    ImGui::GetWindowDrawList()->AddRectFilled({rect.Min.x, rect.Max.y - 1.f}, rect.Max,
                                             ImGui::GetColorU32(ImGuiCol_Border));
}

bool begin_settings_tab(const char* label) {
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, tab_padding);
    const bool selected = ImGui::BeginTabItem(label);
    ImGui::PopStyleVar();
    return selected;
}

void wrapped_item_tooltip(const char* text, bool focused) {
    if (!focused && !ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip)) return;
    if (!ImGui::BeginTooltip()) return;
    const float width = std::clamp(ImGui::GetIO().DisplaySize.x - 40.f, 1.f, 360.f);
    ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + width);
    ImGui::TextUnformatted(text);
    ImGui::PopTextWrapPos();
    ImGui::EndTooltip();
}

void draw_disclosure_triangle(bool open) {
    const auto min = ImGui::GetItemRectMin();
    const auto max = ImGui::GetItemRectMax();
    const float font = ImGui::GetFontSize();
    constexpr float scale = .70f; // Match the tree nodes used by request cards.
    const auto color = ImGui::GetColorU32(ImGuiCol_TextDisabled);
    const ImVec2 origin{max.x - ImGui::GetStyle().FramePadding.x - font,
        (min.y + max.y - font * scale) * .5f};
    ImGui::RenderArrow(ImGui::GetWindowDrawList(), origin, color, open ? ImGuiDir_Up : ImGuiDir_Down, scale);
}

Window::Window(std::function<void()> draw, int width, int height, const std::filesystem::path& fallback_font,
               bool section_headings, int minimum_width, WindowScroll scroll)
    : draw_content_(std::move(draw)), base_font_(fallback_font), section_headings_(section_headings), scroll_(scroll) {
    const auto previous = ImGui::GetCurrentContext();
    imgui_ = ImGui::CreateContext();
    ImGui::SetCurrentContext(previous);
    {
        Context context(imgui_);
        auto& io = ImGui::GetIO();
        io.IniFilename = nullptr;
        io.LogFilename = nullptr;
        io.BackendFlags |= ImGuiBackendFlags_RendererHasVtxOffset;
        io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
        auto& platform = ImGui::GetPlatformIO();
        platform.Platform_ClipboardUserData = this;
        platform.Platform_SetClipboardTextFn = [](ImGuiContext*, const char* text) {
            auto& window = *static_cast<Window*>(ImGui::GetPlatformIO().Platform_ClipboardUserData);
            try {
                window.copy_text(text, true);
            } catch (const std::exception&) {
                window.show_clipboard_error("clipboard.copy_failed");
            }
        };
        platform.Platform_GetClipboardTextFn = [](ImGuiContext*) -> const char* { return nullptr; };
        if (!fallback_font.empty()) {
            char simulator_path[1024]{};
            XPLMGetSystemPath(simulator_path);
            const auto roboto = fs::u8path(simulator_path) / "Resources/fonts/Roboto-Regular.ttf";
            std::error_code error;
            if (fs::is_regular_file(roboto, error)) base_font_ = roboto;
        }
        auto& style = ImGui::GetStyle();
        style.WindowPadding = {16, 16};
        style.FramePadding = {9, 5};
        style.ItemSpacing = {9, 8};
        style.CellPadding = {10, 6};
        style.FrameRounding = 3;
        style.WindowRounding = 0;
        style.Colors[ImGuiCol_WindowBg] = {0.14f, 0.14f, 0.15f, 1};
        style.Colors[ImGuiCol_ChildBg] = {0.10f, 0.10f, 0.11f, 1};
        style.Colors[ImGuiCol_Text] = {0.95f, 0.96f, 0.98f, 1};
        style.Colors[ImGuiCol_TextDisabled] = {0.64f, 0.67f, 0.72f, 1};
        style.Colors[ImGuiCol_Header] = {0.18f, 0.27f, 0.40f, 1};
        style.Colors[ImGuiCol_Button] = {0.19f, 0.29f, 0.44f, 1};
    }

    int left, top, right, bottom;
    XPLMGetScreenBoundsGlobal(&left, &top, &right, &bottom);
    XPLMCreateWindow_t params{};
    params.structSize = sizeof(params);
    params.left = left + 55;
    params.top = top - 75;
    params.right = std::min(right - 12, params.left + width);
    params.bottom = std::max(bottom + 12, params.top - height);
    params.visible = 0;
    params.drawWindowFunc = draw_cb;
    params.handleMouseClickFunc = click_cb;
    params.handleKeyFunc = key_cb;
    params.handleCursorFunc = cursor_cb;
    params.handleMouseWheelFunc = wheel_cb;
    params.refcon = this;
    params.decorateAsFloatingWindow = xplm_WindowDecorationRoundRectangle;
    params.layer = xplm_WindowLayerFloatingWindows;
    params.contentType = xplm_WindowContentTypePanelGraphics;
    window_ = XPLMCreateWindowEx(&params);
    if (window_ && minimum_width > 0)
        XPLMSetWindowResizingLimits(window_, minimum_width, 1, max_window_extent, max_window_extent);
}

void Window::build_fonts() {
    auto& atlas = *ImGui::GetIO().Fonts;
    if (texture_) {
        XPLMDestroyTexture(texture_);
        texture_ = nullptr;
    }
    atlas.Clear();
    atlas.SetTexID(0);
    const auto add_font = [&](float size, bool editable) {
        ImFontConfig config;
        config.SizePixels = size;
        std::error_code error;
        auto* font = fs::is_regular_file(base_font_, error) ?
            atlas.AddFontFromFileTTF(base_font_.u8string().c_str(), size, &config, base_glyphs) :
            atlas.AddFontDefault(&config);
        const auto merge = [&](const FontFace& source, const ImVector<ImWchar>& ranges) {
            if (source.first.empty() || ranges.empty()) return;
            config.MergeMode = true;
            config.FontNo = source.second;
            atlas.AddFontFromFileTTF(source.first.u8string().c_str(), size, &config, ranges.Data);
        };
        merge(locale_font_, extra_glyphs_);
        if (editable)
            for (const auto& input : input_fonts_) merge(input.font, input.ranges);
        return font;
    };
    add_font(16, true);
    if (section_headings_) heading_font_ = add_font(18, false);
}

void Window::load_locale(Locale& locale, const fs::path& root, int selection) {
#ifdef _WIN32
    clipboard_helper_ = root / "bin/xspeak-engine.exe";
#endif
    locale.load(root, selection);
    locale_ = &locale;
    Context context(imgui_);
    auto& atlas = *ImGui::GetIO().Fonts;
    const auto& code = locale.code();
    if (code != "ja" && code != "zh" && code != "ko") {
        locale_font_ = {};
        const bool rebuild = atlas.Fonts.empty() || !extra_glyphs_.empty();
        extra_glyphs_.clear();
        if (rebuild) build_fonts();
        return;
    }

    ImFontGlyphRangesBuilder needed;
    const auto text = locale.glyph_text();
    needed.AddText(text.c_str());
    extra_glyphs_.clear();
    needed.BuildRanges(&extra_glyphs_);
    const auto has_glyphs = [&] {
        auto* font = atlas.Fonts.front();
        for (int i = 0; i + 1 < extra_glyphs_.Size; i += 2)
            for (unsigned glyph = extra_glyphs_[i]; glyph <= extra_glyphs_[i + 1]; ++glyph)
                if (!font->FindGlyphNoFallback(static_cast<ImWchar>(glyph))) return false;
        return true;
    };
    for (const auto& [path, face] : cjk_fonts(code)) {
        std::error_code error;
        if (!fs::is_regular_file(path, error)) continue;
        locale_font_ = {path, face};
        build_fonts();
        if (atlas.Build() && has_glyphs()) return;
    }
    const auto warning = "X-Speech Speak: No system font covers the " + code + " interface catalog. Using English.\n";
    XPLMDebugString(warning.c_str());
    locale.load(root, 1);
    locale_font_ = {};
    extra_glyphs_.clear();
    build_fonts();
}

void Window::include_glyphs(std::string_view text) {
    if (text.empty()) return;
    const auto* end = text.data() + text.size();
    for (auto* current = text.data(); current < end;) {
        unsigned codepoint = 0;
        current += ImTextCharFromUtf8(&codepoint, current, end);
        const bool hangul = (codepoint >= 0x1100 && codepoint <= 0x11ff) ||
            (codepoint >= 0x3130 && codepoint <= 0x318f) || (codepoint >= 0xa960 && codepoint <= 0xa97f) ||
            (codepoint >= 0xac00 && codepoint <= 0xd7ff);
        const bool east_asian = (codepoint >= 0x2e80 && codepoint <= 0x9fff) ||
            (codepoint >= 0xf900 && codepoint <= 0xfaff) || (codepoint >= 0xff00 && codepoint <= 0xffef) ||
            (codepoint >= 0x20000 && codepoint <= 0x323af);
        if (!hangul && !east_asian) continue;
        auto& input = input_fonts_[hangul ? 1 : 0];
        if (input.glyphs.size() < max_input_glyphs && input.glyphs.insert(codepoint).second)
            input_fonts_dirty_ = true;
    }
}

void Window::update_input_fonts() {
    if (!input_fonts_dirty_) return;
    input_fonts_dirty_ = false;
    bool rebuild = false;
    const bool prefer_chinese = locale_ && locale_->code() == "zh";
    for (std::size_t index = 0; index < input_fonts_.size(); ++index) {
        auto& input = input_fonts_[index];
        if (input.glyphs.empty()) continue;
        if (input.font.first.empty()) {
            auto candidates = cjk_fonts(index == 0 ? (prefer_chinese ? "zh" : "ja") : "ko");
            if (index == 0) {
                const auto alternate = cjk_fonts(prefer_chinese ? "ja" : "zh");
                candidates.insert(candidates.end(), alternate.begin(), alternate.end());
            }
            for (const auto& candidate : candidates) {
                std::error_code error;
                if (!fs::is_regular_file(candidate.first, error)) continue;
                input.font = candidate;
                break;
            }
        }
        if (input.font.first.empty()) continue;
        input.ranges.clear();
        for (const auto glyph : input.glyphs) {
            if (!input.ranges.empty() && input.ranges.back() + 1 == glyph) input.ranges.back() = glyph;
            else {
                input.ranges.push_back(glyph);
                input.ranges.push_back(glyph);
            }
        }
        input.ranges.push_back(0);
        rebuild = true;
    }
    if (rebuild) build_fonts();
}

bool Window::edit_text(const char* label, std::string& value, float height, const char* hint) {
    struct Paste {
        const std::string* text;
        bool multiline;
    } edit{paste_text_ ? &*paste_text_ : nullptr, height > 0};
    const auto paste = [](ImGuiInputTextCallbackData* data) -> int {
        const auto& edit = *static_cast<Paste*>(data->UserData);
        std::string text;
        text.reserve(edit.text->size());
        const auto* end = edit.text->data() + edit.text->size();
        for (auto* current = edit.text->data(); current < end;) {
            unsigned codepoint = 0;
            const auto length = ImTextCharFromUtf8(&codepoint, current, end);
            if (codepoint == IM_UNICODE_CODEPOINT_INVALID)
                text += "\xef\xbf\xbd";
            else if ((codepoint >= 32 && codepoint != 127) || (edit.multiline && codepoint == '\n'))
                text.append(current, length);
            current += length;
        }
        if (text.empty()) return 0;
        const auto selected = std::abs(data->SelectionEnd - data->SelectionStart);
        const auto start = selected ? std::min(data->SelectionStart, data->SelectionEnd) : data->CursorPos;
        if (selected) data->DeleteChars(start, selected);
        data->CursorPos = start;
        data->InsertChars(start, text.data(), text.data() + text.size());
        return 0;
    };
    const bool enabled = !(ImGui::GetCurrentContext()->CurrentItemFlags & ImGuiItemFlags_Disabled);
    const auto flags = enabled && edit.text && paste_field_ == ImGui::GetID(label) ?
        ImGuiInputTextFlags_CallbackAlways : ImGuiInputTextFlags_None;
    const bool changed = edit.multiline ?
        ImGui::InputTextMultiline(label, &value, {-1, height}, flags, paste, &edit) :
        ImGui::InputTextWithHint(label, hint, &value, flags, paste, &edit);
    if (changed) include_glyphs(value);
    return changed;
}

void Window::show_clipboard_error(const char* key) {
    clipboard_notice_ = key;
    clipboard_notice_until_ = std::chrono::steady_clock::now() + std::chrono::seconds(4);
}

std::shared_future<bool> Window::copy_text(std::string text, bool notify) {
    if (clipboard_copy_.valid() || clipboard_read_.valid())
        throw std::runtime_error("Clipboard operation in progress");
    clipboard_copy_ = std::async(std::launch::async, copy_clipboard_text, clipboard_helper_,
        std::cref(clipboard_stopping_), std::move(text)).share();
    clipboard_copy_notify_ = notify;
    return clipboard_copy_;
}

void Window::start_paste() {
    if (clipboard_read_.valid() || paste_field_) return;
    const auto field = ImGui::GetActiveID();
    if (!ImGui::GetInputTextState(field)) return;
    try {
        // A paste immediately after a copy must wait for that copy to reach the system clipboard.
        clipboard_read_ = std::async(std::launch::async, [copy = clipboard_copy_, helper = clipboard_helper_, stop = &clipboard_stopping_]() -> std::optional<std::string> {
            if (copy.valid() && !copy.get()) return std::nullopt;
            return paste_clipboard_text(helper, *stop);
        });
        paste_field_ = field;
    } catch (const std::exception&) {
        show_clipboard_error("clipboard.paste_failed");
    }
}

void Window::poll_clipboard() {
    using namespace std::chrono_literals;
    if (clipboard_copy_.valid() && clipboard_copy_.wait_for(0s) == std::future_status::ready) {
        bool copied = false;
        try { copied = clipboard_copy_.get(); }
        catch (const std::exception&) {}
        clipboard_copy_ = {};
        if (!copied && clipboard_copy_notify_) show_clipboard_error("clipboard.copy_failed");
    }
    if (!clipboard_read_.valid() || clipboard_read_.wait_for(0s) != std::future_status::ready) return;

    std::optional<std::string> text;
    try { text = clipboard_read_.get(); }
    catch (const std::exception&) {}
    if (!paste_field_ || paste_field_ != ImGui::GetActiveID()) {
        paste_field_ = 0;
    } else if (text) {
        include_glyphs(*text);
        paste_text_ = std::move(text);
        clipboard_notice_ = nullptr;
    } else {
        paste_field_ = 0;
        show_clipboard_error("clipboard.paste_failed");
    }
}

void Window::draw_clipboard_notice() {
    if (!locale_ || !clipboard_notice_ || std::chrono::steady_clock::now() >= clipboard_notice_until_) return;
    const auto size = ImGui::GetIO().DisplaySize;
    ImGui::SetNextWindowPos({size.x - 12, size.y - 12}, ImGuiCond_Always, {1, 1});
    constexpr auto flags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize |
        ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoInputs;
    if (ImGui::Begin("##clipboard-notice", nullptr, flags)) {
        ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + std::clamp(size.x - 56.f, 1.f, 360.f));
        draw_feedback(locale_->text(clipboard_notice_), FeedbackTone::Error);
        ImGui::PopTextWrapPos();
    }
    ImGui::End();
}

Window::~Window() {
    clipboard_stopping_.store(true, std::memory_order_relaxed);
    if (clipboard_read_.valid()) clipboard_read_.wait();
    if (clipboard_copy_.valid()) clipboard_copy_.wait();
    if (window_) { hide(); XPLMDestroyWindow(window_); }
    if (texture_) XPLMDestroyTexture(texture_);
    if (imgui_) ImGui::DestroyContext(imgui_);
}

bool Window::visible() const { return window_ && XPLMGetWindowIsVisible(window_); }

void Window::section_heading(const char* text, bool field_label) const {
    if (field_label)
        ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, {ImGui::GetStyle().ItemSpacing.x, field_label_gap});
    ImGui::PushFont(heading_font_);
    ImGui::PushStyleColor(ImGuiCol_Text, {0.50f, 0.74f, 1.0f, 1.0f});
    ImGui::TextWrapped("%s", text);
    ImGui::PopStyleColor();
    ImGui::PopFont();
    if (field_label) ImGui::PopStyleVar();
}

void Window::help_heading(const char* title, const char* help) {
    constexpr float size = 16.f;
    constexpr float gap = 8.f;
    const float available = ImGui::GetContentRegionAvail().x;
    ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + std::max(1.f, available - size - gap));
    section_heading(title);
    ImGui::PopTextWrapPos();
    const float height = std::max(size, ImGui::GetItemRectSize().y);
    ImGui::SameLine(0.f, gap);
    ImGui::InvisibleButton("##help", {size, height}, ImGuiButtonFlags_EnableNav);

    // Match X-Copilote's vector marker independently of the active font.
    const auto position = ImGui::GetItemRectMin();
    const ImVec2 center{position.x + size * .5f, position.y + height * .5f};
    const auto color = ImGui::GetColorU32(ImGuiCol_TextDisabled);
    auto* draw = ImGui::GetWindowDrawList();
    constexpr float glyph_scale = .75f;
    const auto point = [&](float x, float y) {
        return ImVec2{center.x + x * glyph_scale, center.y + y * glyph_scale};
    };
    draw->AddCircle(center, 7.f, color);
    draw->PathLineTo(point(-2.6f, -2.3f));
    draw->PathBezierCubicCurveTo(point(-2.6f, -5.f), point(2.6f, -5.f), point(2.6f, -2.3f));
    draw->PathBezierCubicCurveTo(point(2.6f, -.3f), point(0.f, -.5f), point(0.f, 1.5f));
    draw->PathStroke(color);
    draw->AddCircleFilled(point(0.f, 3.8f), .7f * glyph_scale, color);

    if (ImGui::IsItemClicked()) keyboard_navigation_ = true;
    wrapped_item_tooltip(help, keyboard_navigation_ && ImGui::IsItemFocused());
}

void Window::show(const char* title) {
    if (!window_) return;
    set_title(title);
    XPLMSetWindowIsVisible(window_, 1);
    XPLMBringWindowToFront(window_);
}

void Window::set_title(const char* title) {
    if (window_) XPLMSetWindowTitle(window_, title);
}

void Window::hide() {
    if (!window_) return;
    Context context(imgui_);
    if (keyboard_) XPLMTakeKeyboardFocus(nullptr);
    keyboard_ = false;
    keyboard_navigation_ = false;
    paste_field_ = 0;
    paste_text_.reset();
    ImGui::GetIO().AddMouseButtonEvent(0, false);
    XPLMSetWindowIsVisible(window_, 0);
}

void Window::position(int x, int y) {
    int left, top, right, bottom;
    XPLMGetWindowGeometry(window_, &left, &top, &right, &bottom);
    ImGui::GetIO().AddMousePosEvent(float(x - left), float(top - y));
}

void Window::draw_cb(XPLMWindowID, void* data) {
    try { static_cast<Window*>(data)->draw(); }
    catch (const std::exception&) { XPLMDebugString("X-Speech Speak: window rendering failed\n"); }
}

int Window::click_cb(XPLMWindowID, int x, int y, XPLMMouseStatus status, void* data) {
    auto& self = *static_cast<Window*>(data);
    Context context(self.imgui_);
    self.position(x, y);
    if (status != xplm_MouseDrag) {
        const bool pressed = status == xplm_MouseDown;
        if (pressed) self.keyboard_navigation_ = false;
        ImGui::GetIO().AddMouseButtonEvent(0, pressed);
    }
    return 1;
}

int Window::wheel_cb(XPLMWindowID, int x, int y, int wheel, int clicks, void* data) {
    auto& self = *static_cast<Window*>(data);
    Context context(self.imgui_);
    self.position(x, y);
    ImGui::GetIO().AddMouseWheelEvent(wheel == 1 ? float(clicks) : 0, wheel == 0 ? float(clicks) : 0);
    return 1;
}

void Window::key_cb(XPLMWindowID, char character, XPLMKeyFlags flags, char key, void* data, int losing) {
    auto& self = *static_cast<Window*>(data);
    Context context(self.imgui_);
    auto& io = ImGui::GetIO();
    if (losing) {
        self.keyboard_ = false;
        self.keyboard_navigation_ = false;
        self.paste_field_ = 0;
        self.paste_text_.reset();
        io.AddFocusEvent(false);
        return;
    }
    const bool down = (flags & xplm_UpFlag) == 0;
    if (down && key == XPLM_VK_ESCAPE) self.keyboard_navigation_ = false;
    if (down && key == XPLM_VK_TAB && self.keyboard_ && !(flags & (xplm_ControlFlag | xplm_OptionAltFlag)))
        self.keyboard_navigation_ = true;
#ifdef __APPLE__
    io.AddKeyEvent(ImGuiMod_Super, (flags & xplm_ControlFlag) != 0);
#else
    io.AddKeyEvent(ImGuiMod_Ctrl, (flags & xplm_ControlFlag) != 0);
#endif
    io.AddKeyEvent(ImGuiMod_Shift, (flags & xplm_ShiftFlag) != 0);
    if (down && key == 'V' && (flags & xplm_ControlFlag) && !(flags & (xplm_OptionAltFlag | xplm_ShiftFlag))) {
        self.start_paste();
        return;
    }
    constexpr std::pair<int, ImGuiKey> keys[] = {
        {XPLM_VK_BACK, ImGuiKey_Backspace}, {XPLM_VK_DELETE, ImGuiKey_Delete},
        {XPLM_VK_TAB, ImGuiKey_Tab}, {XPLM_VK_SPACE, ImGuiKey_Space},
        {XPLM_VK_LEFT, ImGuiKey_LeftArrow}, {XPLM_VK_RIGHT, ImGuiKey_RightArrow},
        {XPLM_VK_UP, ImGuiKey_UpArrow}, {XPLM_VK_DOWN, ImGuiKey_DownArrow},
        {XPLM_VK_HOME, ImGuiKey_Home}, {XPLM_VK_END, ImGuiKey_End},
        {XPLM_VK_RETURN, ImGuiKey_Enter}, {XPLM_VK_ESCAPE, ImGuiKey_Escape},
        {'A', ImGuiKey_A}, {'C', ImGuiKey_C}, {'V', ImGuiKey_V}, {'X', ImGuiKey_X},
        {'Y', ImGuiKey_Y}, {'Z', ImGuiKey_Z}
    };
    for (const auto& entry : keys) {
        if (entry.first == static_cast<unsigned char>(key)) io.AddKeyEvent(entry.second, down);
    }
    if (down && !(flags & xplm_ControlFlag) && static_cast<unsigned char>(character) >= 32 && character != 127) {
        io.AddInputCharacter(static_cast<unsigned char>(character));
    }
}

void Window::draw() {
    Context context(imgui_);
    auto& io = ImGui::GetIO();
    poll_clipboard();
    update_input_fonts();
    if (!texture_) {
        unsigned char* pixels = nullptr;
        int width = 0, height = 0;
        io.Fonts->GetTexDataAsRGBA32(&pixels, &width, &height);
        texture_ = XPLMCreateTexture(pixels, width, height);
        if (!texture_) return;
        io.Fonts->SetTexID(reinterpret_cast<ImTextureID>(texture_));
    }
    int left, top, right, bottom, x, y;
    XPLMGetWindowGeometry(window_, &left, &top, &right, &bottom);
    XPLMGetMouseLocationGlobal(&x, &y);
    position(x, y);
    io.DisplaySize = {float(right - left), float(top - bottom)};
    io.DeltaTime = std::max(0.001f, XPLMGetElapsedTime() - frame_time_);
    frame_time_ = XPLMGetElapsedTime();
    io.DeltaTime = std::min(io.DeltaTime, 0.1f);
    ImGui::NewFrame();
    ImGui::SetNextWindowPos({0, 0});
    ImGui::SetNextWindowSize(io.DisplaySize);
    auto flags = ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove |
        ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoSavedSettings;
    if (scroll_ == WindowScroll::Tabs) {
        flags |= ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse;
        // The tabs manage their own scroll extent inside the fixed window.
        ImGui::SetNextWindowContentSize({0.f, 1.f});
    }
    ImGui::Begin("##xspeak", nullptr, flags);
    try { draw_content_(); }
    catch (const std::exception&) {
        const bool recovery_asserts = io.ConfigErrorRecoveryEnableAssert;
        io.ConfigErrorRecoveryEnableAssert = false;
        ImGui::EndFrame();
        io.ConfigErrorRecoveryEnableAssert = recovery_asserts;
        throw;
    }
    ImGui::End();
    if (paste_text_ || paste_field_ != ImGui::GetActiveID()) paste_field_ = 0;
    paste_text_.reset();
    draw_clipboard_notice();
    ImGui::Render();
    const bool wants_keyboard = io.WantTextInput || keyboard_navigation_;
    if (wants_keyboard != keyboard_) {
        keyboard_ = wants_keyboard;
        XPLMTakeKeyboardFocus(keyboard_ ? window_ : nullptr);
        if (keyboard_) io.AddFocusEvent(true);
    }

    const auto* data = ImGui::GetDrawData();
    static_assert(sizeof(ImDrawVert) == 20 && offsetof(ImDrawVert, col) == 16);
    static_assert(sizeof(ImDrawIdx) == sizeof(uint16_t));
    XPLMTransformPush();
    struct RestoreTransform { ~RestoreTransform() { XPLMTransformPop(); } } restore_transform;
    XPLMTransformTranslate(float(left), float(top));
    XPLMTransformScale(1.0f, -1.0f);
    std::vector<XPLMDrawCall_t> calls;
    for (int i = 0; i < data->CmdListsCount; ++i) {
        const auto& list = *data->CmdLists[i];
        calls.clear();
        for (const auto& command : list.CmdBuffer) {
            if (command.UserCallback) continue;
            calls.push_back({reinterpret_cast<void*>(command.GetTexID()),
                {command.ClipRect.x, command.ClipRect.y, command.ClipRect.z, command.ClipRect.w},
                int(command.IdxOffset), int(command.ElemCount), int(command.VtxOffset)});
        }
        XPLMMesh_t mesh{list.VtxBuffer.Size, reinterpret_cast<const float*>(list.VtxBuffer.Data),
                        list.IdxBuffer.Size, list.IdxBuffer.Data};
        XPLMDrawCalls(&mesh, int(calls.size()), calls.data());
    }
}

} // namespace xspeak
