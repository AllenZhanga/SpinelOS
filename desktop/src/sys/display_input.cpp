#include "system_control.hpp"
#include "sys_internal.hpp"
#include "common.hpp"
#include "native_shell.hpp"
#include "theme_manager.hpp"
#include "ime/control.hpp"

#include <sys/stat.h>

#include <chrono>
#include <filesystem>
#include <fstream>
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

}  // namespace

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
        fs::path script_path = sys_internal::config_dir() / "display.sh";
        std::string sh_body = "#!/usr/bin/env bash\nwlr-randr --output \"" + output +
                              "\" --mode \"" + mode + "\" --scale \"" + scale + "\"\n";
        write_text_file(script_path.string(), sh_body);
        chmod(script_path.c_str(), 0755);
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
       << ",voice_enabled:" << (voice.enabled ? "true" : "false") << ",voice_ready:" << (native.voice_ready ? "true" : "false")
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
    xml << "    <keybind key=\"" << sc.lock_screen << "\">\n"
        << "      <action name=\"Execute\" command=\"spinel-lock\" />\n"
        << "    </keybind>\n"
        << "    <keybind key=\"A-space\">\n"
        << "      <action name=\"Execute\" command=\"spinel-shell --launcher\" />\n"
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
        std::ifstream cur_ifs(user_rc);
        if (cur_ifs.is_open()) {
            std::string existing((std::istreambuf_iterator<char>(cur_ifs)), std::istreambuf_iterator<char>());
            if (existing == desired) return true;
        }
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
