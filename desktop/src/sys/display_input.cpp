#include "system_control.hpp"
#include "sys_internal.hpp"
#include "ai/json_util.hpp"
#include "common.hpp"
#include "native_shell.hpp"
#include "theme_manager.hpp"
#include "ime/control.hpp"

#include <sys/stat.h>
#include <unistd.h>

#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <sstream>
#include <string_view>
#include <thread>
#include <vector>

namespace fs = std::filesystem;

namespace {

void ime_feedback(AppState *state, bool ok, const std::string &message) {
    if (state && state->settings_view) eval_js(state->settings_view,
        "window.__spinelImeFeedback?.(" + std::string(ok ? "true" : "false") + ",\"" + json_escape(message) + "\");");
}

bool is_valid_output_name(const std::string &s) {
    if (s.empty() || s.size() > 32) return false;
    for (char ch : s) {
        unsigned char c = static_cast<unsigned char>(ch);
        if (!std::isalnum(c) && c != '-' && c != '_') return false;
    }
    return true;
}

bool is_valid_mode_str(const std::string &s) {
    if (s.empty() || s.size() > 32) return false;
    for (char ch : s) {
        unsigned char c = static_cast<unsigned char>(ch);
        if (!std::isdigit(c) && c != 'x' && c != '@' && c != '.' && c != 'H' && c != 'z') {
            return false;
        }
    }
    return true;
}

bool is_valid_scale_str(const std::string &s) {
    if (s.empty() || s.size() > 8) return false;
    for (char ch : s) {
        unsigned char c = static_cast<unsigned char>(ch);
        if (!std::isdigit(c) && c != '.') return false;
    }
    return true;
}

bool is_test_isolated() {
    const char *v = std::getenv("SPINEL_TEST_ISOLATED");
    return v && *v == '1';
}

void ensure_chromium_ime_flags() {
    std::error_code ec;
    fs::path cfg_dir = fs::path(home_dir()) / ".config";
    fs::create_directories(cfg_dir, ec);
    const char *flag_files[] = {
        "chromium-flags.conf",
        "chrome-flags.conf",
        "code-flags.conf",
        "electron-flags.conf",
    };
    for (const char *name : flag_files) {
        fs::path flags = cfg_dir / name;
        if (!fs::exists(flags, ec)) {
            std::ofstream ofs(flags, std::ios::trunc);
            if (ofs.is_open()) {
                ofs << "--ozone-platform=wayland\n"
                    << "--enable-wayland-ime\n"
                    << "--wayland-text-input-version=3\n";
            }
        }
    }
}

bool is_valid_labwc_key(const std::string &k) {
    if (k.empty() || k.size() > 40) return false;
    for (char ch : k) {
        unsigned char c = static_cast<unsigned char>(ch);
        if (!std::isalnum(c) && c != '-' && c != '_') return false;
    }
    return true;
}

fs::path shortcuts_conf_path() {
    return sys_internal::config_dir() / "shortcuts.conf";
}

fs::path resolve_display_cfg_dir(const std::string &override_dir) {
    return override_dir.empty() ? sys_internal::config_dir() : fs::path(override_dir);
}

bool write_text_file_atomic(const fs::path &path, const std::string &content, mode_t mode = 0) {
    std::error_code ec;
    if (path.has_parent_path()) {
        fs::create_directories(path.parent_path(), ec);
    }
    fs::path tmp = path;
    tmp += ".tmp." + std::to_string(static_cast<long long>(::getpid()));
    if (!write_text_file(tmp.string(), content)) {
        return false;
    }
    if (mode != 0 && ::chmod(tmp.c_str(), mode) != 0) {
        fs::remove(tmp, ec);
        return false;
    }
    fs::rename(tmp, path, ec);
    if (ec) {
        fs::remove(tmp, ec);
        return false;
    }
    return true;
}

bool parse_positive_int(const std::string &s, int &out) {
    if (s.empty() || s.size() > 6) return false;
    int val = 0;
    for (char ch : s) {
        if (!std::isdigit(static_cast<unsigned char>(ch))) return false;
        val = val * 10 + (ch - '0');
    }
    if (val <= 0) return false;
    out = val;
    return true;
}

bool parse_positive_double(const std::string &s, double &out) {
    if (s.empty()) return false;
    char *endp = nullptr;
    double val = std::strtod(s.c_str(), &endp);
    if (endp != s.c_str() + s.size() || !std::isfinite(val) || val <= 0.0) return false;
    out = val;
    return true;
}

bool parse_mode_spec(const std::string &mode, int &w_out, int &h_out, bool &has_hz_out, double &hz_out) {
    const auto x_pos = mode.find('x');
    if (x_pos == std::string::npos || x_pos == 0) return false;
    if (!parse_positive_int(mode.substr(0, x_pos), w_out)) return false;

    const auto at_pos = mode.find('@', x_pos + 1);
    if (at_pos == std::string::npos) {
        if (!parse_positive_int(mode.substr(x_pos + 1), h_out)) return false;
        has_hz_out = false;
        hz_out = 0.0;
        return true;
    }
    if (!parse_positive_int(mode.substr(x_pos + 1, at_pos - (x_pos + 1)), h_out)) return false;

    std::string hz_str = mode.substr(at_pos + 1);
    if (hz_str.size() >= 2) {
        char a = static_cast<char>(std::tolower(static_cast<unsigned char>(hz_str[hz_str.size() - 2])));
        char b = static_cast<char>(std::tolower(static_cast<unsigned char>(hz_str[hz_str.size() - 1])));
        if (a == 'h' && b == 'z') {
            hz_str.resize(hz_str.size() - 2);
        }
    }
    if (!parse_positive_double(hz_str, hz_out)) return false;
    has_hz_out = true;
    return true;
}

bool parse_scale_value(const std::string &scale, double &out) {
    return is_valid_scale_str(scale) && parse_positive_double(scale, out) && out <= 16.0;
}

bool is_valid_saved_display_config(const SavedDisplayConfig &cfg) {
    if (!is_valid_output_name(cfg.output) || !is_valid_mode_str(cfg.mode)) return false;
    int w = 0;
    int h = 0;
    bool has_hz = false;
    double hz = 0.0;
    double sc = 1.0;
    return parse_mode_spec(cfg.mode, w, h, has_hz, hz) && parse_scale_value(cfg.scale, sc);
}

void upsert_saved_display(std::vector<SavedDisplayConfig> &list, const SavedDisplayConfig &item) {
    for (auto &existing : list) {
        if (existing.output == item.output) {
            existing = item;
            return;
        }
    }
    list.push_back(item);
}

std::vector<std::string> tokenize_shell_command(const std::string &line) {
    std::vector<std::string> tokens;
    std::string cur;
    bool in_token = false;
    char quote = '\0';
    for (size_t i = 0; i < line.size(); ++i) {
        char ch = line[i];
        if (quote != '\0') {
            if (ch == quote) {
                quote = '\0';
            } else {
                cur.push_back(ch);
            }
            continue;
        }
        if (ch == '|' || ch == ';' || ch == '#') {
            break;
        }
        if (ch == '\'' || ch == '"') {
            quote = ch;
            in_token = true;
            continue;
        }
        if (std::isspace(static_cast<unsigned char>(ch))) {
            if (in_token) {
                tokens.push_back(std::move(cur));
                cur.clear();
                in_token = false;
            }
            continue;
        }
        cur.push_back(ch);
        in_token = true;
    }
    if (in_token) {
        tokens.push_back(std::move(cur));
    }
    return tokens;
}

std::vector<SavedDisplayConfig> parse_legacy_display_sh(const fs::path &script_path) {
    std::vector<SavedDisplayConfig> result;
    std::ifstream ifs(script_path);
    if (!ifs.is_open()) return result;

    std::ostringstream ss;
    ss << ifs.rdbuf();
    for (const auto &raw_line : split_lines(ss.str())) {
        std::string line = trim_copy(raw_line);
        if (line.empty() || line[0] == '#') continue;
        auto tokens = tokenize_shell_command(line);
        if (tokens.empty()) continue;
        if (tokens[0] != "wlr-randr" && fs::path(tokens[0]).filename() != "wlr-randr") continue;

        SavedDisplayConfig cfg;
        for (size_t i = 1; i + 1 < tokens.size(); ++i) {
            if (tokens[i] == "--output") cfg.output = tokens[++i];
            else if (tokens[i] == "--mode") cfg.mode = tokens[++i];
            else if (tokens[i] == "--scale") cfg.scale = tokens[++i];
        }
        if (cfg.scale.empty()) cfg.scale = "1";
        if (is_valid_saved_display_config(cfg)) {
            upsert_saved_display(result, cfg);
        }
    }
    return result;
}

}  // namespace

std::vector<SavedDisplayConfig> load_saved_display_configs(const std::string &config_dir_override) {
    const fs::path dir = resolve_display_cfg_dir(config_dir_override);
    const fs::path conf_path = dir / "display.conf";
    std::error_code ec;
    if (!fs::exists(conf_path, ec)) {
        return parse_legacy_display_sh(dir / "display.sh");
    }

    std::vector<SavedDisplayConfig> result;
    std::ifstream ifs(conf_path);
    if (!ifs.is_open()) return result;
    std::ostringstream ss;
    ss << ifs.rdbuf();
    for (const auto &raw_line : split_lines(ss.str())) {
        std::string line = trim_copy(raw_line);
        if (line.empty() || line[0] == '#') continue;

        SavedDisplayConfig cfg;
        const auto tab1 = line.find('\t');
        if (tab1 != std::string::npos) {
            cfg.output = trim_copy(line.substr(0, tab1));
            const auto tab2 = line.find('\t', tab1 + 1);
            if (tab2 != std::string::npos) {
                cfg.mode = trim_copy(line.substr(tab1 + 1, tab2 - (tab1 + 1)));
                cfg.scale = trim_copy(line.substr(tab2 + 1));
            } else {
                cfg.mode = trim_copy(line.substr(tab1 + 1));
            }
        } else {
            std::istringstream iss(line);
            iss >> cfg.output >> cfg.mode >> cfg.scale;
        }
        if (cfg.scale.empty()) cfg.scale = "1";
        if (is_valid_saved_display_config(cfg)) {
            upsert_saved_display(result, cfg);
        }
    }
    return result;
}

bool save_display_config(const SavedDisplayConfig &cfg, const std::string &config_dir_override) {
    SavedDisplayConfig clean = cfg;
    clean.output = trim_copy(clean.output);
    clean.mode = trim_copy(clean.mode);
    clean.scale = trim_copy(clean.scale);
    if (clean.scale.empty()) clean.scale = "1";
    if (!is_valid_saved_display_config(clean)) return false;

    const fs::path dir = resolve_display_cfg_dir(config_dir_override);
    auto all = load_saved_display_configs(config_dir_override);
    upsert_saved_display(all, clean);

    std::ostringstream conf_ss;
    conf_ss << "# SpinelOS display configuration (output<TAB>mode<TAB>scale)\n";
    std::ostringstream sh_ss;
    sh_ss << "#!/usr/bin/env bash\n";
    for (const auto &item : all) {
        conf_ss << item.output << '\t' << item.mode << '\t' << item.scale << '\n';
        sh_ss << "wlr-randr --output \"" << item.output
              << "\" --mode \"" << item.mode
              << "\" --scale \"" << item.scale << "\" || true\n";
    }

    const bool ok_conf = write_text_file_atomic(dir / "display.conf", conf_ss.str());
    const bool ok_sh = write_text_file_atomic(dir / "display.sh", sh_ss.str(), 0755);
    return ok_conf && ok_sh;
}

std::vector<SavedDisplayConfig> plan_display_restore(const std::string &wlr_randr_json,
                                                     const std::vector<SavedDisplayConfig> &saved) {
    std::vector<SavedDisplayConfig> actions;
    if (saved.empty() || wlr_randr_json.empty()) return actions;

    struct ModeInfo {
        int width = 0;
        int height = 0;
        double refresh = 0.0;
        bool current = false;
    };
    struct OutputInfo {
        bool enabled = true;
        double scale = 1.0;
        std::vector<ModeInfo> modes;
    };

    std::map<std::string, OutputInfo> outputs;
    spinel::ai::json_parse_array_str(wlr_randr_json, [&](const std::string &elem) {
        std::string name;
        OutputInfo info;
        std::string modes_raw;
        if (!spinel::ai::json_parse_object_str(elem, [&](const std::string &k, const std::string &v, const std::string &raw) {
                if (k == "name") name = v;
                else if (k == "enabled") info.enabled = spinel::ai::json_scalar_bool(raw, true);
                else if (k == "scale") {
                    double s = 1.0;
                    if (parse_positive_double(v, s)) info.scale = s;
                } else if (k == "modes") {
                    modes_raw = raw;
                }
            })) {
            return;
        }
        if (name.empty()) return;
        if (!modes_raw.empty()) {
            spinel::ai::json_parse_array_str(modes_raw, [&](const std::string &m_elem) {
                ModeInfo m;
                if (!spinel::ai::json_parse_object_str(m_elem, [&](const std::string &mk, const std::string &mv, const std::string &mraw) {
                        if (mk == "width") m.width = static_cast<int>(spinel::ai::json_scalar_i64(mraw, 0));
                        else if (mk == "height") m.height = static_cast<int>(spinel::ai::json_scalar_i64(mraw, 0));
                        else if (mk == "refresh") {
                            double r = 0.0;
                            if (parse_positive_double(mv, r)) m.refresh = r;
                        } else if (mk == "current") {
                            m.current = spinel::ai::json_scalar_bool(mraw, false);
                        }
                    })) {
                    return;
                }
                if (m.width > 0 && m.height > 0) {
                    info.modes.push_back(m);
                }
            });
        }
        outputs[name] = std::move(info);
    });

    for (const auto &cfg : saved) {
        if (!is_valid_saved_display_config(cfg)) continue;
        auto it = outputs.find(cfg.output);
        if (it == outputs.end() || !it->second.enabled) continue;

        int target_w = 0;
        int target_h = 0;
        bool has_hz = false;
        double target_hz = 0.0;
        double target_scale = 1.0;
        if (!parse_mode_spec(cfg.mode, target_w, target_h, has_hz, target_hz) ||
            !parse_scale_value(cfg.scale, target_scale)) {
            continue;
        }

        const auto &out = it->second;
        bool mode_supported = false;
        bool current_matches = false;
        for (const auto &m : out.modes) {
            if (m.width != target_w || m.height != target_h) continue;
            if (!has_hz || std::fabs(m.refresh - target_hz) <= 0.15) {
                mode_supported = true;
            }
            if (m.current &&
                (!has_hz || std::fabs(m.refresh - target_hz) <= 0.05) &&
                std::fabs(out.scale - target_scale) <= 0.01) {
                current_matches = true;
            }
        }
        if (mode_supported && !current_matches) {
            actions.push_back(cfg);
        }
    }
    return actions;
}

DisplayRestoreResult restore_saved_display_modes(const std::string &config_dir_override) {
    DisplayRestoreResult res;
    if (config_dir_override.empty() && is_test_isolated()) return res;
    if (!has_executable("wlr-randr")) return res;

    const auto saved = load_saved_display_configs(config_dir_override);
    if (saved.empty()) return res;

    std::string json_out;
    int rc = 0;
    run_argv_capture({"wlr-randr", "--json"}, json_out, rc);
    json_out = trim_copy(json_out);
    if (rc != 0 || json_out.empty() || json_out.front() != '[') {
        res.failed = 1;
        return res;
    }

    const auto actions = plan_display_restore(json_out, saved);
    res.planned = static_cast<int>(actions.size());
    for (const auto &a : actions) {
        std::string cmd_out;
        int cmd_rc = 0;
        run_argv_capture({"wlr-randr", "--output", a.output, "--mode", a.mode, "--scale", a.scale}, cmd_out, cmd_rc);
        if (cmd_rc == 0) {
            res.applied++;
            append_app_log("[Display] Restored " + a.output + " -> " + a.mode + " scale " + a.scale);
        } else {
            res.failed++;
            append_app_log("[Display] Restore failed for " + a.output + ": " + trim_copy(cmd_out));
        }
    }
    return res;
}

void push_display_state(AppState *state) {
    if (!state) return;
    std::string out;
    int rc = 0;
    run_argv_capture({"wlr-randr", "--json"}, out, rc);
    if (rc != 0 || out.empty() || out.front() != '[') {
        out = "[]";
    }
    eval_js(state->settings_view, "window.__spinelDisplayState && window.__spinelDisplayState(" + out + ");");
}

void apply_display_mode(AppState *state, const std::string &payload) {
    if (!state) return;
    std::string output;
    std::string mode;
    std::string scale = "1";
    for (const auto &line : split_lines(payload)) {
        auto eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string k = line.substr(0, eq);
        std::string v = line.substr(eq + 1);
        if (k == "output") output = v;
        else if (k == "mode") mode = v;
        else if (k == "scale") scale = v;
    }

    if (!is_valid_output_name(output) || !is_valid_mode_str(mode) || !is_valid_scale_str(scale)) {
        eval_js(state->settings_view, "window.__spinelDisplayAction && window.__spinelDisplayAction(false, \"显示参数无效\");");
        return;
    }

    std::string out;
    int rc = 0;
    run_argv_capture({"wlr-randr", "--output", output, "--mode", mode, "--scale", scale}, out, rc);
    if (rc == 0) {
        save_display_config({output, mode, scale});
    }

    std::ostringstream js;
    js << "window.__spinelDisplayAction && window.__spinelDisplayAction("
       << (rc == 0 ? "true" : "false") << ",\""
       << json_escape(rc == 0 ? "显示设置已应用并保存" : out) << "\");";
    eval_js(state->settings_view, js.str());
    push_display_state(state);
}

void sync_input_theme(bool is_light) {
    const auto native = spinel::ime::query_native_input();
    if (!native.running || native.preferences.light == is_light) return;
    spinel::ime::PreferencePatch update; update.light = is_light;
    std::string error;
    if (!spinel::ime::set_native_input_preferences(update, error)) append_app_log("[IME] Cannot sync input theme: " + error);
}

void ensure_input_defaults(bool is_light) {
    ensure_chromium_ime_flags();
    if (!is_test_isolated() && !spinel::ime::query_native_input().running && has_executable("spinel-ime-session")) {
        spawn_argv_detached({"spinel-ime-session"});
        g_timeout_add(500, +[](gpointer light) -> gboolean {
            sync_input_theme(GPOINTER_TO_INT(light) != 0);
            return G_SOURCE_REMOVE;
        }, GINT_TO_POINTER(is_light));
    }
    sync_input_theme(is_light);
}

void sync_terminal_theme(bool is_light) {
    if (is_test_isolated()) return;
    if (!has_executable("gsettings")) return;
    std::string scheme = is_light ? "prefer-light" : "prefer-dark";
    std::string style = is_light ? "light" : "dark";
    std::string script =
        "gsettings set org.gnome.desktop.interface color-scheme '" + scheme + "' 2>/dev/null || true; "
        "gsettings set org.gnome.Ptyxis interface-style '" + style + "' 2>/dev/null || true";
    spawn_argv_detached({"sh", "-c", script});
}

void ensure_terminal_defaults(bool is_light) {
    sync_terminal_theme(is_light);
    if (!has_executable("ptyxis") || !has_executable("gsettings")) return;
    std::error_code ec;
    fs::path stamp = sys_internal::config_dir() / "ptyxis-v1.stamp";
    if (fs::exists(stamp, ec)) return;

    const char *script = R"SH(
if gsettings list-schemas 2>/dev/null | grep -qx 'org.gnome.Ptyxis.Shortcuts'; then
  CUR="$(gsettings get org.gnome.Ptyxis.Shortcuts new-tab 2>/dev/null || true)"
  case "$CUR" in
    \[*) gsettings set org.gnome.Ptyxis.Shortcuts new-tab "['<Control>t']" 2>/dev/null || true ;;
    *)   gsettings set org.gnome.Ptyxis.Shortcuts new-tab '<Control>t' 2>/dev/null || true ;;
  esac
  CUR_FONT="$(gsettings get org.gnome.Ptyxis font-name 2>/dev/null || true)"
  if [ -n "$CUR_FONT" ]; then
    gsettings set org.gnome.Ptyxis use-system-font false 2>/dev/null || true
    gsettings set org.gnome.Ptyxis font-name 'Noto Sans Mono CJK SC 11' 2>/dev/null || true
  fi
fi
)SH";
    spawn_argv_detached({"sh", "-c", script});
    write_text_file(stamp.string(), "ok\n");
}

ImeStatusSnapshot query_ime_status() {
    ImeStatusSnapshot snap;
    const auto native = spinel::ime::query_native_input();
    snap.native = true;
    snap.installed = native.present || has_executable("spinel-ime");
    snap.running = native.running; snap.active_zh = native.running && native.chinese;
    snap.page_size = static_cast<int>(native.preferences.page_size);
    snap.shift_switch = native.preferences.shift_switch;
    snap.fuzzy_pinyin = native.preferences.fuzzy_pinyin;
    snap.dictionary_entries = native.dictionary_entries;
    snap.personal_entries = native.personal_entries;
    return snap;
}

void set_ime_active_mode(AppState *state, bool chinese) {
    std::string error;
    if (!spinel::ime::set_native_input_mode(chinese, error))
        ime_feedback(state, false, "无法连接 Spinel 输入法，请重新启动输入法。");
    native_shell_sync_telemetry(state);
    if (state && state->settings_view) push_ime_state(state);
}

void toggle_ime_active_mode(AppState *state) {
    set_ime_active_mode(state, !query_ime_status().active_zh);
}

void push_ime_state(AppState *state) {
    if (!state || !state->settings_view) return;
    const auto snap = query_ime_status();
    const auto native = spinel::ime::query_native_input();
    const auto &voice = native.preferences.voice;
    std::ostringstream js;
    js << "window.__spinelImeState?.({backend:'spinel',installed:" << (snap.installed ? "true" : "false")
       << ",running:" << (snap.running ? "true" : "false") << ",active_zh:" << (snap.active_zh ? "true" : "false")
       << ",page_size:" << snap.page_size << ",shift_switch:" << (snap.shift_switch ? "true" : "false")
       << ",fuzzy_pinyin:" << (snap.fuzzy_pinyin ? "true" : "false")
       << ",dictionary_entries:" << snap.dictionary_entries
       << ",personal_entries:" << snap.personal_entries
       << ",voice_enabled:" << (voice.enabled ? "true" : "false")
       << ",voice_polish:" << (voice.polish ? "true" : "false")
       << ",voice_ready:" << (native.voice_ready ? "true" : "false")
       << ",voice_key:\"" << json_escape(voice.key) << "\",voice_provider:\"" << json_escape(voice.provider)
       << "\",voice_endpoint:\"" << json_escape(voice.endpoint) << "\",voice_model:\"" << json_escape(voice.model) << "\"});";
    eval_js(state->settings_view, js.str());
}

bool set_ime_preferences(AppState *state, const std::string &payload) {
    spinel::ime::PreferencePatch update;
    bool valid = true;
    for (const auto &line : split_lines(payload)) {
        if (line == "ime:preferences-set" || line.empty()) continue;
        const auto equal = line.find('=');
        if (equal == std::string::npos) { valid = false; break; }
        const auto key = line.substr(0, equal), value = line.substr(equal + 1);
        if (key == "page_size" && !update.page_size && value.size() == 1 && value[0] >= '3' && value[0] <= '9') update.page_size = value[0] - '0';
        else if (key == "shift_switch" && !update.shift_switch && (value == "true" || value == "false")) update.shift_switch = value == "true";
        else if (key == "fuzzy_pinyin" && !update.fuzzy_pinyin && (value == "true" || value == "false")) update.fuzzy_pinyin = value == "true";
        else if (key == "voice_enabled" && !update.voice_enabled && (value == "true" || value == "false")) update.voice_enabled = value == "true";
        else if (key == "voice_polish" && !update.voice_polish && (value == "true" || value == "false")) update.voice_polish = value == "true";
        else if (key == "voice_key" && !update.voice_key) update.voice_key = value;
        else if (key == "voice_provider" && !update.voice_provider) update.voice_provider = value;
        else if (key == "voice_endpoint" && !update.voice_endpoint) update.voice_endpoint = value;
        else if (key == "voice_model" && !update.voice_model) update.voice_model = value;
        else { valid = false; break; }
    }
    std::string error;
    const bool ok = valid && spinel::ime::set_native_input_preferences(update, error);
    ime_feedback(state, ok, ok ? "输入法设置已保存并生效。" : "无法保存输入法设置，请检查配置与输入服务。");
    if (state && state->settings_view) push_ime_state(state);
    return ok;
}

void restart_input_daemon(AppState *state) {
    if (!is_test_isolated()) spawn_argv_detached({"spinel-ime-session", "--restart"});
    ime_feedback(state, true, "正在重新启动 Spinel 输入法。");
}

ShortcutConfig load_shortcuts_config() {
    ShortcutConfig sc;
    std::ifstream ifs(shortcuts_conf_path());
    if (!ifs.is_open()) return sc;
    std::string line;
    while (std::getline(ifs, line)) {
        line = trim_copy(line);
        if (line.empty() || line[0] == '#') continue;
        auto eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string k = trim_copy(line.substr(0, eq));
        std::string v = trim_copy(line.substr(eq + 1));
        if (!is_valid_labwc_key(v)) continue;
        if (k == "screenshot_area") sc.screenshot_area = v;
        else if (k == "screenshot_full") sc.screenshot_full = v;
        else if (k == "lock_screen") sc.lock_screen = v;
        else if (k == "open_terminal") sc.open_terminal = v;
    }
    return sc;
}

bool write_labwc_rc(bool is_light, const ShortcutConfig &sc) {
    const std::string theme_name = is_light ? "SpinelLight" : "SpinelDark";
    std::ostringstream xml;
    xml << "<?xml version=\"1.0\"?>\n"
        << "<labwc_config>\n"
        << "  <core>\n"
        << "    <gap>0</gap>\n"
        << "    <adaptiveSync>yes</adaptiveSync>\n"
        << "    <reuseOutputMode>yes</reuseOutputMode>\n"
        << "  </core>\n\n"
        << "  <theme>\n"
        << "    <name>" << theme_name << "</name>\n"
        << "    <cornerRadius>12</cornerRadius>\n"
        << "    <dropShadows>yes</dropShadows>\n"
        << "    <titlebar>\n"
        << "      <layout>close,iconify,max:</layout>\n"
        << "    </titlebar>\n"
        << "  </theme>\n\n"
        << "  <desktops number=\"4\">\n"
        << "    <popupTime>450</popupTime>\n"
        << "    <prefix>工作区</prefix>\n"
        << "  </desktops>\n\n"
        << "  <snapping>\n"
        << "    <range inner=\"10\" outer=\"10\" />\n"
        << "    <topMaximize>yes</topMaximize>\n"
        << "  </snapping>\n\n"
        << "  <keyboard>\n"
        << "    <default />\n"
        << "    <keybind key=\"" << sc.open_terminal << "\">\n"
        << "      <action name=\"Execute\" command=\"spinel-terminal\" />\n"
        << "    </keybind>\n"
        << "    <keybind key=\"" << sc.screenshot_full << "\">\n"
        << "      <action name=\"Execute\" command=\"spinel-screenshot full\" />\n"
        << "    </keybind>\n"
        << "    <keybind key=\"" << sc.screenshot_area << "\">\n"
        << "      <action name=\"Execute\" command=\"spinel-screenshot area\" />\n"
        << "    </keybind>\n";
    if (sc.screenshot_area != "S-Print" && sc.screenshot_full != "S-Print") {
        xml << "    <keybind key=\"S-Print\">\n"
            << "      <action name=\"Execute\" command=\"spinel-screenshot area\" />\n"
            << "    </keybind>\n";
    }
    xml << "    <keybind key=\"C-S-5\">\n"
        << "      <action name=\"Execute\" command=\"spinel-record toggle area\" />\n"
        << "    </keybind>\n"
        << "    <keybind key=\"C-S-6\">\n"
        << "      <action name=\"Execute\" command=\"spinel-record toggle area --gif\" />\n"
        << "    </keybind>\n"
        << "    <keybind key=\"" << sc.lock_screen << "\">\n"
        << "      <action name=\"Execute\" command=\"spinel-lock\" />\n"
        << "    </keybind>\n"
        << "    <keybind key=\"A-space\">\n"
        << "      <action name=\"Execute\" command=\"spinel-shell --launcher\" />\n"
        << "    </keybind>\n"
        << "    <keybind key=\"W-v\">\n"
        << "      <action name=\"Execute\" command=\"spinel-shell --clipboard\" />\n"
        << "    </keybind>\n"
        << "    <keybind key=\"A-S-a\">\n"
        << "      <action name=\"Execute\" command=\"spinel-shell --quick-ai\" />\n"
        << "    </keybind>\n"
        << "    <keybind key=\"XF86AudioPlay\">\n"
        << "      <action name=\"Execute\" command=\"spinel-shell --media play-pause\" />\n"
        << "    </keybind>\n"
        << "    <keybind key=\"XF86AudioNext\">\n"
        << "      <action name=\"Execute\" command=\"spinel-shell --media next\" />\n"
        << "    </keybind>\n"
        << "    <keybind key=\"XF86AudioPrev\">\n"
        << "      <action name=\"Execute\" command=\"spinel-shell --media prev\" />\n"
        << "    </keybind>\n"
        << "    <keybind key=\"XF86AudioRaiseVolume\">\n"
        << "      <action name=\"Execute\" command=\"spinel-shell --osd volume-up\" />\n"
        << "    </keybind>\n"
        << "    <keybind key=\"XF86AudioLowerVolume\">\n"
        << "      <action name=\"Execute\" command=\"spinel-shell --osd volume-down\" />\n"
        << "    </keybind>\n"
        << "    <keybind key=\"XF86AudioMute\">\n"
        << "      <action name=\"Execute\" command=\"spinel-shell --osd mute\" />\n"
        << "    </keybind>\n"
        << "    <keybind key=\"XF86MonBrightnessUp\">\n"
        << "      <action name=\"Execute\" command=\"spinel-shell --osd bright-up\" />\n"
        << "    </keybind>\n"
        << "    <keybind key=\"XF86MonBrightnessDown\">\n"
        << "      <action name=\"Execute\" command=\"spinel-shell --osd bright-down\" />\n"
        << "    </keybind>\n"
        << "    <keybind key=\"A-Tab\">\n"
        << "      <action name=\"Execute\" command=\"spinel-shell --switcher next\" />\n"
        << "    </keybind>\n"
        << "    <keybind key=\"A-S-Tab\">\n"
        << "      <action name=\"Execute\" command=\"spinel-shell --switcher prev\" />\n"
        << "    </keybind>\n"
        << "    <keybind key=\"A-F4\">\n"
        << "      <action name=\"Close\" />\n"
        << "    </keybind>\n"
        << "    <keybind key=\"W-Left\">\n"
        << "      <action name=\"SnapToEdge\" direction=\"left\" />\n"
        << "    </keybind>\n"
        << "    <keybind key=\"W-Right\">\n"
        << "      <action name=\"SnapToEdge\" direction=\"right\" />\n"
        << "    </keybind>\n"
        << "    <keybind key=\"W-Up\">\n"
        << "      <action name=\"ToggleMaximize\" />\n"
        << "    </keybind>\n"
        << "    <keybind key=\"W-Down\">\n"
        << "      <action name=\"Iconify\" />\n"
        << "    </keybind>\n"
        << "    <keybind key=\"C-A-Left\">\n"
        << "      <action name=\"GoToDesktop\" to=\"left\" wrap=\"yes\" />\n"
        << "    </keybind>\n"
        << "    <keybind key=\"C-A-Right\">\n"
        << "      <action name=\"GoToDesktop\" to=\"right\" wrap=\"yes\" />\n"
        << "    </keybind>\n"
        << "    <keybind key=\"W-S-Left\">\n"
        << "      <action name=\"SendToDesktop\" to=\"left\" wrap=\"yes\" follow=\"yes\" />\n"
        << "    </keybind>\n"
        << "    <keybind key=\"W-S-Right\">\n"
        << "      <action name=\"SendToDesktop\" to=\"right\" wrap=\"yes\" follow=\"yes\" />\n"
        << "    </keybind>\n"
        << "    <keybind key=\"W-1\">\n"
        << "      <action name=\"GoToDesktop\" to=\"1\" />\n"
        << "    </keybind>\n"
        << "    <keybind key=\"W-2\">\n"
        << "      <action name=\"GoToDesktop\" to=\"2\" />\n"
        << "    </keybind>\n"
        << "    <keybind key=\"W-3\">\n"
        << "      <action name=\"GoToDesktop\" to=\"3\" />\n"
        << "    </keybind>\n"
        << "    <keybind key=\"W-4\">\n"
        << "      <action name=\"GoToDesktop\" to=\"4\" />\n"
        << "    </keybind>\n"
        << "    <keybind key=\"W-S-1\">\n"
        << "      <action name=\"SendToDesktop\" to=\"1\" follow=\"yes\" />\n"
        << "    </keybind>\n"
        << "    <keybind key=\"W-S-2\">\n"
        << "      <action name=\"SendToDesktop\" to=\"2\" follow=\"yes\" />\n"
        << "    </keybind>\n"
        << "    <keybind key=\"W-S-3\">\n"
        << "      <action name=\"SendToDesktop\" to=\"3\" follow=\"yes\" />\n"
        << "    </keybind>\n"
        << "    <keybind key=\"W-S-4\">\n"
        << "      <action name=\"SendToDesktop\" to=\"4\" follow=\"yes\" />\n"
        << "    </keybind>\n"
        << "  </keyboard>\n\n"
        << "  <mouse>\n"
        << "    <default />\n"
        << "  </mouse>\n"
        << "</labwc_config>\n";

    std::string desired = xml.str();
    fs::path user_rc = fs::path(home_dir()) / ".config/labwc/rc.xml";
    std::error_code ec;
    if (fs::exists(user_rc, ec)) {
        std::string existing;
        if (read_file_noexcept(user_rc, existing, 1024 * 1024) && existing == desired) return true;
    }
    if (write_text_file(user_rc.string(), desired)) {
        if (!is_test_isolated()) {
            spawn_argv_detached({"pkill", "-HUP", "-x", "labwc"});
        }
        return true;
    }
    return false;
}

void push_shortcuts_config(AppState *state) {
    if (!state || !state->settings_view) return;
    ShortcutConfig sc = load_shortcuts_config();
    std::ostringstream js;
    js << "window.__spinelShortcutsData && window.__spinelShortcutsData({"
       << "\"screenshot_area\":\"" << json_escape(sc.screenshot_area) << "\","
       << "\"screenshot_full\":\"" << json_escape(sc.screenshot_full) << "\","
       << "\"lock_screen\":\"" << json_escape(sc.lock_screen) << "\","
       << "\"open_terminal\":\"" << json_escape(sc.open_terminal) << "\""
       << "});";
    eval_js(state->settings_view, js.str());
}

void update_shortcuts_config(AppState *state, const std::string &payload) {
    ShortcutConfig sc = load_shortcuts_config();
    for (const auto &line : split_lines(payload)) {
        auto eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string k = trim_copy(line.substr(0, eq));
        std::string v = trim_copy(line.substr(eq + 1));
        if (!is_valid_labwc_key(v)) continue;
        if (k == "screenshot_area") sc.screenshot_area = v;
        else if (k == "screenshot_full") sc.screenshot_full = v;
        else if (k == "lock_screen") sc.lock_screen = v;
        else if (k == "open_terminal") sc.open_terminal = v;
    }

    std::ostringstream oss;
    oss << "screenshot_area=" << sc.screenshot_area << "\n"
        << "screenshot_full=" << sc.screenshot_full << "\n"
        << "lock_screen=" << sc.lock_screen << "\n"
        << "open_terminal=" << sc.open_terminal << "\n";
    bool ok = write_text_file(shortcuts_conf_path().string(), oss.str()) &&
              write_labwc_rc(get_active_theme().is_light, sc);

    append_app_log(std::string("[Shortcuts] 更新全局快捷键 (区域截图=") + sc.screenshot_area +
                   ", 全屏截图=" + sc.screenshot_full + ", 锁屏=" + sc.lock_screen + ", 终端=" + sc.open_terminal + ")");
    push_shortcuts_config(state);
    if (state && state->settings_view) {
        eval_js(state->settings_view,
                std::string("window.__spinelShortcutsFeedback && window.__spinelShortcutsFeedback(") +
                    (ok ? "true" : "false") + ",\"" +
                    (ok ? "快捷键已保存并实时重载到桌面合成器 (labwc)！" : "保存快捷键配置失败。") + "\");");
    }
}

void reset_shortcuts_config(AppState *state) {
    ShortcutConfig def;
    std::ostringstream oss;
    oss << "screenshot_area=" << def.screenshot_area << "\n"
        << "screenshot_full=" << def.screenshot_full << "\n"
        << "lock_screen=" << def.lock_screen << "\n"
        << "open_terminal=" << def.open_terminal << "\n";
    write_text_file(shortcuts_conf_path().string(), oss.str());
    write_labwc_rc(get_active_theme().is_light, def);
    append_app_log("[Shortcuts] 已恢复默认系统快捷键");
    push_shortcuts_config(state);
    if (state && state->settings_view) {
        eval_js(state->settings_view,
                "window.__spinelShortcutsFeedback && window.__spinelShortcutsFeedback(true, \"已恢复默认快捷键并立即生效！\");");
    }
}

/* ---------------- Dock Mode Configuration ---------------- */

bool is_valid_dock_mode(const std::string &mode) {
    return mode == "magnify" || mode == "fixed" || mode == "autohide";
}

DockConfig load_dock_config() {
    DockConfig cfg;
    fs::path p = fs::path(home_dir()) / ".config/spinelos/dock.conf";
    std::ifstream ifs(p);
    if (!ifs.is_open()) return cfg;
    std::string line;
    while (std::getline(ifs, line)) {
        auto eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string k = trim_copy(line.substr(0, eq));
        std::string v = trim_copy(line.substr(eq + 1));
        if (k == "mode" && is_valid_dock_mode(v)) {
            cfg.mode = v;
        }
    }
    return cfg;
}

bool save_dock_config(const DockConfig &cfg) {
    if (!is_valid_dock_mode(cfg.mode)) return false;
    fs::path p = fs::path(home_dir()) / ".config/spinelos/dock.conf";
    std::error_code ec;
    fs::create_directories(p.parent_path(), ec);
    return write_text_file(p.string(), "mode=" + cfg.mode + "\n");
}

void push_dock_config(AppState *state) {
    if (!state || !state->settings_view) return;
    DockConfig cfg = load_dock_config();
    std::ostringstream js;
    js << "window.__spinelDockConfig && window.__spinelDockConfig({"
       << "\"mode\":\"" << json_escape(cfg.mode) << "\""
       << "});";
    eval_js(state->settings_view, js.str());
}

void set_dock_mode(AppState *state, const std::string &mode_raw) {
    std::string mode = trim_copy(mode_raw);
    if (!is_valid_dock_mode(mode)) {
        mode = "magnify";
    }
    DockConfig cfg;
    cfg.mode = mode;
    save_dock_config(cfg);
    append_app_log("[Dock] 切换 Dock 栏显示模式为: " + mode);
    push_dock_config(state);
    native_shell_sync_dock(state);
}
