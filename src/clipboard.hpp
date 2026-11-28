#pragma once

#include <optional>
#include <string>

namespace xspeak {
bool copy_clipboard_text(const std::string& text);
std::optional<std::string> paste_clipboard_text();
}
