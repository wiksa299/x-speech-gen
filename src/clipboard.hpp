#pragma once

#include <filesystem>
#include <optional>
#include <atomic>
#include <string>

namespace xspeak {
bool copy_clipboard_text(const std::filesystem::path& helper, const std::atomic_bool& stop, const std::string& text);
std::optional<std::string> paste_clipboard_text(const std::filesystem::path& helper, const std::atomic_bool& stop);
}
