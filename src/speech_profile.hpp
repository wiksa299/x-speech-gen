#pragma once

#include "service.hpp"

#include <algorithm>
#include <tuple>

namespace xspeak {
struct SpeechSelection {
    std::string model = "phonon-40m-en", language = "en", voice = "default";
    auto values() const { return std::tie(model, language, voice); }
};

struct SpeechProfile {
    SpeechSelection preferred, current;

    bool confirm() {
        if (preferred.values() == current.values()) return false;
        preferred = current;
        return true;
    }

    void refresh(const Json& catalog, const std::string& format) {
        current = preferred;
        const auto& models = catalog.at("models");
        const auto available = [&](const Json& model) { return model_has_format(model, format); };
        auto selected = std::find_if(models.begin(), models.end(), [&](const Json& entry) {
            return available(entry) && entry.at("id") == preferred.model;
        });
        if (selected == models.end()) {
            selected = std::find_if(models.begin(), models.end(), available);
            if (selected == models.end()) return;
            current = {selected->at("id").get<std::string>(), "en", "default"};
        }
        const auto& languages = selected->at("languages");
        const auto& voices = catalog.at("voices");
        if (std::find(languages.begin(), languages.end(), current.language) == languages.end() ||
            !language_has_voice(voices, current.language)) {
            current.language = "en";
            current.voice = "default";
        }
        if (current.voice == "default") return;
        if (std::none_of(voices.begin(), voices.end(), [&](const Json& entry) {
            return entry.at("voice_id") == current.voice && entry.at("language") == current.language;
        })) current.voice = "default";
    }
};
}
