#pragma once

#include "xspeech_speak.h"

#include <imgui.h>
#include <string>

namespace xspeak {

constexpr ImU32 status_amber = IM_COL32(230, 187, 130, 255);
constexpr ImU32 status_red = IM_COL32(234, 146, 147, 255);

enum class FeedbackTone { Neutral, Warning, Error };

inline FeedbackTone request_feedback_tone(unsigned status) {
    switch (status) {
    case XSPEAK_OK:
    case XSPEAK_CANCELLED:
    case XSPEAK_NOT_FOUND:
        return FeedbackTone::Neutral;
    case XSPEAK_BUSY:
        return FeedbackTone::Warning;
    default:
        return FeedbackTone::Error;
    }
}

inline void draw_feedback(const char* text, FeedbackTone tone = FeedbackTone::Neutral) {
    if (!text || !*text) return;
    const auto color = tone == FeedbackTone::Neutral ? ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled) :
        ImGui::ColorConvertU32ToFloat4(tone == FeedbackTone::Warning ? status_amber : status_red);
    ImGui::PushStyleColor(ImGuiCol_Text, color);
    ImGui::TextWrapped("%s", text);
    ImGui::PopStyleColor();
}

struct Feedback {
    std::string text;
    FeedbackTone tone = FeedbackTone::Neutral;

    void clear() { text.clear(); }
    void draw() const { draw_feedback(text.c_str(), tone); }
};

}
