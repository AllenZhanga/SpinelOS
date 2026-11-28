#include "system_control.hpp"
#include "sys_internal.hpp"
#include "common.hpp"
#include "native_shell.hpp"
#include "theme_manager.hpp"
#include "ime/control.hpp"

#include <sys/stat.h>
#include <yaml-cpp/yaml.h>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string_view>
#include <thread>
#include <vector>

namespace fs = std::filesystem;

namespace {

bool native_input_selected(const spinel::ime::ControlState &status) {
    return status.present || g_strcmp0(g_getenv("SPINEL_INPUT_BACKEND"), "spinel") == 0;
}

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

bool hide_fcitx5_gnome_diagnosis() {
    constexpr const char *group = "HiddenNotifications";
    constexpr const char *tip = "wayland-diagnose-gnome";
    const fs::path path = fs::path(g_get_user_config_dir()) / "fcitx5/conf/notifications.conf";
    g_autoptr(GKeyFile) config = g_key_file_new();
    g_autoptr(GError) error = nullptr;
    auto flags = static_cast<GKeyFileFlags>(G_KEY_FILE_KEEP_COMMENTS | G_KEY_FILE_KEEP_TRANSLATIONS);
    if (!g_key_file_load_from_file(config, path.c_str(), flags, &error) &&
        !g_error_matches(error, G_FILE_ERROR, G_FILE_ERROR_NOENT)) return false;

    g_auto(GStrv) keys = g_key_file_get_keys(config, group, nullptr, nullptr);
    for (char **key = keys; key && *key; ++key) {
        g_autofree char *value = g_key_file_get_string(config, group, *key, nullptr);
        if (g_strcmp0(value, tip) == 0) return false;
    }
    std::size_t index = 0;
    while (g_key_file_has_key(config, group, std::to_string(index).c_str(), nullptr)) ++index;
    g_key_file_set_string(config, group, std::to_string(index).c_str(), tip);

    std::error_code ec;
    fs::create_directories(path.parent_path(), ec);
    return !ec && g_key_file_save_to_file(config, path.c_str(), nullptr);
}

struct ImePrefs {
    bool traditional = false;
    bool shift_switch = true;
    int page_size = 7;
    std::string dictionary = "auto";
};

fs::path ime_prefs_path() {
    return sys_internal::config_dir() / "ime.conf";
}

ImePrefs load_ime_prefs() {
    ImePrefs p;
    std::ifstream ifs(ime_prefs_path());
    if (!ifs.is_open()) return p;
    std::string line;
    while (std::getline(ifs, line)) {
        line = trim_copy(line);
        if (line.empty() || line[0] == '#') continue;
        auto eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string k = trim_copy(line.substr(0, eq));
        std::string v = trim_copy(line.substr(eq + 1));
        if (k == "traditional") {
            p.traditional = (v == "1" || v == "true" || v == "yes");
        } else if (k == "shift_switch") p.shift_switch = (v != "false" && v != "0");
        else if (k == "page_size" && v.size() == 1 && v[0] >= '3' && v[0] <= '9') p.page_size = v[0] - '0';
        else if (k == "dictionary" && (v == "builtin" || v == "ice")) p.dictionary = v;
    }
    return p;
}

bool save_ime_prefs(const ImePrefs &p) {
    std::error_code ec;
    fs::create_directories(ime_prefs_path().parent_path(), ec);
    return write_text_file(ime_prefs_path().string(),
                           std::string("traditional=") + (p.traditional ? "true\n" : "false\n") +
                           "shift_switch=" + (p.shift_switch ? "true\n" : "false\n") +
                           "page_size=" + std::to_string(p.page_size) + "\n" +
                           "dictionary=" + p.dictionary + "\n");
}

struct ImeConfigBackup {
    fs::path path;
    bool existed = false;
    std::string content;
};

bool backup_ime_configs(std::vector<ImeConfigBackup> &backups) {
    const fs::path rime = fs::path(home_dir()) / ".local/share/fcitx5/rime";
    const std::vector<fs::path> paths = {
        ime_prefs_path(), fs::path(home_dir()) / ".config/fcitx5/config",
        rime / "default.custom.yaml", rime / "rime_ice.custom.yaml", rime / "luna_pinyin_simp.custom.yaml"
    };
    for (const auto &path : paths) {
        std::error_code ec;
        ImeConfigBackup backup{path, fs::exists(path, ec), {}};
        if (ec) return false;
        if (backup.existed) {
            if (!fs::is_regular_file(path, ec) || ec) return false;
            std::ifstream input(path, std::ios::binary);
            if (!input) return false;
            backup.content.assign(std::istreambuf_iterator<char>(input), {});
            if (input.bad()) return false;
        }
        backups.push_back(std::move(backup));
    }
    return true;
}

void restore_ime_configs(const std::vector<ImeConfigBackup> &backups) {
    for (const auto &backup : backups) {
        if (backup.existed) {
            std::ifstream current(backup.path, std::ios::binary);
            if (current && std::string(std::istreambuf_iterator<char>(current), {}) == backup.content) continue;
            if (!write_text_file(backup.path.string(), backup.content)) {
                append_app_log("[IME] 无法恢复配置: " + backup.path.string());
            }
        } else {
            std::error_code ec;
            fs::remove(backup.path, ec);
            if (ec) append_app_log("[IME] 无法移除未完成的配置: " + backup.path.string());
        }
    }
}

void write_fcitx5_classicui(bool is_light, bool force_overwrite) {
    fs::path conf_dir = fs::path(home_dir()) / ".config/fcitx5/conf";
    std::error_code ec;
    fs::create_directories(conf_dir, ec);
    fs::path cui = conf_dir / "classicui.conf";
    std::string theme_name = is_light ? "SpinelLight" : "SpinelDark";
    if (!fs::exists(cui, ec) || force_overwrite) {
        std::ostringstream out;
        out << "Vertical Candidate List=False\n"
            << "PerScreenDPI=True\n"
            << "EnableFractionalScale=True\n"
            << "WheelForPaging=True\n"
            << "PreferTextIcon=False\n"
            << "Font=\"Noto Sans CJK SC 12\"\n"
            << "Theme=" << theme_name << "\n"
            << "DarkTheme=SpinelDark\n"
            << "UseDarkTheme=False\n";
        write_text_file(cui.string(), out.str());
        return;
    }
    std::ifstream ifs(cui);
    if (!ifs.is_open()) return;
    std::ostringstream out;
    std::string line;
    bool replaced_theme = false;
    bool replaced_dark_theme = false;
    bool replaced_use_dark = false;
    bool replaced_font = false;
    bool has_frac = false;
    bool has_wheel = false;
    while (std::getline(ifs, line)) {
        if (line.rfind("Theme=", 0) == 0) {
            out << "Theme=" << theme_name << "\n";
            replaced_theme = true;
        } else if (line.rfind("DarkTheme=", 0) == 0) {
            out << "DarkTheme=SpinelDark\n";
            replaced_dark_theme = true;
        } else if (line.rfind("UseDarkTheme=", 0) == 0) {
            out << "UseDarkTheme=False\n";
            replaced_use_dark = true;
        } else if (line == "Font=\"Noto Sans CJK SC 11\"") {
            out << "Font=\"Noto Sans CJK SC 12\"\n";
            replaced_font = true;
        } else {
            if (line.rfind("EnableFractionalScale=", 0) == 0) has_frac = true;
            if (line.rfind("WheelForPaging=", 0) == 0) has_wheel = true;
            out << line << "\n";
        }
    }
    ifs.close();
    if (!replaced_theme) out << "Theme=" << theme_name << "\n";
    if (!replaced_dark_theme) out << "DarkTheme=SpinelDark\n";
    if (!replaced_use_dark) out << "UseDarkTheme=False\n";
    if (!replaced_font && out.str().find("Font=") == std::string::npos) {
        out << "Font=\"Noto Sans CJK SC 12\"\n";
    }
    if (!has_frac) out << "EnableFractionalScale=True\n";
    if (!has_wheel) out << "WheelForPaging=True\n";
    write_text_file(cui.string(), out.str());
}

bool is_test_isolated() {
    const char *v = std::getenv("SPINEL_TEST_ISOLATED");
    return v && *v == '1';
}

void reload_fcitx5_classicui_and_config(bool reload_config = true, bool reload_rime = false) {
    if (is_test_isolated()) return;
    std::string pg_out;
    int pg_rc = 1;
    if (!run_argv_capture({"pgrep", "-x", "fcitx5"}, pg_out, pg_rc) || pg_rc != 0) {
        return;
    }
    bool reloaded = false;
    g_autoptr(GDBusConnection) bus = g_bus_get_sync(G_BUS_TYPE_SESSION, nullptr, nullptr);
    if (bus) {
        g_autoptr(GVariant) r1 = g_dbus_connection_call_sync(
            bus, "org.fcitx.Fcitx5", "/controller", "org.fcitx.Fcitx.Controller1",
            "ReloadAddonConfig", g_variant_new("(s)", "classicui"), nullptr,
            G_DBUS_CALL_FLAGS_NO_AUTO_START, 500, nullptr, nullptr);
        reloaded = r1 != nullptr;
        if (reload_config) {
            g_autoptr(GVariant) r2 = g_dbus_connection_call_sync(
                bus, "org.fcitx.Fcitx5", "/controller", "org.fcitx.Fcitx.Controller1",
                "ReloadConfig", nullptr, nullptr,
                G_DBUS_CALL_FLAGS_NO_AUTO_START, 500, nullptr, nullptr);
            reloaded = reloaded && r2 != nullptr;
        }
        if (reload_rime) {
            g_autoptr(GVariant) r3 = g_dbus_connection_call_sync(
                bus, "org.fcitx.Fcitx5", "/controller", "org.fcitx.Fcitx.Controller1",
                "ReloadAddonConfig", g_variant_new("(s)", "rime"), nullptr,
                G_DBUS_CALL_FLAGS_NO_AUTO_START, 1000, nullptr, nullptr);
            reloaded = reloaded && r3 != nullptr;
        }
    }
    if (!reloaded && reload_config && has_executable("fcitx5-remote")) {
        spawn_argv_detached({"fcitx5-remote", "-r"});
    }
}

bool write_fcitx5_global_config(bool apply_preferences = false, bool update_shift = true,
                               bool *changed_out = nullptr) {
    fs::path cfg_path = fs::path(home_dir()) / ".config/fcitx5/config";
    std::error_code ec;
    fs::create_directories(cfg_path.parent_path(), ec);
    // Keep Simple: single global EN<->ZH switch layer (Ctrl+Space & tap Shift), shared state, zero OSD noise.
    std::ostringstream out;
    const ImePrefs prefs = load_ime_prefs();
    out << "[Hotkey]\n"
        << "EnumerateWithTriggerKeys=True\n"
        << "ConsumeRedundantActivateKeys=False\n"
        << "EnumerateSkipFirst=False\n"
        << "ModifierOnlyKeyTimeout=250\n\n"
        << "[Hotkey/TriggerKeys]\n"
        << "0=Control+space\n\n"
        << "[Hotkey/AltTriggerKeys]\n"
        << (prefs.shift_switch ? "0=Shift_L\n1=Shift_R\n\n" : "\n")
        << "[Hotkey/ActivateKeys]\n\n"
        << "[Hotkey/DeactivateKeys]\n\n"
        << "[Hotkey/EnumerateForwardKeys]\n\n"
        << "[Hotkey/EnumerateBackwardKeys]\n\n"
        << "[Hotkey/EnumerateGroupForwardKeys]\n\n"
        << "[Hotkey/EnumerateGroupBackwardKeys]\n\n"
        << "[Hotkey/PrevPage]\n"
        << "0=Up\n"
        << "1=comma\n"
        << "2=minus\n\n"
        << "[Hotkey/NextPage]\n"
        << "0=Down\n"
        << "1=period\n"
        << "2=equal\n\n"
        << "[Behavior]\n"
        << "ActiveByDefault=False\n"
        << "resetStateWhenFocusIn=No\n"
        << "ShareInputState=All\n"
        << "PreeditEnabledByDefault=True\n"
        << "ShowInputMethodInformation=False\n"
        << "showInputMethodInformationWhenFocusIn=False\n"
        << "CompactInputMethodInformation=True\n"
        << "ShowFirstInputMethodInformation=False\n"
        << "DefaultPageSize=" << prefs.page_size << "\n"
        << "PreloadInputMethod=True\n"
        << "AllowInputMethodForPassword=False\n"
        << "ShowPreeditForPassword=False\n";
    // Seed missing settings and preserve user-defined hotkeys and addon settings.
    g_autoptr(GKeyFile) defaults = g_key_file_new();
    g_key_file_load_from_data(defaults, out.str().c_str(), -1, G_KEY_FILE_NONE, nullptr);
    g_autoptr(GKeyFile) config = g_key_file_new();
    g_autoptr(GError) error = nullptr;
    if (!g_key_file_load_from_file(config, cfg_path.c_str(), G_KEY_FILE_KEEP_COMMENTS, &error) &&
        !g_error_matches(error, G_FILE_ERROR, G_FILE_ERROR_NOENT)) return false;
    g_auto(GStrv) groups = g_key_file_get_groups(defaults, nullptr);
    for (char **group = groups; group && *group; ++group) {
        // An existing empty group can intentionally disable a shortcut.
        if (g_key_file_has_group(config, *group) && std::string_view(*group).starts_with("Hotkey/")) continue;
        g_auto(GStrv) keys = g_key_file_get_keys(defaults, *group, nullptr, nullptr);
        if (!keys || !*keys) {
            g_key_file_set_string(config, *group, "0", "");
            g_key_file_remove_key(config, *group, "0", nullptr);
        }
        for (char **key = keys; key && *key; ++key) {
            if (g_key_file_has_key(config, *group, *key, nullptr)) continue;
            g_autofree char *value = g_key_file_get_value(defaults, *group, *key, nullptr);
            g_key_file_set_value(config, *group, *key, value);
        }
    }
    if (apply_preferences) {
        if (update_shift) {
            g_key_file_remove_group(config, "Hotkey/AltTriggerKeys", nullptr);
            g_key_file_set_string(config, "Hotkey/AltTriggerKeys", "0", prefs.shift_switch ? "Shift_L" : "");
            if (prefs.shift_switch) g_key_file_set_string(config, "Hotkey/AltTriggerKeys", "1", "Shift_R");
            else g_key_file_remove_key(config, "Hotkey/AltTriggerKeys", "0", nullptr);
        }
        g_key_file_set_integer(config, "Behavior", "DefaultPageSize", prefs.page_size);
    }
    g_autofree char *data = g_key_file_to_data(config, nullptr, nullptr);
    if (!data) return false;
    std::ifstream existing(cfg_path);
    if (existing && std::string(std::istreambuf_iterator<char>(existing), {}) == data) return true;
    const bool saved = write_text_file(cfg_path.string(), data);
    if (changed_out) *changed_out = saved;
    return saved;
}

bool write_fcitx5_rime_addon_conf() {
    fs::path conf_dir = fs::path(home_dir()) / ".config/fcitx5/conf";
    std::error_code ec;
    fs::create_directories(conf_dir, ec);
    // Commit raw ASCII preedit immediately when switching to English via Shift / Ctrl+Space.
    std::ostringstream out;
    out << "[Rime]\n"
        << "PreeditMode=Composing text\n"
        << "InputState=All\n"
        << "PreeditCursorPositionAtBeginning=False\n"
        << "SwitchInputMethodBehavior=Commit raw input\n";
    const fs::path path = conf_dir / "rime.conf";
    std::ifstream input(path);
    const std::string original{std::istreambuf_iterator<char>(input), {}};
    const std::string wrapped = "[Rime]\n" + original;
    g_autoptr(GKeyFile) config = g_key_file_new();
    if (!g_key_file_load_from_data(config, wrapped.c_str(), wrapped.size(), G_KEY_FILE_KEEP_COMMENTS, nullptr)) return false;
    g_autoptr(GKeyFile) defaults = g_key_file_new();
    g_key_file_load_from_data(defaults, out.str().c_str(), -1, G_KEY_FILE_NONE, nullptr);
    g_auto(GStrv) keys = g_key_file_get_keys(defaults, "Rime", nullptr, nullptr);
    for (char **key = keys; key && *key; ++key) {
        if (g_key_file_has_key(config, "Rime", *key, nullptr)) continue;
        g_autofree char *value = g_key_file_get_value(defaults, "Rime", *key, nullptr);
        g_key_file_set_value(config, "Rime", *key, value);
    }
    g_autofree char *serialized = g_key_file_to_data(config, nullptr, nullptr);
    if (!serialized) return false;
    const std::string result = std::string(serialized).substr(std::string("[Rime]\n").size());
    return result != original && write_text_file(path.string(), result);
}

void stop_fcitx5_sync() {
    if (is_test_isolated()) return;
    if (!has_executable("pkill")) return;
    std::string out;
    int rc = 0;
    run_argv_capture({"pkill", "-x", "fcitx5"}, out, rc);
    for (int i = 0; i < 15; ++i) {
        std::string pg_out;
        int pg_rc = 1;
        if (!run_argv_capture({"pgrep", "-x", "fcitx5"}, pg_out, pg_rc) || pg_rc != 0) {
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(40));
    }
}

void write_fcitx5_profile(const std::string &chinese_engine) {
    fs::path prof = fs::path(home_dir()) / ".config/fcitx5/profile";
    std::error_code ec;
    fs::create_directories(prof.parent_path(), ec);
    std::string engine = (chinese_engine == "rime") ? "rime" : "pinyin";
    std::ofstream ofs(prof, std::ios::trunc);
    if (ofs.is_open()) {
        ofs << "[Groups/0]\n"
            << "Name=Default\n"
            << "Default Layout=us\n"
            << "DefaultIM=" << engine << "\n\n"
            << "[Groups/0/Items/0]\n"
            << "Name=keyboard-us\n"
            << "Layout=\n\n"
            << "[Groups/0/Items/1]\n"
            << "Name=" << engine << "\n"
            << "Layout=\n\n"
            << "[GroupOrder]\n"
            << "0=Default\n";
    }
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

bool update_rime_patch(const fs::path &path, const YAML::Node &updates, bool &changed) {
    try {
        std::error_code ec;
        YAML::Node config = fs::exists(path, ec) ? YAML::LoadFile(path.string()) : YAML::Node(YAML::NodeType::Map);
        if (!config.IsMap() || (config["patch"] && !config["patch"].IsMap())) {
            append_app_log("[IME] 保留无法合并的 Rime 配置: " + path.string());
            return false;
        }
        YAML::Node patch = config["patch"];
        bool dirty = false;
        for (const auto &entry : updates) {
            const std::string key = entry.first.as<std::string>();
            if (patch[key] && YAML::Dump(patch[key]) == YAML::Dump(entry.second)) continue;
            patch[key] = entry.second;
            dirty = true;
        }
        if (!dirty) return true;
        if (!write_text_file(path.string(), YAML::Dump(config) + "\n")) return false;
        changed = true;
        return true;
    } catch (const YAML::Exception &error) {
        append_app_log("[IME] Rime 配置解析失败: " + path.string() + " (" + error.what() + ")");
        return false;
    }
}

bool write_rime_default_custom(bool prefer_rime_ice, bool traditional = false, bool *changed_out = nullptr) {
    const ImePrefs prefs = load_ime_prefs();
    prefer_rime_ice = prefer_rime_ice && prefs.dictionary != "builtin";
    fs::path rime_dir = fs::path(home_dir()) / ".local/share/fcitx5/rime";
    std::error_code ec;
    fs::create_directories(rime_dir, ec);
    fs::path custom = rime_dir / "default.custom.yaml";
    const std::string schema = prefer_rime_ice ? "rime_ice" : "luna_pinyin_simp";
    YAML::Node defaults;
    defaults["schema_list"][0]["schema"] = schema;
    defaults["menu/page_size"] = prefs.page_size;
    defaults["switcher/hotkeys"] = YAML::Node(YAML::NodeType::Sequence);
    defaults["ascii_composer/good_old_caps_lock"] = true;
    for (const char *key : {"Shift_L", "Shift_R", "Caps_Lock", "Control_L", "Control_R"}) {
        defaults[std::string("ascii_composer/switch_key/") + key] = "noop";
    }
    YAML::Node ice;
    ice["switches/@0/reset"] = 0;
    ice["switches/@2/reset"] = traditional ? 1 : 0;
    YAML::Node builtin;
    builtin["switches/@0/reset"] = 0;
    builtin["switches/@2/reset"] = traditional ? 0 : 1;
    bool changed = false;
    const bool ok = update_rime_patch(custom, defaults, changed) &&
                    update_rime_patch(rime_dir / "rime_ice.custom.yaml", ice, changed) &&
                    update_rime_patch(rime_dir / "luna_pinyin_simp.custom.yaml", builtin, changed);
    if (changed_out) *changed_out = changed;
    return ok;
}

void ensure_rime_chinese_mode_dbus() {
    if (is_test_isolated()) return;
    g_autoptr(GDBusConnection) bus = g_bus_get_sync(G_BUS_TYPE_SESSION, nullptr, nullptr);
    if (!bus) return;
    g_dbus_connection_call(bus, "org.fcitx.Fcitx5", "/rime", "org.fcitx.Fcitx.Rime1",
                           "SetAsciiMode", g_variant_new("(b)", FALSE), nullptr,
                           G_DBUS_CALL_FLAGS_NO_AUTO_START, 500, nullptr, nullptr, nullptr);
}

bool has_pinyin_addon_installed() {
    std::error_code ec;
    return fs::exists("/usr/lib/fcitx5/libpinyin.so", ec) ||
           fs::exists("/usr/share/fcitx5/addon/pinyin.conf", ec);
}

bool has_rime_addon_installed() {
    std::error_code ec;
    return has_executable("fcitx5-rime") ||
           fs::exists("/usr/lib/fcitx5/librime.so", ec) ||
           fs::exists("/usr/share/fcitx5/addon/rime.conf", ec);
}

std::string default_ime_engine() {
    if (has_rime_addon_installed() || !has_pinyin_addon_installed()) {
        return "rime";
    }
    return "pinyin";
}

std::string detect_active_ime_engine() {
    fs::path prof = fs::path(home_dir()) / ".config/fcitx5/profile";
    std::ifstream ifs(prof);
    if (!ifs.is_open()) return "none";
    std::string content((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
    if (content.find("Name=rime") != std::string::npos || content.find("DefaultIM=rime") != std::string::npos) {
        return "rime";
    }
    if (content.find("Name=pinyin") != std::string::npos || content.find("DefaultIM=pinyin") != std::string::npos) {
        return "pinyin";
    }
    return "none";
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

void ensure_fcitx5_defaults(bool is_light) {
    if (native_input_selected(spinel::ime::query_native_input())) { sync_fcitx5_theme(is_light); return; }
    std::error_code ec;
    fs::path fdir = fs::path(home_dir()) / ".config/fcitx5";
    fs::create_directories(fdir / "conf", ec);
    // The GNOME compatibility identifier also triggers an irrelevant Fcitx tip on labwc.
    if (hide_fcitx5_gnome_diagnosis()) {
        g_autoptr(GDBusConnection) bus = g_bus_get_sync(G_BUS_TYPE_SESSION, nullptr, nullptr);
        if (bus) {
            g_dbus_connection_call(bus, "org.fcitx.Fcitx5", "/controller", "org.fcitx.Fcitx.Controller1",
                                   "ReloadAddonConfig", g_variant_new("(s)", "notifications"), nullptr,
                                   G_DBUS_CALL_FLAGS_NO_AUTO_START, 1000, nullptr, nullptr, nullptr);
        }
    }

    ensure_chromium_ime_flags();
    bool global_changed = false;
    write_fcitx5_global_config(false, false, &global_changed);
    const bool addon_changed = write_fcitx5_rime_addon_conf();

    ImePrefs prefs = load_ime_prefs();
    std::string active_im = detect_active_ime_engine();
    bool has_pinyin = has_pinyin_addon_installed();
    bool has_ice = fs::exists(fs::path(home_dir()) / ".local/share/fcitx5/rime/rime_ice.schema.yaml", ec);
    bool rime_changed = false;
    write_rime_default_custom(has_ice, prefs.traditional, &rime_changed);

    // Keep Simple: normalize profile strictly to English (keyboard-us) + Chinese (rime/pinyin).
    if (active_im == "none" || (active_im == "pinyin" && !has_pinyin)) {
        write_fcitx5_profile(default_ime_engine());
    }
    write_fcitx5_classicui(is_light, !fs::exists(fdir / "conf/classicui.conf", ec));
    reload_fcitx5_classicui_and_config(global_changed, rime_changed || addon_changed);
}

void sync_fcitx5_theme(bool is_light) {
    const auto native = spinel::ime::query_native_input();
    if (native_input_selected(native)) {
        if (native.running && native.preferences.light != is_light) {
            spinel::ime::PreferencePatch update; update.light = is_light;
            std::string error;
            if (!spinel::ime::set_native_input_preferences(update, error)) append_app_log("[IME] Cannot sync native input theme: " + error);
        }
        return;
    }
    write_fcitx5_classicui(is_light, false);
    reload_fcitx5_classicui_and_config(false);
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
    if (native_input_selected(native)) {
        snap.native = true; snap.installed = native.present || has_executable("spinel-ime");
        snap.running = native.running; snap.active_zh = native.running && native.chinese;
        snap.page_size = static_cast<int>(native.preferences.page_size); snap.shift_switch = native.preferences.shift_switch;
        snap.dictionary_entries = native.dictionary_entries;
        return snap;
    }
    snap.installed = has_executable("fcitx5");
    const auto preferences = load_ime_prefs();
    snap.traditional = preferences.traditional;
    snap.page_size = preferences.page_size; snap.shift_switch = preferences.shift_switch;
    std::error_code ec;
    snap.rime_ice = fs::exists(fs::path(home_dir()) / ".local/share/fcitx5/rime/rime_ice.schema.yaml", ec);

    g_autoptr(GDBusConnection) bus = g_bus_get_sync(G_BUS_TYPE_SESSION, nullptr, nullptr);
    if (bus) {
        g_autoptr(GVariant) state_res = g_dbus_connection_call_sync(
            bus, "org.fcitx.Fcitx5", "/controller", "org.fcitx.Fcitx.Controller1", "State",
            nullptr, G_VARIANT_TYPE("(i)"), G_DBUS_CALL_FLAGS_NO_AUTO_START, 200, nullptr, nullptr);
        if (state_res) {
            snap.running = true;
            gint32 st = 0;
            g_variant_get(state_res, "(i)", &st);
            snap.active_zh = (st == 2);
            if (snap.active_zh) {
                g_autoptr(GVariant) ascii_res = g_dbus_connection_call_sync(
                    bus, "org.fcitx.Fcitx5", "/rime", "org.fcitx.Fcitx.Rime1", "IsAsciiMode",
                    nullptr, G_VARIANT_TYPE("(b)"), G_DBUS_CALL_FLAGS_NO_AUTO_START, 150, nullptr, nullptr);
                if (ascii_res) {
                    gboolean is_ascii = FALSE;
                    g_variant_get(ascii_res, "(b)", &is_ascii);
                    if (is_ascii) snap.active_zh = false;
                }
            }
            return snap;
        }
    }

    if (snap.installed && has_executable("fcitx5-remote")) {
        std::string out;
        int rc = 1;
        if (run_argv_capture({"fcitx5-remote"}, out, rc) && rc == 0) {
            std::string trimmed = trim_copy(out);
            if (trimmed == "1" || trimmed == "2") {
                snap.running = true;
                snap.active_zh = (trimmed == "2");
            }
        }
    }
    return snap;
}

void set_ime_active_mode(AppState *state, bool chinese) {
    const auto native = spinel::ime::query_native_input();
    if (native_input_selected(native)) {
        std::string error;
        const bool ok = native.running && spinel::ime::set_native_input_mode(chinese, error);
        if (!ok) ime_feedback(state, false, "无法连接 Spinel 输入法，请检查输入法是否已启动。");
        native_shell_sync_telemetry(state);
        if (state && state->settings_view) push_ime_state(state);
        return;
    }
    bool called_dbus = false;
    g_autoptr(GDBusConnection) bus = g_bus_get_sync(G_BUS_TYPE_SESSION, nullptr, nullptr);
    if (bus) {
        g_autoptr(GVariant) res = g_dbus_connection_call_sync(
            bus, "org.fcitx.Fcitx5", "/controller", "org.fcitx.Fcitx.Controller1",
            chinese ? "Activate" : "Deactivate", nullptr, nullptr,
            G_DBUS_CALL_FLAGS_NO_AUTO_START, 300, nullptr, nullptr);
        if (res) {
            called_dbus = true;
            if (chinese) {
                ensure_rime_chinese_mode_dbus();
            }
        }
    }
    if (!called_dbus && has_executable("fcitx5-remote")) {
        std::string out;
        int rc = 1;
        run_argv_capture({"fcitx5-remote", chinese ? "-o" : "-c"}, out, rc);
        if (chinese) ensure_rime_chinese_mode_dbus();
    }
    native_shell_sync_telemetry(state);
    if (state && state->settings_view) {
        push_ime_state(state);
    }
}

void toggle_ime_active_mode(AppState *state) {
    ImeStatusSnapshot snap = query_ime_status();
    set_ime_active_mode(state, !snap.active_zh);
}

void set_ime_traditional(AppState *state, bool traditional) {
    if (query_ime_status().native) {
        ime_feedback(state, !traditional, traditional ? "当前 Spinel 输入法支持简体中文。" : "当前已使用简体中文。");
        return;
    }
    ImePrefs p = load_ime_prefs();
    p.traditional = traditional;
    save_ime_prefs(p);

    ImeStatusSnapshot cur = query_ime_status();
    bool was_zh = cur.active_zh;

    std::error_code ec;
    bool has_ice = fs::exists(fs::path(home_dir()) / ".local/share/fcitx5/rime/rime_ice.schema.yaml", ec);
    write_rime_default_custom(has_ice, traditional);

    if (!is_test_isolated() && has_executable("fcitx5")) {
        stop_fcitx5_sync();
        spawn_argv_detached({"sh", "-c", "setsid -f fcitx5 >/tmp/spinel-fcitx5.log 2>&1 </dev/null || true"});
    }
    append_app_log(std::string("[IME] 切换汉字输出模式为: ") + (traditional ? "繁体中文" : "简体中文"));

    if (state) {
        native_shell_sync_telemetry(state);
        if (state->settings_view) {
            push_ime_state(state);
            eval_js(state->settings_view,
                    std::string("window.__spinelImeFeedback && window.__spinelImeFeedback(true, \"") +
                        (traditional ? "已切换为繁体中文。"
                                     : "已切换为简体中文。") +
                        "\");");
        }
        if (was_zh) {
            g_timeout_add(450, +[](gpointer d) -> gboolean {
                auto *st = static_cast<AppState *>(d);
                if (st && !st->shutting_down.load()) {
                    set_ime_active_mode(st, true);
                }
                return G_SOURCE_REMOVE;
            }, state);
        }
    }
}

void push_ime_state(AppState *state) {
    if (!state || !state->settings_view) return;
    ImeStatusSnapshot snap = query_ime_status();
    if (snap.native) {
        std::ostringstream js;
        js << "window.__spinelImeState?.({backend:'spinel',installed:" << (snap.installed ? "true" : "false")
           << ",running:" << (snap.running ? "true" : "false") << ",active_zh:" << (snap.active_zh ? "true" : "false")
           << ",traditional:false,has_pinyin:true,rime_installed:false,rime_ice:false,has_configtool:false,dictionary:'spinel',page_size:"
           << snap.page_size << ",shift_switch:" << (snap.shift_switch ? "true" : "false")
           << ",dictionary_entries:" << snap.dictionary_entries << "});";
        eval_js(state->settings_view, js.str()); return;
    }
    bool installed = snap.installed;
    bool rime_ok = has_rime_addon_installed();
    bool has_pinyin = has_pinyin_addon_installed();
    bool has_configtool = has_executable("fcitx5-configtool");
    std::string engine = detect_active_ime_engine();
    const ImePrefs prefs = load_ime_prefs();

    std::ostringstream js;
    js << "window.__spinelImeState && window.__spinelImeState({"
       << "\"installed\":" << (installed ? "true" : "false") << ","
       << "\"running\":" << (snap.running ? "true" : "false") << ","
       << "\"active_zh\":" << (snap.active_zh ? "true" : "false") << ","
       << "\"traditional\":" << (snap.traditional ? "true" : "false") << ","
       << "\"rime_installed\":" << (rime_ok ? "true" : "false") << ","
       << "\"has_pinyin\":" << (has_pinyin ? "true" : "false") << ","
       << "\"has_configtool\":" << (has_configtool ? "true" : "false") << ","
       << "\"rime_ice\":" << (snap.rime_ice ? "true" : "false") << ","
       << "\"shift_switch\":" << (prefs.shift_switch ? "true" : "false") << ","
       << "\"page_size\":" << prefs.page_size << ","
       << "\"dictionary\":\"" << (snap.rime_ice && prefs.dictionary != "builtin" ? "ice" : "builtin") << "\","
       << "\"engine\":\"" << engine << "\""
       << "});";
    eval_js(state->settings_view, js.str());
}

bool set_ime_preferences(AppState *state, const std::string &payload) {
    const auto native = spinel::ime::query_native_input();
    if (native_input_selected(native)) {
        spinel::ime::PreferencePatch update;
        bool valid = true;
        for (const auto &line : split_lines(payload)) {
            if (line == "ime:preferences-set" || line.empty()) continue;
            const auto equal = line.find('=');
            if (equal == std::string::npos) { valid = false; break; }
            const auto key = line.substr(0, equal), value = line.substr(equal + 1);
            if (key == "page_size" && !update.page_size && value.size() == 1 && value[0] >= '3' && value[0] <= '9') update.page_size = value[0] - '0';
            else if (key == "shift_switch" && !update.shift_switch && (value == "true" || value == "false")) update.shift_switch = value == "true";
            else { valid = false; break; }
        }
        std::string error;
        const bool ok = valid && native.running && spinel::ime::set_native_input_preferences(update, error);
        ime_feedback(state, ok, ok ? "输入法设置已保存并生效。" : "无法保存输入法设置，请检查配置与输入服务。");
        if (state && state->settings_view) push_ime_state(state);
        return ok;
    }
    ImePrefs prefs = load_ime_prefs();
    bool valid = true;
    bool changed = false;
    bool update_shift = false;
    for (const auto &line : split_lines(payload)) {
        const auto eq = line.find('=');
        if (eq == std::string::npos) continue;
        const std::string key = line.substr(0, eq);
        const std::string value = line.substr(eq + 1);
        if (key == "page_size" && value.size() == 1 && value[0] >= '3' && value[0] <= '9') {
            prefs.page_size = value[0] - '0';
        } else if (key == "shift_switch" && (value == "true" || value == "false")) {
            prefs.shift_switch = value == "true";
            update_shift = true;
        } else {
            valid = false;
        }
        changed = true;
    }
    std::vector<ImeConfigBackup> backups;
    if (!valid || !changed || !backup_ime_configs(backups) || !save_ime_prefs(prefs)) {
        if (state && state->settings_view) {
            eval_js(state->settings_view, "window.__spinelImeFeedback?.(false, '输入法设置无效或无法保存。');");
        }
        return false;
    }
    std::error_code ec;
    const bool has_ice = fs::exists(fs::path(home_dir()) / ".local/share/fcitx5/rime/rime_ice.schema.yaml", ec);
    bool rime_changed = false;
    if (!write_rime_default_custom(has_ice, prefs.traditional, &rime_changed) ||
        !write_fcitx5_global_config(true, update_shift)) {
        restore_ime_configs(backups);
        push_ime_state(state);
        if (state && state->settings_view) {
            eval_js(state->settings_view, "window.__spinelImeFeedback?.(false, '无法更新拼音配置，请检查配置文件和写入权限。');");
        }
        return false;
    }
    reload_fcitx5_classicui_and_config(true, rime_changed);
    push_ime_state(state);
    if (state && state->settings_view) {
        eval_js(state->settings_view, "window.__spinelImeFeedback?.(true, '输入法设置已保存。');");
    }
    return true;
}

void restart_fcitx5_daemon(AppState *state) {
    if (query_ime_status().native) { ime_feedback(state, false, "请注销后重新登录以重新启动 Spinel 输入法。"); return; }
    if (!has_executable("fcitx5")) {
        if (state && state->settings_view) {
            eval_js(state->settings_view,
                    "window.__spinelImeFeedback && window.__spinelImeFeedback(false, \"尚未安装 Fcitx5，请先运行 ./scripts/dev-deploy.sh --full 安装输入法组件。\");");
        }
        return;
    }
    stop_fcitx5_sync();
    write_fcitx5_global_config();
    write_fcitx5_rime_addon_conf();
    write_fcitx5_classicui(get_active_theme().is_light, false);
    ImePrefs prefs = load_ime_prefs();
    std::error_code ec;
    bool has_ice = fs::exists(fs::path(home_dir()) / ".local/share/fcitx5/rime/rime_ice.schema.yaml", ec);
    write_rime_default_custom(has_ice, prefs.traditional);
    if (detect_active_ime_engine() == "none") {
        write_fcitx5_profile(default_ime_engine());
    }
    if (!is_test_isolated()) {
        spawn_argv_detached({"sh", "-c", "setsid -f fcitx5 >/tmp/spinel-fcitx5.log 2>&1 </dev/null || true"});
    }
    append_app_log("[IME] 已重启 Fcitx5 输入法服务");
    if (state) {
        std::thread([state]() {
            std::this_thread::sleep_for(std::chrono::milliseconds(500));
            sys_internal::post_js_to_main(state, "window.__spinelImeFeedback && window.__spinelImeFeedback(true, \"输入法服务已重启。\");", false);
        }).detach();
    }
}

void set_ime_engine(AppState *state, const std::string &engine) {
    if (query_ime_status().native) { ime_feedback(state, false, "当前使用 Spinel 输入法与自研词库索引。"); return; }
    if (engine == "en" || engine == "zh") {
        set_ime_active_mode(state, engine == "zh");
        return;
    }
    std::error_code ec;
    bool has_ice = fs::exists(fs::path(home_dir()) / ".local/share/fcitx5/rime/rime_ice.schema.yaml", ec);
    bool trad = load_ime_prefs().traditional;
    const auto save_dictionary = [&](const std::string &dictionary, bool use_ice) {
        std::vector<ImeConfigBackup> backups;
        ImePrefs prefs = load_ime_prefs();
        prefs.dictionary = dictionary;
        if (!backup_ime_configs(backups)) return false;
        if (save_ime_prefs(prefs) && write_rime_default_custom(use_ice, trad)) return true;
        restore_ime_configs(backups);
        push_ime_state(state);
        if (state && state->settings_view) {
            eval_js(state->settings_view, "window.__spinelImeFeedback?.(false, '无法保存词库设置，请检查配置文件和写入权限。');");
        }
        return false;
    };
    if (engine == "rime") {
        if (!has_ice) {
            install_rime_ice_dict(state);
            return;
        }
        if (!save_dictionary("ice", true)) return;
        stop_fcitx5_sync();
        write_fcitx5_profile("rime");
        append_app_log("[IME] 切换中文输入法方案为: rime (rime_ice)");
        restart_fcitx5_daemon(state);
        if (state && state->settings_view) push_ime_state(state);
        return;
    }

    // Keep both dictionaries on the same Rime engine when it is available.
    std::string target = has_rime_addon_installed() ? "rime" : default_ime_engine();
    if (!save_dictionary("builtin", false)) return;
    stop_fcitx5_sync();
    write_fcitx5_profile(target);
    append_app_log("[IME] 切换中文输入法方案为: " + target + (target == "rime" ? " (luna_pinyin_simp)" : ""));
    restart_fcitx5_daemon(state);
    if (state && state->settings_view) {
        push_ime_state(state);
    }
}

void install_rime_ice_dict(AppState *state) {
    if (query_ime_status().native) { ime_feedback(state, false, "当前使用 Spinel 输入法与自研词库索引。"); return; }
    if (!state) return;
    if (!launch_async_task("ime:rime-ice", [state]() {
        fs::path rime_dir = fs::path(home_dir()) / ".local/share/fcitx5/rime";
        std::error_code ec;
        fs::create_directories(rime_dir, ec);
        std::string out;
        int rc = 1;
        g_autofree char *temp = g_dir_make_tmp("rime-ice-XXXXXX", nullptr);
        if (temp) {
            const fs::path archive = fs::path(temp) / "ice.tar.gz";
            if (run_argv_capture({"curl", "-fsSL", "--connect-timeout", "15", "--max-time", "180",
                                  "https://github.com/iDvel/rime-ice/archive/refs/heads/main.tar.gz",
                                  "-o", archive.string()}, out, rc) && rc == 0 &&
                run_argv_capture({"tar", "-xzf", archive.string(), "-C", temp}, out, rc) && rc == 0) {
                const fs::path source = fs::path(temp) / "rime-ice-main";
                if (!fs::is_regular_file(source / "rime_ice.schema.yaml", ec)) rc = 1;
                for (fs::recursive_directory_iterator it(source, ec), end; rc == 0 && !ec && it != end; it.increment(ec)) {
                    const fs::path relative = it->path().lexically_relative(source);
                    const std::string name = relative.filename().string();
                    if (name.starts_with('.')) {
                        if (it->is_directory(ec)) it.disable_recursion_pending();
                        continue;
                    }
                    // Preserve personal configuration, custom phrases and learned words.
                    if (name.ends_with(".custom.yaml") || name.ends_with(".userdb") ||
                        name == "custom_phrase.txt" || relative == "default.yaml" ||
                        relative == "installation.yaml" || relative == "user.yaml") {
                        if (it->is_directory(ec)) it.disable_recursion_pending();
                        continue;
                    }
                    const auto status = it->symlink_status(ec);
                    if (fs::is_symlink(status)) {
                        rc = 1;
                        out = "词库包含不支持的符号链接。";
                        break;
                    }
                    if (fs::is_directory(status)) fs::create_directories(rime_dir / relative, ec);
                    else if (fs::is_regular_file(status)) {
                        fs::copy_file(it->path(), rime_dir / relative, fs::copy_options::overwrite_existing, ec);
                    }
                }
                if (ec) {
                    rc = 1;
                    out = ec.message();
                }
            }
            std::error_code cleanup_error;
            fs::remove_all(temp, cleanup_error);
        }
        if (rc == 0) {
            ImePrefs prefs = load_ime_prefs();
            prefs.dictionary = "ice";
            if (!save_ime_prefs(prefs) || !write_rime_default_custom(true, prefs.traditional)) {
                sys_internal::post_js_to_main(state, "window.__spinelImeFeedback?.(false, '词库已下载，但无法保存拼音配置。');", false);
                return;
            }
            stop_fcitx5_sync();
            write_fcitx5_profile("rime");
            spawn_argv_detached({"sh", "-c", "setsid -f fcitx5 >/tmp/spinel-fcitx5.log 2>&1 </dev/null || true"});
            append_app_log("[IME] 雾凇拼音 (rime-ice) 词库更新完成并已激活");
            sys_internal::post_js_to_main(state, "window.__spinelImeFeedback && window.__spinelImeFeedback(true, \"雾凇拼音词库已就绪。\");", false);
        } else {
            append_app_log("[IME] 雾凇拼音下载失败 (code=" + std::to_string(rc) + "): " + out);
            sys_internal::post_js_to_main(state, "window.__spinelImeFeedback && window.__spinelImeFeedback(false, \"词库更新失败，请检查网络连接和目录写入权限。\");", false);
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(400));
        g_idle_add([](gpointer d) -> gboolean {
            auto *st = static_cast<AppState *>(d);
            if (!st->shutting_down.load()) push_ime_state(st);
            return G_SOURCE_REMOVE;
        }, state);
    })) {
        return;
    }
    sys_internal::post_js_to_main(state, "window.__spinelImeFeedback && window.__spinelImeFeedback(true, \"正在下载雾凇拼音 (rime-ice) 词库，请稍候...\");", false);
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
