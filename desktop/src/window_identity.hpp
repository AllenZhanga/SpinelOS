#pragma once

#include <algorithm>
#include <cctype>
#include <string>
#include <string_view>

namespace spinel::window_identity {

inline std::string lowercase(std::string_view text) {
    std::string result(text);
    std::transform(result.begin(), result.end(), result.begin(), [](unsigned char ch) { return std::tolower(ch); });
    return result;
}

inline bool is_proton_app_id(std::string_view app_id) {
    return lowercase(app_id).starts_with("steam_app_");
}

inline bool is_generic_proton_app_id(std::string_view app_id) {
    const auto id = lowercase(app_id);
    return id == "steam_app_default" || id == "steam_app_0";
}

inline std::string app_match_text(const std::string &app_id, const std::string &title) {
    return is_proton_app_id(app_id) ? title : app_id + " " + title;
}

inline bool matches_term(const std::string &app_id, const std::string &title, std::string_view term) {
    const auto needle = lowercase(term);
    if (needle.empty() || (is_proton_app_id(app_id) && needle == "steam")) return false;
    const auto text = is_generic_proton_app_id(app_id) ? title : app_id + " " + title;
    return lowercase(text).find(needle) != std::string::npos;
}

}  // namespace spinel::window_identity
