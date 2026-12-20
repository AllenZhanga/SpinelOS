#pragma once

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace spinel::window_identity {

inline std::string_view trim(std::string_view text) {
    const auto first = text.find_first_not_of(" \t\r\n");
    if (first == std::string_view::npos) return {};
    const auto last = text.find_last_not_of(" \t\r\n");
    return text.substr(first, last - first + 1);
}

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

inline bool is_shared_webui_app_id(std::string_view app_id) {
    const auto id = lowercase(trim(app_id));
    return id == "org.spinelos.webui" || id == "spinel-webui";
}

inline bool uses_title_for_identity(std::string_view app_id) {
    const auto trimmed = trim(app_id);
    return trimmed.empty() || is_generic_proton_app_id(trimmed) || is_shared_webui_app_id(trimmed);
}

inline bool matches_exact_app_id(const std::string &app_id, std::string_view term) {
    const auto needle = lowercase(trim(term));
    if (needle.empty() || uses_title_for_identity(app_id)) return false;
    return lowercase(trim(app_id)) == needle;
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
    if (is_proton_app_id(app_id)) return title;
    if (uses_title_for_identity(app_id)) return app_id.empty() ? title : (app_id + " " + title);
    return app_id;
}

inline bool matches_term(const std::string &app_id, const std::string &title, std::string_view term) {
    const auto needle = lowercase(trim(term));
    if (needle.empty() || (is_proton_app_id(app_id) && needle == "steam")) return false;
    const auto text = is_generic_proton_app_id(app_id)
        ? title
        : (uses_title_for_identity(app_id) ? (app_id.empty() ? title : (app_id + " " + title)) : app_id);
    return lowercase(text).find(needle) != std::string::npos;
}

struct DockWindowMatchInput {
    std::uint64_t id = 0;
    std::string app_id;
    std::string title;
    bool activated = false;
};

template <typename PinList>
inline std::vector<int> match_pins_to_windows(const PinList &pins,
                                              const std::vector<DockWindowMatchInput> &windows) {
    std::vector<int> assigned(pins.size(), -1);
    std::vector<bool> claimed(windows.size(), false);

    auto pick_window = [&](const auto &terms, bool exact_only) -> int {
        int best = -1;
        for (std::size_t wi = 0; wi < windows.size(); ++wi) {
            if (claimed[wi]) continue;
            const auto &w = windows[wi];
            bool hit = false;
            for (const auto &t : terms) {
                if (exact_only ? matches_exact_app_id(w.app_id, t) : matches_term(w.app_id, w.title, t)) {
                    hit = true;
                    break;
                }
            }
            if (!hit) continue;
            if (best < 0 || (w.activated && !windows[best].activated)) {
                best = static_cast<int>(wi);
                if (w.activated) break;
            }
        }
        return best;
    };

    // Pass 1: exact app_id matches across all pins so dedicated IDs win before looser fallback rules.
    for (std::size_t pi = 0; pi < pins.size(); ++pi) {
        const int wi = pick_window(pins[pi].win_match, true);
        if (wi >= 0) {
            assigned[pi] = wi;
            claimed[static_cast<std::size_t>(wi)] = true;
        }
    }

    // Pass 2: fallback matching only for pins still unmatched, never stealing claimed windows.
    for (std::size_t pi = 0; pi < pins.size(); ++pi) {
        if (assigned[pi] >= 0) continue;
        const int wi = pick_window(pins[pi].win_match, false);
        if (wi >= 0) {
            assigned[pi] = wi;
            claimed[static_cast<std::size_t>(wi)] = true;
        }
    }

    return assigned;
}

}  // namespace spinel::window_identity
