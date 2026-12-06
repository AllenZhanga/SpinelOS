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

inline bool is_positive_digits(std::string_view value) {
    if (value.empty()) return false;
    bool nonzero = false;
    for (unsigned char ch : value) {
        if (!std::isdigit(ch)) return false;
        if (ch != '0') nonzero = true;
    }
    return nonzero;
}

inline std::string extract_steam_appid(std::string_view app_id) {
    const auto id = lowercase(app_id);
    if (!id.starts_with("steam_app_")) return {};
    std::string_view suffix(id.data() + 10, id.size() - 10);
    return is_positive_digits(suffix) ? std::string(suffix) : std::string{};
}

inline std::string extract_steam_appid_from_text(std::string_view text) {
    const auto low = lowercase(text);
    auto extract_digits_at = [&](size_t pos) -> std::string {
        while (pos < low.size() && (low[pos] == ' ' || low[pos] == '=' || low[pos] == ':')) ++pos;
        size_t start = pos;
        while (pos < low.size() && std::isdigit(static_cast<unsigned char>(low[pos]))) ++pos;
        std::string_view digits(low.data() + start, pos - start);
        if (pos < low.size() && (std::isalpha(static_cast<unsigned char>(low[pos])) || low[pos] == '_')) {
            return {};
        }
        return is_positive_digits(digits) ? std::string(digits) : std::string{};
    };
    for (std::string_view prefix : {"steam_icon_", "steam_app_", "steam://rungameid/", "-applaunch "}) {
        size_t at = 0;
        while ((at = low.find(prefix, at)) != std::string::npos) {
            std::string appid = extract_digits_at(at + prefix.size());
            if (!appid.empty()) return appid;
            at += prefix.size();
        }
    }
    return {};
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
