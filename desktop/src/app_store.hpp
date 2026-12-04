#pragma once

#include "app_state.hpp"
#include "store_task.hpp"
#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <optional>
#include <string>

void push_store_catalog(AppState *state);
void start_store_action(AppState *state, const std::string &action, const std::string &payload);
void cancel_store_action(AppState *state);
void launch_store_app(AppState *state, const std::string &app_id);
bool store_is_busy(const AppState *state);
std::optional<spinel::store::Snapshot> store_task_snapshot(const AppState *state);
void store_views_changed(AppState *state);
void shutdown_store_tasks(AppState *state);

// Testable Store helpers
inline bool extract_percent_hint(const std::string &line, int &pct_out) {
    for (size_t i = 0; i < line.size(); ++i) {
        if (line[i] != '%' || i == 0) continue;
        size_t j = i;
        while (j > 0 && std::isdigit(static_cast<unsigned char>(line[j - 1]))) {
            --j;
        }
        if (j < i && j >= 2 && line[j - 1] == '.' &&
            std::isdigit(static_cast<unsigned char>(line[j - 2]))) {
            size_t int_start = j - 1;
            while (int_start > 0 && std::isdigit(static_cast<unsigned char>(line[int_start - 1]))) {
                --int_start;
            }
            j = int_start;
        }
        if (j < i) {
            std::string num_str = line.substr(j, i - j);
            char *endp = nullptr;
            double v = std::strtod(num_str.c_str(), &endp);
            if (endp != num_str.c_str() && v >= 0.0 && v <= 100.0) {
                pct_out = static_cast<int>(std::clamp(std::lround(v), 0L, 100L));
                return true;
            }
        }
    }
    return false;
}

inline bool is_progress_bar_redraw(const std::string &line) {
    if (line.empty()) return false;
    if (line.find("% Total") != std::string::npos || line.find("Dload  Upload") != std::string::npos) {
        return true;
    }
    int bar_chars = 0;
    bool only_bar_tokens = true;
    for (unsigned char c : line) {
        if (c == '#' || c == '=' || c == '-' || c == 'O') ++bar_chars;
        if (!(std::isdigit(c) || c == '#' || c == '=' || c == '-' || c == 'O' ||
              c == ' ' || c == '\t' || c == '.' || c == '%')) {
            only_bar_tokens = false;
            break;
        }
    }
    return only_bar_tokens && bar_chars >= 2;
}

inline bool is_supported_native_app_id(const std::string &app_id) {
    return app_id == "chrome" || app_id == "heroic" || app_id == "protonup" || app_id == "gravitymark" ||
           app_id == "libreoffice" || app_id == "printing" || app_id == "vscode" || app_id == "github-desktop" ||
           app_id == "docker" || app_id == "nodejs" || app_id == "python" || app_id == "ollama" ||
           app_id == "vllm" || app_id == "clash-verge";
}
inline std::string select_ollama_pacman_pkg(bool has_nvidia, bool has_amd) {
    if (has_nvidia) return "ollama-cuda";
    if (has_amd) return "ollama-rocm";
    return "ollama";
}

inline bool is_valid_store_service_unit(const std::string &unit) {
    return unit == "ollama" || unit == "vllm" || unit == "docker" || unit == "cups";
}

inline bool is_user_systemd_service_unit(const std::string &unit) {
    return unit == "vllm";
}

inline bool is_valid_https_url(const std::string &url) {
    if (url.rfind("https://", 0) != 0 || url.size() <= 8 || url.size() > 256) return false;
    for (char ch : url) {
        unsigned char c = static_cast<unsigned char>(ch);
        if (c <= 0x20 || ch == '"' || ch == '\'' || ch == '<' || ch == '>' || ch == '\\') {
            return false;
        }
    }
    return true;
}
