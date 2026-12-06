#pragma once

#include "voice.hpp"

#include <cstddef>
#include <filesystem>
#include <string>
#include <string_view>

namespace spinel::ime {

struct Preferences {
    std::size_t page_size = 7;
    bool shift_switch = true;
    bool light = true;
    bool fuzzy_pinyin = false;
    VoicePreferences voice{};
    bool operator==(const Preferences &) const = default;
};

bool parse_preferences(std::string_view text, Preferences &preferences, std::string &error);
bool load_preferences(const std::filesystem::path &path, Preferences &preferences, std::string &error);
bool save_preferences(const std::filesystem::path &path, const Preferences &preferences, std::string &error);

}  // namespace spinel::ime
