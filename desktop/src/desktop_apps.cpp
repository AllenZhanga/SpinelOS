#include "app_management.hpp"
#include "default_apps.hpp"
#include "desktop_apps.hpp"
#include "icon_resolver.hpp"
#include "window_identity.hpp"
#include "common.hpp"
#include "native_shell.hpp"
#include "sandbox_manager.hpp"
#include "system_control.hpp"
#include "wine_launcher.hpp"

#include <dirent.h>
#include <gio/gdesktopappinfo.h>
#include <gtk/gtk.h>
#include <signal.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <sstream>
#include <thread>
#include <unordered_map>
#include <vector>

namespace fs = std::filesystem;

namespace {

struct DesktopApp {
    std::string id;
    std::string name;
    std::string exec;
    std::string icon_name;
    std::string icon_path;
    std::string icon_uri;
    std::string category;
    std::string startup_wm_class;
    std::string exec_name;
    fs::path desktop_file;
    std::string working_dir;
    std::string try_exec;
    bool dbus_activatable = false;
    bool terminal = false;
    bool user_shortcut = false;
    std::optional<WineShortcut> wine_shortcut;
};

std::vector<std::string> split_exec_args(const std::string &exec, const DesktopApp *app = nullptr) {
    int count = 0;
    g_auto(GStrv) tokens = nullptr;
    if (!g_shell_parse_argv(exec.c_str(), &count, &tokens, nullptr)) return {};
    std::vector<std::string> args;
    for (int i = 0; i < count; ++i) {
        const std::string_view token(tokens[i]);
        // This launch has no input files or URIs. Strip Flatpak forwarding markers too.
        if (token.starts_with("@@")) continue;
        if (token == "%i") {
            if (app && !app->icon_name.empty()) {
                args.emplace_back("--icon");
                args.push_back(app->icon_name);
            }
            continue;
        }
        if (app && token == "%c") args.push_back(app->name);
        else if (app && token == "%k") args.push_back(app->desktop_file.string());
        else if (token.size() != 2 || token.front() != '%' || token == "%%") {
            std::string arg(token);
            for (auto pos = arg.find("%%"); pos != std::string::npos; pos = arg.find("%%", pos + 1)) {
                arg.erase(pos, 1);
            }
            args.push_back(std::move(arg));
        }
    }
    return args;
}

struct ExecTarget {
    size_t index = 0;
    std::optional<std::string_view> search_path;
};

ExecTarget desktop_exec_target(const std::vector<std::string> &args) {
    if (fs::path(args.front()).filename() != "env") return {};
    ExecTarget target;
    size_t index = 1;
    if (index < args.size() && args[index] == "--") ++index;
    for (; index < args.size(); ++index) {
        const std::string_view arg = args[index];
        if (arg.starts_with('-')) return {}; // Options such as -S have their own parsing rules.
        if (arg.find('=') == std::string_view::npos) break;
        if (arg.starts_with("PATH=")) target.search_path = arg.substr(5);
    }
    if (index == args.size()) return {};
    target.index = index;
    return target;
}

fs::path find_launch_program(const std::string &program, const std::string &cwd,
                             std::optional<std::string_view> search_path) {
    auto executable = [](const fs::path &path) {
        return g_file_test(path.c_str(), G_FILE_TEST_IS_REGULAR) && access(path.c_str(), X_OK) == 0;
    };
    if (program.find('/') != std::string::npos) {
        const fs::path direct = fs::path(cwd) / program;
        return executable(direct) ? direct : fs::path{};
    }
    if (!search_path && cwd.empty()) {
        g_autofree char *resolved = g_find_program_in_path(program.c_str());
        return resolved ? fs::path(resolved) : fs::path{};
    }
    const char *path_env = std::getenv("PATH");
    std::string_view path = search_path.value_or(path_env ? path_env : "/bin:/usr/bin");
    for (;;) {
        const auto separator = path.find(':');
        const fs::path candidate = fs::path(cwd) / path.substr(0, separator) / program;
        if (executable(candidate)) return candidate;
        if (separator == std::string_view::npos) break;
        path.remove_prefix(separator + 1);
    }
    return {};
}

bool validate_launch_program(const std::string &program, const std::string &cwd,
                             std::optional<std::string_view> search_path, std::string &error) {
    if (!find_launch_program(program, cwd, search_path).empty()) return true;
    g_autofree char *display_name = g_filename_display_name(program.c_str());
    if (program.find('/') != std::string::npos && g_file_test((fs::path(cwd) / program).c_str(), G_FILE_TEST_EXISTS)) {
        error = "无法执行文件：" + std::string(display_name) + "\n请检查文件类型和执行权限。";
    } else {
        error = "找不到可执行文件：" + std::string(display_name) + "\n应用可能已移动或卸载，请重新安装或更新快捷方式。";
    }
    return false;
}

bool is_electron_program(const std::string &program, const std::string &cwd,
                         std::optional<std::string_view> search_path) {
    std::string name = fs::path(program).filename().string();
    std::transform(name.begin(), name.end(), name.begin(), g_ascii_tolower);
    static const std::set<std::string> known_apps = {
        "chatgpt", "antigravity", "code", "code-oss", "vscode", "cursor",
        "obsidian", "discord", "slack", "electron"
    };
    if (known_apps.contains(name)) return true;
    for (const char *alias : {"antigravity", "vscode", "cursor", "obsidian", "discord", "slack", "electron"}) {
        if (name.find(alias) != std::string::npos) return true;
    }

    // Desktop entries often use a PATH command or a symlink in /usr/bin.
    // Inspect the resolved application directory, where Electron keeps app.asar.
    std::error_code ec;
    fs::path executable = find_launch_program(program, cwd, search_path);
    executable = fs::canonical(executable, ec);
    return !ec && fs::is_regular_file(executable.parent_path() / "resources/app.asar", ec);
}

void configure_electron_ime(std::vector<std::string> &args, size_t program_index) {
    // A bare -- ends option parsing. Place our options before application URLs/files.
    auto option_end = std::find(args.begin() + program_index + 1, args.end(), "--");
    const auto has_option = [&](std::string_view option) {
        return std::any_of(args.begin() + program_index + 1, option_end,
                           [&](const std::string &arg) {
                               return arg == option || arg.starts_with(std::string(option) + "=");
                           });
    };
    const auto option_value = [&](const std::string &option) -> std::string {
        for (auto it = args.begin() + program_index + 1; it != option_end; ++it) {
            if (it->starts_with(option + "=")) return it->substr(option.size() + 1);
            if (*it == option && std::next(it) != option_end) return *std::next(it);
        }
        return {};
    };
    if (option_value("--ozone-platform") == "x11" ||
        (!has_option("--ozone-platform") && option_value("--ozone-platform-hint") == "x11")) return;

    std::vector<std::string> options;
    if (!has_option("--ozone-platform")) {
        options.emplace_back("--ozone-platform=wayland");
    }
    if (!has_option("--enable-wayland-ime")) options.emplace_back("--enable-wayland-ime");
    if (!has_option("--wayland-text-input-version")) options.emplace_back("--wayland-text-input-version=3");
    args.insert(args.begin() + program_index + 1, options.begin(), options.end());
}

bool build_desktop_app_argv(const DesktopApp &app, std::vector<std::string> &out_argv, std::string &error,
                            size_t *program_index = nullptr) {
    out_argv.clear();
    error.clear();
    if (app.wine_shortcut) {
        error = "此 Windows 快捷方式需要通过 Wine 启动。";
        return false;
    }
    auto args = split_exec_args(app.exec, &app);
    if (args.empty() || args.front().empty()) {
        error = "快捷方式没有有效的启动命令。";
        return false;
    }
    const auto target = desktop_exec_target(args);
    if (!app.working_dir.empty() && !g_file_test(app.working_dir.c_str(), G_FILE_TEST_IS_DIR)) {
        error = "找不到工作目录：" + app.working_dir;
        return false;
    }
    if (!app.try_exec.empty() && !validate_launch_program(app.try_exec, app.working_dir, std::nullopt, error)) return false;
    if (!validate_launch_program(args.front(), app.working_dir, std::nullopt, error)) return false;
    if (target.index && !validate_launch_program(args[target.index], app.working_dir, target.search_path, error)) return false;
    size_t ime_program_index = target.index;
    const std::string launcher = fs::path(args[target.index]).filename().string();
    if (launcher == "distrobox-enter") {
        const auto separator = std::find(args.begin() + target.index + 1, args.end(), "--");
        if (separator != args.end() && std::next(separator) != args.end()) {
            ime_program_index = static_cast<size_t>(std::next(separator) - args.begin());
        }
    }
    if (!app.terminal && is_electron_program(args[ime_program_index], app.working_dir, target.search_path)) {
        configure_electron_ime(args, ime_program_index);
    }
    const size_t command_size = args.size();
    if (app.terminal) {
        if (has_executable("spinel-terminal")) {
            if (app.working_dir.empty()) args.insert(args.begin(), {"spinel-terminal", "--"});
            else args.insert(args.begin(), {"spinel-terminal", "-d", app.working_dir, "--"});
        } else if (has_executable("ptyxis")) args.insert(args.begin(), {"ptyxis", "--"});
        else args.insert(args.begin(), {"foot", "-e"});
    }
    if (program_index) *program_index = target.index + args.size() - command_size;
    out_argv = std::move(args);
    return true;
}

bool is_hidden_utility_app(const std::string &id, bool is_terminal) {
    if (is_terminal) return true;
    if ((id == "foot" || id == "org.codeberg.dnkl.foot" ||
         id == "ptyxis" || id == "org.gnome.Ptyxis" || id == "app.devsuite.Ptyxis") &&
        has_executable("spinel-terminal")) {
        return true;
    }
    if ((id == "thunar" || id == "Thunar") && has_executable("spinel-files")) {
        return true;
    }
    static const std::set<std::string> hidden_ids = {
        "footclient",
        "foot-server",
        "thunar-settings",
        "thunar-bulk-rename",
        "kbd-layout-viewer5",
        "qv4l2",
        "qvidcap",
        "lstopo",
        "stoken-gui",
        "stoken-gui-small",
        "lftp",
        "vim",
        "xfce4-about",
        "avahi-discover",
        "bssh",
        "bvnc",
        "cmake-gui",
        "xterm",
        "uxterm"
    };
    return hidden_ids.count(id) > 0;
}

bool parse_desktop_file(const fs::path &path, DesktopApp &app, bool for_catalog = true, bool *out_masked = nullptr) {
    if (out_masked) *out_masked = false;
    std::ifstream ifs(path);
    if (!ifs.is_open()) return false;

    bool in_entry = false;
    bool no_display = false;
    bool hidden = false;
    std::string type;
    std::string name_zh;
    std::string name_en;
    std::string only_show_in;

    std::string line;
    while (std::getline(ifs, line)) {
        line = trim_copy(line);
        if (line.empty() || line[0] == '#') continue;
        if (line[0] == '[') {
            in_entry = (line == "[Desktop Entry]");
            continue;
        }
        if (!in_entry) continue;

        auto eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string k = trim_copy(line.substr(0, eq));
        std::string v = trim_copy(line.substr(eq + 1));

        if (k == "Type") type = v;
        else if (k == "NoDisplay") no_display = (v == "true");
        else if (k == "Hidden") hidden = (v == "true");
        else if (k == "Name") name_en = v;
        else if (k == "Name[zh_CN]") name_zh = v;
        else if (k == "Exec") app.exec = v;
        else if (k == "Path") app.working_dir = v;
        else if (k == "TryExec") app.try_exec = v;
        else if (k == "DBusActivatable") app.dbus_activatable = (v == "true");
        else if (k == "Icon") app.icon_name = v;
        else if (k == "Categories") app.category = v;
        else if (k == "StartupWMClass") app.startup_wm_class = v;
        else if (k == "Terminal") app.terminal = (v == "true");
        else if (k == "OnlyShowIn") only_show_in = v;
    }

    if (hidden) {
        if (out_masked) *out_masked = true;
        return false;
    }
    if (for_catalog && (no_display || (!only_show_in.empty() && only_show_in.find("GNOME") == std::string::npos &&
        only_show_in.find("SpinelOS") == std::string::npos))) {
        if (out_masked) *out_masked = true;
        return false;
    }
    if (type != "Application" || (app.exec.empty() && (for_catalog || !app.dbus_activatable))) return false;

    app.id = path.stem().string();
    if (for_catalog && is_hidden_utility_app(app.id, app.terminal)) return false;

    if (app.id == "thunar") app.name = "文件管理";
    else if (app.id == "foot" || app.id == "ptyxis" || app.id == "org.gnome.Ptyxis" || app.id == "app.devsuite.Ptyxis") {
        app.name = "终端";
    }
    else app.name = !name_zh.empty() ? name_zh : name_en;

    if (app.name.empty()) app.name = app.id;
    app.desktop_file = path;
    if (!app.exec.empty()) {
        const auto argv = split_exec_args(app.exec, &app);
        if (!argv.empty()) {
            const auto target = desktop_exec_target(argv);
            size_t idx = target.index;
            const std::string launcher = fs::path(argv[idx]).filename().string();
            if (launcher == "distrobox-enter") {
                auto sep = std::find(argv.begin() + idx + 1, argv.end(), "--");
                if (sep != argv.end() && std::next(sep) != argv.end()) {
                    idx = static_cast<size_t>(std::next(sep) - argv.begin());
                }
            }
            if (idx < argv.size()) {
                app.exec_name = fs::path(argv[idx]).filename().string();
            }
        }
    }
    std::string steam_appid = spinel::window_identity::extract_steam_appid_from_text(app.icon_name);
    if (steam_appid.empty()) {
        steam_appid = spinel::window_identity::extract_steam_appid_from_text(app.exec);
    }
    if (app.startup_wm_class.empty() && !steam_appid.empty()) {
        app.startup_wm_class = "steam_app_" + steam_appid;
    }
    if (for_catalog) {
        app.icon_path = spinel::icons::resolve_icon_path(app.icon_name);
        if (app.icon_path.empty() && !steam_appid.empty()) {
            app.icon_path = spinel::icons::resolve_steam_game_icon(steam_appid);
        }
        if (app.icon_path.empty() && !app.exec.empty()) {
            const auto argv = split_exec_args(app.exec, &app);
            if (!argv.empty()) {
                const auto target = desktop_exec_target(argv);
                const fs::path resolved = find_launch_program(argv[target.index], app.working_dir, target.search_path);
                if (!resolved.empty()) {
                    app.icon_path = spinel::icons::resolve_executable_nearby_icon(resolved, app.id);
                }
            }
        }
        app.icon_uri = app.icon_path.empty() ? "" : ("file://" + app.icon_path);
    }
    return true;
}

std::vector<fs::path> user_application_dirs() {
    const fs::path xdg_dir = fs::path(g_get_user_data_dir()) / "applications";
    const fs::path home_dir_path = fs::path(home_dir()) / ".local/share/applications";
    if (xdg_dir == home_dir_path) return {xdg_dir};
    return {xdg_dir, home_dir_path};
}

bool is_owned_shortcut(const fs::path &path) {
    struct stat info {};
    return lstat(path.c_str(), &info) == 0 && info.st_uid == getuid() &&
           (S_ISREG(info.st_mode) || S_ISLNK(info.st_mode));
}

std::string reveal_app_path(const DesktopApp &app) {
    if (app.wine_shortcut) return app.wine_shortcut->link.string();
    const auto argv = split_exec_args(app.exec, &app);
    if (!argv.empty()) {
        const auto target = desktop_exec_target(argv);
        const fs::path program = argv[target.index];
        const fs::path name = program.filename();
        if (name == "env" || name == "sh" || name == "bash" || name == "xdg-open" ||
            name == "flatpak" || name == "distrobox-enter" || name == "distrobox") {
            return app.desktop_file.string();
        }
        std::error_code ec;
        if (program.has_parent_path()) {
            const auto path = fs::absolute(fs::path(app.working_dir) / program, ec);
            if (!ec) {
                if (fs::is_regular_file(path, ec)) return path.string();
                if (fs::is_directory(path.parent_path(), ec)) return path.parent_path().string();
            }
        } else {
            const auto resolved = find_launch_program(program.string(), app.working_dir, target.search_path);
            if (!resolved.empty()) {
                const auto path = fs::absolute(resolved, ec);
                if (!ec) return path.string();
            }
        }
    }
    return app.desktop_file.string();
}

std::vector<fs::path> system_application_dirs() {
    return {
        fs::path(home_dir()) / ".local/share/flatpak/exports/share/applications",
        fs::path("/var/lib/flatpak/exports/share/applications"),
        fs::path("/usr/local/share/applications"),
        fs::path("/usr/share/applications")
    };
}

std::vector<DesktopApp> scan_all_apps() {
    const auto user_dirs = user_application_dirs();
    auto dirs = user_dirs;
    const auto sys_dirs = system_application_dirs();
    dirs.insert(dirs.end(), sys_dirs.begin(), sys_dirs.end());

    std::map<std::string, DesktopApp> by_id;
    std::set<std::string> masked_ids;
    std::error_code ec;
    for (const auto &d : dirs) {
        if (!fs::is_directory(d, ec)) continue;
        for (const auto &entry : fs::directory_iterator(d, ec)) {
            if (!entry.is_regular_file(ec) || entry.path().extension() != ".desktop") continue;
            const std::string stem = entry.path().stem().string();
            if (by_id.count(stem) || masked_ids.count(stem)) continue;
            DesktopApp app;
            bool masked = false;
            if (parse_desktop_file(entry.path(), app, true, &masked)) {
                app.user_shortcut = std::ranges::find(user_dirs, d) != user_dirs.end() && is_owned_shortcut(entry.path());
                by_id.try_emplace(app.id, std::move(app));
            } else if (masked) {
                masked_ids.insert(stem);
            }
        }
    }
    for (auto &shortcut : list_wine_shortcuts()) {
        DesktopApp app;
        app.id = shortcut.id;
        app.name = shortcut.name;
        app.category = "Windows 应用";
        app.icon_name = shortcut.icon;
        app.startup_wm_class = shortcut.wm_class;
        app.exec_name = shortcut.wm_class;
        app.icon_path = spinel::icons::resolve_icon_path(app.icon_name);
        if (!app.icon_path.empty()) app.icon_uri = "file://" + app.icon_path;
        app.wine_shortcut = std::move(shortcut);
        by_id.try_emplace(app.id, std::move(app));
    }

    std::vector<DesktopApp> out;
    out.reserve(by_id.size());
    for (auto &kv : by_id) out.push_back(std::move(kv.second));
    std::sort(out.begin(), out.end(), [](const DesktopApp &a, const DesktopApp &b) {
        return a.name < b.name;
    });
    return out;
}

}  // namespace

std::vector<DesktopAppInfo> list_desktop_apps() {
    auto apps = scan_all_apps();
    std::vector<DesktopAppInfo> out;
    out.reserve(apps.size());
    for (auto &a : apps) {
        out.push_back(DesktopAppInfo{
            std::move(a.id), std::move(a.name), std::move(a.icon_name),
            std::move(a.icon_path), std::move(a.icon_uri), std::move(a.category),
            std::move(a.startup_wm_class), std::move(a.exec_name)
        });
    }
    return out;
}

const DesktopAppInfo *find_desktop_app_for_window(const std::vector<DesktopAppInfo> &apps,
                                                 const std::string &app_id, const std::string &title) {
    auto normalize = [](const std::string &value) {
        g_autofree char *folded = g_utf8_casefold(value.c_str(), -1);
        std::string result = trim_copy(folded ? folded : "");
        if (result.ends_with(".desktop")) result.resize(result.size() - 8);
        return result;
    };
    auto strip_container_prefix = [](std::string_view value) -> std::string_view {
        if (value.starts_with("spinel-ubuntu-")) return value.substr(14);
        if (value.starts_with("spinel-fedora-")) return value.substr(14);
        return value;
    };
    auto strip_exe = [](std::string_view value) -> std::string_view {
        if (value.ends_with(".exe")) return value.substr(0, value.size() - 4);
        return value;
    };
    auto rdns_tail = [](std::string_view value) -> std::string_view {
        if (value.ends_with(".exe")) return {};
        auto dot = value.rfind('.');
        if (dot == std::string_view::npos || dot + 1 >= value.size()) return {};
        return value.substr(dot + 1);
    };
    auto title_affix_match = [](std::string_view lbl, std::string_view app_label) {
        if (lbl.empty() || app_label.size() < 2) return false;
        for (std::string_view sep : {" - ", " — ", " – ", " | "}) {
            if (lbl.size() > app_label.size() + sep.size() &&
                ((lbl.starts_with(app_label) && lbl.substr(app_label.size(), sep.size()) == sep) ||
                 (lbl.ends_with(app_label) && lbl.substr(lbl.size() - app_label.size() - sep.size(), sep.size()) == sep))) {
                return true;
            }
        }
        return false;
    };
    const auto id = spinel::window_identity::is_generic_proton_app_id(app_id) ? std::string{} : normalize(app_id);
    const auto label = normalize(title);
    const DesktopAppInfo *best = nullptr;
    int best_score = 0;
    bool ambiguous = false;
    for (const auto &app : apps) {
        const auto desktop_id = normalize(app.id), name = normalize(app.name);
        const auto wm = normalize(app.startup_wm_class), exec_n = normalize(app.exec_name);
        std::string base_name = name;
        // Distrobox app exports qualify the visible name with the container.
        // Match the unqualified name, but keep the qualified desktop ID to launch.
        const auto qualifier = base_name.rfind(" (on ");
        if (qualifier != std::string::npos && base_name.ends_with(')')) base_name.resize(qualifier);
        int score = 0;
        if (!id.empty() && id == desktop_id) score = 120;
        else if (!id.empty() && !wm.empty() && id == wm) score = 115;
        else if (!id.empty() && id == strip_container_prefix(desktop_id)) score = 110;
        else if (!id.empty() && !exec_n.empty() &&
                 (id == exec_n || (!strip_exe(id).empty() && strip_exe(id) == strip_exe(exec_n)))) score = 105;
        else if (!label.empty() && (label == name || label == base_name)) score = 100;
        else if (!id.empty() && id.size() >= 3 && id == rdns_tail(desktop_id)) score = 90;
        else if (id.empty() && title_affix_match(label, base_name)) score = 85;
        else if (id.ends_with(".exe") && desktop_id.starts_with("wine:") && title_affix_match(label, base_name)) score = 85;
        else if (id.size() >= 3 && desktop_id.find(id) != std::string::npos) score = 70;
        if (score > best_score) { best = &app; best_score = score; ambiguous = false; }
        else if (score > 0 && score == best_score) ambiguous = true;
    }
    return ambiguous ? nullptr : best;
}

void push_desktop_apps(AppState *state) {
    if (!state) return;
    auto apps = scan_all_apps();
    const auto managed = registered_container_apps(fs::path(g_get_user_data_dir()) / "spinelos/linux-pkgs");

    std::ostringstream js;
    js << "window.__spinelDesktopApps && window.__spinelDesktopApps([";
    for (size_t i = 0; i < apps.size(); ++i) {
        if (i > 0) js << ",";
        const auto managed_app = managed.find(apps[i].id);
        js << "{";
        if (managed_app != managed.end())
            js << "\"uninstall_backend\":\"container\",";
        js << "\"id\":\"" << json_escape(apps[i].id) << "\","
           << "\"name\":\"" << json_escape(apps[i].name) << "\","
           << "\"icon\":\"" << json_escape(apps[i].icon_name) << "\","
           << "\"icon_uri\":\"" << json_escape(apps[i].icon_uri) << "\","
           << "\"startup_wm_class\":\"" << json_escape(apps[i].startup_wm_class) << "\","
           << "\"exec_name\":\"" << json_escape(apps[i].exec_name) << "\","
           << "\"category\":\"" << json_escape(apps[i].category) << "\","
           << "\"user_shortcut\":" << (apps[i].user_shortcut ? "true" : "false")
           << "}";
    }
    js << "]);";
    std::string script = js.str();
    eval_js(state->desktop_view, script);
    eval_js(state->games_view, script);
    eval_js(state->dock_view, script);
    eval_js(state->store_view, script);
    native_shell_sync_desktop(state);
    native_shell_sync_windows(state);
}

void notify_app_launch_failure(const std::string &name, const std::string &detail) {
    const std::string title = name.empty() ? "无法启动应用" : "无法启动「" + name + "」";
    append_app_log("[App] " + title + "：" + detail);
    g_autofree char *body = g_markup_escape_text(detail.c_str(), -1);
    spawn_argv_detached({"notify-send", "--app-name=SpinelOS", "--icon=dialog-error", "--", title, body});
}

LocalAppShortcut find_local_app_shortcut(const std::string &id) {
    if (id.empty() || id == "." || id == ".." || id.find('/') != std::string::npos || id.find('\0') != std::string::npos) return {};
    for (const auto &dir : user_application_dirs()) {
        const auto path = dir / (id + ".desktop");
        std::error_code ec;
        DesktopApp entry;
        if (!fs::is_regular_file(path, ec) || !parse_desktop_file(path, entry)) continue;
        if (!is_owned_shortcut(path)) return {};
        return {path.string(), reveal_app_path(entry)};
    }
    return {};
}

bool trash_or_remove_path(const std::string &path_str, std::string &error) {
    g_autoptr(GFile) file = g_file_new_for_path(path_str.c_str());
    g_autoptr(GError) failure = nullptr;
    if (g_file_trash(file, nullptr, &failure)) return true;
    std::error_code ec;
    if (fs::remove(path_str, ec) && !ec) return true;
    error = failure ? failure->message : "无法移到回收站或删除快捷方式。";
    return false;
}

bool has_system_desktop_entry(const std::string &id) {
    std::error_code ec;
    for (const auto &d : system_application_dirs()) {
        if (fs::is_regular_file(d / (id + ".desktop"), ec)) return true;
    }
    return false;
}

bool write_hidden_desktop_override(const std::string &id, const std::string &app_name, std::string &error) {
    if (id.empty() || id == "." || id == ".." || id.find('/') != std::string::npos || id.find('\0') != std::string::npos) {
        error = "无效的应用 ID。";
        return false;
    }
    const fs::path dir = user_application_dirs().front();
    std::error_code ec;
    fs::create_directories(dir, ec);
    const fs::path dest = dir / (id + ".desktop");
    std::string content = "[Desktop Entry]\nType=Application\nName=" +
                          (!app_name.empty() ? app_name : id) + "\nHidden=true\n";
    if (!write_text_file(dest.string(), content)) {
        error = "无法写入本地隐藏配置文件：" + dest.string();
        return false;
    }
    std::string out;
    int rc = 0;
    run_argv_capture({"update-desktop-database", dir.string()}, out, rc);
    return true;
}

bool trash_local_app_shortcut(const std::string &id, std::string &error) {
    error.clear();
    const auto shortcut = find_local_app_shortcut(id);
    if (shortcut.shortcut_path.empty()) {
        error = "找不到可移除的本地快捷方式。";
        return false;
    }
    if (!trash_or_remove_path(shortcut.shortcut_path, error)) return false;
    if (has_system_desktop_entry(id)) {
        std::string hide_err;
        write_hidden_desktop_override(id, id, hide_err);
    } else {
        std::string out;
        int rc = 0;
        run_argv_capture({"update-desktop-database", fs::path(shortcut.shortcut_path).parent_path().string()}, out, rc);
    }
    return true;
}

bool execute_launchpad_app_action(const std::string &id, bool remove_shortcut, std::string &feedback) {
    feedback.clear();
    if (remove_shortcut) {
        if (!find_local_app_shortcut(id).shortcut_path.empty()) {
            if (!trash_local_app_shortcut(id, feedback)) return false;
            feedback = "已将快捷方式移到回收站。";
            return true;
        }
        const auto apps = scan_all_apps();
        const auto app = std::ranges::find(apps, id, &DesktopApp::id);
        if (app == apps.end()) {
            feedback = "找不到对应的应用快捷方式。";
            return false;
        }
        if (app->wine_shortcut) {
            if (!trash_or_remove_path(app->wine_shortcut->link.string(), feedback)) return false;
            feedback = "已移除 Windows 应用快捷方式。";
            return true;
        }
        if (!write_hidden_desktop_override(id, app->name, feedback)) return false;
        feedback = "已从「我的应用」隐藏「" + app->name + "」（系统原程序仍保留）。";
        return true;
    }
    const auto apps = scan_all_apps();
    const auto app = std::ranges::find(apps, id, &DesktopApp::id);
    std::string path = app == apps.end() ? "" : reveal_app_path(*app);
    if (path.empty() && app != apps.end() && !app->desktop_file.empty()) {
        path = app->desktop_file.string();
    }
    if (path.empty()) {
        feedback = "找不到应用所在目录。";
        return false;
    }
    g_autofree char *in_path = g_find_program_in_path("spinel-files");
    const char *files_bin = (in_path && *in_path) ? in_path : "/usr/local/bin/spinel-files";
    g_autoptr(GError) error = nullptr;
    g_autoptr(GSubprocess) process = (!path.empty() && path.front() == '-')
        ? g_subprocess_new(G_SUBPROCESS_FLAGS_NONE, &error, files_bin, "--", path.c_str(), nullptr)
        : g_subprocess_new(G_SUBPROCESS_FLAGS_NONE, &error, files_bin, path.c_str(), nullptr);
    if (process) {
        std::error_code ec;
        fs::path p(path);
        fs::path dir = fs::is_directory(p, ec) ? p : p.parent_path();
        feedback = "已打开所在目录: " + dir.string();
        return true;
    }
    feedback = error ? error->message : "无法打开文件管理器。";
    return false;
}

void handle_launchpad_app_action(AppState *state, const std::string &id, bool remove_shortcut) {
    if (!state || (!state->store_view && !state->games_view) || id.empty()) return;
    std::string feedback;
    const bool ok = execute_launchpad_app_action(id, remove_shortcut, feedback);
    if (ok && remove_shortcut) push_desktop_apps(state);
    if (feedback.empty()) return;
    const std::string js = "window.__spinelLaunchpadFeedback?.(" + std::string(ok ? "true" : "false") +
                           ",\"" + json_escape(feedback) + "\");";
    if (state->store_view) eval_js(state->store_view, js);
    if (state->games_view) eval_js(state->games_view, js);
}

namespace {

void launch_desktop_entry(const DesktopApp &app) {
    if (app.wine_shortcut) {
        struct Launch { WineShortcut shortcut; std::string id, name; };
        g_autoptr(GTask) task = g_task_new(nullptr, nullptr, +[](GObject *, GAsyncResult *result, gpointer) {
            const auto &launch = *static_cast<Launch *>(g_task_get_task_data(G_TASK(result)));
            g_autoptr(GError) error = nullptr;
            g_autoptr(GSubprocess) process = G_SUBPROCESS(g_task_propagate_pointer(G_TASK(result), &error));
            if (!process && g_error_matches(error, G_IO_ERROR, G_IO_ERROR_NOT_INITIALIZED)) {
                spawn_argv_logged({"spinel-files", "--windows-runtime-run", launch.shortcut.link.string()}, "App:" + launch.id);
            } else if (!process) notify_app_launch_failure(launch.name, error ? error->message : "无法启动 Windows 快捷方式。");
        }, nullptr);
        g_task_set_task_data(task, new Launch{*app.wine_shortcut, app.id, app.name}, +[](gpointer data) { delete static_cast<Launch *>(data); });
        g_task_run_in_thread(task, +[](GTask *task, gpointer, gpointer data, GCancellable *cancel) {
            const auto &launch = *static_cast<Launch *>(data); GError *error = nullptr;
            GSubprocess *process = nullptr;
            try { process = launch_wine_shortcut(launch.shortcut, &error, cancel); }
            catch (const std::exception &failure) { g_set_error(&error, G_IO_ERROR, G_IO_ERROR_FAILED, "%s", failure.what()); }
            if (process) g_task_return_pointer(task, process, g_object_unref);
            else g_task_return_error(task, error ? error : g_error_new_literal(G_IO_ERROR, G_IO_ERROR_FAILED, "无法启动 Windows 快捷方式。"));
        });
        return;
    }
    std::vector<std::string> args;
    std::string error;
    size_t program_index = 0;
    if (!build_desktop_app_argv(app, args, error, &program_index)) {
        notify_app_launch_failure(app.name, error);
        return;
    }
    const auto lower = [](std::string text) {
        for (char &ch : text) ch = g_ascii_tolower(ch);
        return text;
    };
    const std::string bin = lower(fs::path(args[program_index]).filename().string());
    const std::string tag = "App:" + app.id;
    if (bin.find("chromium") != std::string::npos || bin.find("chrome") != std::string::npos ||
        bin.find("firefox") != std::string::npos || bin.find("brave") != std::string::npos ||
        bin.find("msedge") != std::string::npos) {
        launch_browser_command(std::move(args), tag, app.working_dir, program_index);
        return;
    }
    const std::string category = lower(app.category + " " + app.id + " " + bin);
    const bool is_game_or_bench =
        (category.find("game") != std::string::npos || category.find("benchmark") != std::string::npos ||
         category.find("gravitymark") != std::string::npos || category.find("glmark2") != std::string::npos ||
         category.find("vkcube") != std::string::npos || category.find("heroic") != std::string::npos ||
         category.find("lutris") != std::string::npos) && category.find("steam") == std::string::npos;
    if (is_game_or_bench) {
        PerfConfig perf = load_perf_config();
        sync_mangohud_config(perf);
        if (perf.mangohud != "off" && has_executable("mangohud") && bin.find("mangohud") == std::string::npos) {
            args.insert(args.begin(), "mangohud");
        }
        if (perf.gamemode && has_executable("gamemoderun") && bin.find("gamemoderun") == std::string::npos) {
            args.insert(args.begin(), "gamemoderun");
        }
    }
    auto envs = build_effective_proxy_envs();
    envs.emplace_back("XDG_CURRENT_DESKTOP", "SpinelOS:GNOME");
    // Optional standalone adapters own application-specific launch semantics.
    g_autofree char *adapter = g_find_program_in_path("spinel-app-launch");
    if (adapter) args.insert(args.begin(), {adapter, "--auto", "--"});
    spawn_argv_logged(args, tag, envs, app.working_dir);
}

} // namespace

void launch_desktop_app_file(const std::string &path) {
    DesktopApp entry;
    std::error_code ec;
    if (fs::is_regular_file(path, ec) && parse_desktop_file(path, entry, false) &&
        !entry.dbus_activatable) {
        launch_desktop_entry(entry);
        return;
    }
    g_autoptr(GDesktopAppInfo) info = g_desktop_app_info_new_from_filename(path.c_str());
    if (!info) {
        g_autofree char *filename = g_filename_display_basename(path.c_str());
        notify_app_launch_failure(entry.name.empty() ? filename : entry.name, "快捷方式已不存在或无法读取：" + path);
        return;
    }

    GAppInfo *app = G_APP_INFO(info);
    GdkDisplay *display = gdk_display_get_default();
    g_autoptr(GdkAppLaunchContext) context = display ? gdk_display_get_app_launch_context(display) : nullptr;
    if (context) {
        g_app_launch_context_setenv(G_APP_LAUNCH_CONTEXT(context), "XDG_CURRENT_DESKTOP", "SpinelOS:GNOME");
        if (const char *child_gsk = std::getenv("SPINEL_CHILD_GSK_RENDERER"); child_gsk && *child_gsk) {
            g_app_launch_context_setenv(G_APP_LAUNCH_CONTEXT(context), "GSK_RENDERER", child_gsk);
        }
        for (const auto &kv : build_effective_proxy_envs()) {
            g_app_launch_context_setenv(G_APP_LAUNCH_CONTEXT(context), kv.first.c_str(), kv.second.c_str());
        }
    }
    g_autoptr(GError) error = nullptr;
    if (!g_app_info_launch(app, nullptr, context ? G_APP_LAUNCH_CONTEXT(context) : nullptr, &error)) {
        notify_app_launch_failure(g_app_info_get_name(app), error ? error->message : "请检查应用是否仍然安装。");
    }
}

void launch_desktop_app_id(const std::string &desktop_id) {
    if (desktop_id.empty()) return;
    for (const auto &app : scan_all_apps()) {
        if (app.id == desktop_id) {
            launch_desktop_entry(app);
            return;
        }
    }
    notify_app_launch_failure(desktop_id, "找不到应用快捷方式。应用可能已移动或卸载。");
}

bool resolve_desktop_app_argv(const std::string &desktop_id, std::vector<std::string> &out_argv, std::string &error) {
    out_argv.clear();
    for (const auto &app : scan_all_apps()) {
        if (app.id != desktop_id) continue;
        return build_desktop_app_argv(app, out_argv, error);
    }
    error = "找不到应用快捷方式。应用可能已移动或卸载。";
    return false;
}

bool launch_cmd_in_sandbox(const std::string &cmd, std::string &error_out) {
    std::string c = trim_copy(cmd);
    if (c.empty()) {
        error_out = "无效的应用命令";
        return false;
    }
    std::vector<std::string> argv;
    if (c == "launch:terminal") {
        argv = {has_executable("spinel-terminal") ? "spinel-terminal" : (has_executable("ptyxis") ? "ptyxis" : "foot")};
    } else if (c == "launch:browser" || c == "launch:files") {
        g_autoptr(GAppInfo) app = c == "launch:browser" ? spinel::defaults::browser()
            : g_app_info_get_default_for_type("inode/directory", false);
        const char *id = app ? g_app_info_get_id(app) : nullptr;
        if (!id) { error_out = "未找到可用的默认应用。"; return false; }
        std::string desktop_id(id);
        if (desktop_id.ends_with(".desktop")) desktop_id.resize(desktop_id.size() - 8);
        if (!resolve_desktop_app_argv(desktop_id, argv, error_out)) return false;
    } else if (c.rfind("app:launch:", 0) == 0) {
        std::string id = c.substr(11);
        if (!resolve_desktop_app_argv(id, argv, error_out)) return false;
    } else if (c.rfind("settings:", 0) == 0 || c.rfind("store:", 0) == 0 || c.rfind("games:", 0) == 0 ||
               c.rfind("monitor:", 0) == 0 || c.rfind("logs:", 0) == 0) {
        error_out = "系统设置类窗口无需放入沙箱运行";
        return false;
    } else {
        argv = {c};
    }
    return launch_in_sandbox(argv, "", error_out);
}

void launch_sandbox_autostart_apps() {
    SandboxConfig cfg = load_sandbox_config();
    std::string err;
    for (const auto &app : cfg.apps) {
        if (!app.auto_start || app.cmd.empty()) continue;
        launch_cmd_in_sandbox(app.cmd, err);
    }
}

std::string get_wallpaper_pref() {
    std::string wp = trim_copy(read_first_line(
        (fs::path(home_dir()) / ".config/spinelos/wallpaper.conf").string(), "crystal-blue"
    ));
    if (wp != "crystal-blue" && wp != "obsidian-purple" && wp != "emerald-aurora" && wp != "amber-dusk") {
        wp = "crystal-blue";
    }
    return wp;
}

void push_wallpaper_pref(AppState *state) {
    if (!state) return;
    std::string wp = get_wallpaper_pref();
    std::string js = "window.__spinelWallpaper && window.__spinelWallpaper(\"" + wp + "\");";
    eval_js(state->desktop_view, js);
    eval_js(state->settings_view, js);
    native_shell_sync_wallpaper(state);
}

void set_wallpaper_pref(AppState *state, const std::string &theme_id) {
    if (theme_id != "crystal-blue" && theme_id != "obsidian-purple" &&
        theme_id != "emerald-aurora" && theme_id != "amber-dusk") {
        return;
    }
    fs::path wp_file = fs::path(home_dir()) / ".config/spinelos/wallpaper.conf";
    write_text_file(wp_file.string(), theme_id + "\n");
    push_wallpaper_pref(state);
}

namespace {

std::string to_lower_str(std::string s) {
    for (char &c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

std::string basename_only(const std::string &s) {
    auto pos = s.rfind('/');
    return (pos == std::string::npos) ? s : s.substr(pos + 1);
}

bool is_all_digits(const std::string &s) {
    if (s.empty()) return false;
    for (unsigned char c : s) {
        if (!std::isdigit(c)) return false;
    }
    return true;
}

std::vector<pid_t> find_user_pids_matching(const std::vector<std::string> &target_names_lower,
                                           const std::string &steam_appid_match = "") {
    std::vector<pid_t> pids;
    uid_t self_uid = getuid();
    pid_t self_pid = getpid();

    DIR *dir = opendir("/proc");
    if (!dir) return pids;
    while (dirent *ent = readdir(dir)) {
        if (!is_all_digits(ent->d_name)) continue;
        pid_t pid = static_cast<pid_t>(std::atoi(ent->d_name));
        if (pid <= 1 || pid == self_pid) continue;

        std::string pdir = std::string("/proc/") + ent->d_name;
        struct stat st{};
        if (stat(pdir.c_str(), &st) != 0 || st.st_uid != self_uid) continue;

        std::string comm = to_lower_str(trim_copy(read_first_line(pdir + "/comm", "")));
        if (is_protected_system_process(comm)) continue;

        std::string cmd0_base;
        std::string cmdline_joined;
        {
            std::string raw = read_file_noexcept(pdir + "/cmdline", 64 * 1024);
            if (!raw.empty()) {
                auto nul0 = raw.find('\0');
                std::string arg0 = (nul0 == std::string::npos) ? raw : raw.substr(0, nul0);
                cmd0_base = to_lower_str(basename_only(arg0));
                for (char &ch : raw) {
                    if (ch == '\0') ch = ' ';
                }
                cmdline_joined = raw;
            }
        }
        if (is_protected_system_process(cmd0_base)) continue;

        if (!steam_appid_match.empty()) {
            bool hit = cmdline_joined.find("AppId=" + steam_appid_match) != std::string::npos;
            if (!hit) {
                std::string env_raw = read_file_noexcept(pdir + "/environ", 256 * 1024);
                for (char &ch : env_raw) {
                    if (ch == '\0') ch = '\n';
                }
                hit = env_raw.find("STEAM_COMPAT_APP_ID=" + steam_appid_match) != std::string::npos ||
                      env_raw.find("SteamAppId=" + steam_appid_match) != std::string::npos;
            }
            if (hit) pids.push_back(pid);
            continue;
        }

        for (const auto &cand : target_names_lower) {
            if (cand.empty()) continue;
            if (comm == cand || cmd0_base == cand ||
                (cand.size() >= 15 && comm == cand.substr(0, 15))) {
                pids.push_back(pid);
                break;
            }
        }
    }
    closedir(dir);
    return pids;
}

void terminate_pids_gracefully(const std::vector<pid_t> &pids, int wait_ms = 1200) {
    if (pids.empty()) return;
    for (pid_t p : pids) kill(p, SIGTERM);
    std::this_thread::sleep_for(std::chrono::milliseconds(wait_ms));
    for (pid_t p : pids) {
        if (kill(p, 0) == 0) kill(p, SIGKILL);
    }
}

}  // namespace

bool is_protected_system_process(const std::string &proc_name) {
    std::string l = to_lower_str(basename_only(trim_copy(proc_name)));
    if (l.empty()) return true;
    static const char *kProtected[] = {
        "spinel-shell", "spinel-webui", "spinel-app-launch", "labwc", "xwayland", "systemd",
        "dbus-daemon", "dbus-broker", "pipewire", "pipewire-pulse", "wireplumber", "spinel-ime",
        "mako", "wl-clip-persist", "swayidle", "swaylock", "sshd", "sshd-session",
        "networkmanager", "bluetoothd", "bash", "zsh", "sh", "dash", "fish", "env",
        "login", "agetty", "polkitd", "polkit-gnome-authentication-agent-1",
        // Shared runtimes / container wrappers: killing by basename would kill unrelated user apps
        "python", "python3", "node", "nodejs", "deno", "bun", "java", "javaw",
        "perl", "ruby", "lua", "electron", "flatpak", "bwrap", "distrobox", "distrobox-enter",
        "podman", "docker", "wine", "wine64", "wine-preloader", "wine64-preloader",
        "wineserver", "umu-run"
    };
    for (const char *p : kProtected) {
        if (l == p) return true;
    }
    if (l.rfind("xdg-desktop-portal", 0) == 0) return true;
    if (l.rfind("python3.", 0) == 0) return true;
    if (l.rfind("electron", 0) == 0 && l.size() > 8 &&
        std::all_of(l.begin() + 8, l.end(), [](unsigned char c) { return std::isdigit(c) != 0; })) {
        return true;
    }
    return false;
}

std::vector<std::string> derive_app_quit_process_names(const std::string &app_id,
                                                       const std::string &title,
                                                       const std::string &exec_hint) {
    std::vector<std::string> names;
    auto push_unique = [&](const std::string &raw) {
        std::string n = to_lower_str(basename_only(trim_copy(raw)));
        if (n.empty() || is_protected_system_process(n)) return;
        if (std::find(names.begin(), names.end(), n) == names.end()) {
            names.push_back(std::move(n));
        }
    };

    if (!exec_hint.empty()) {
        for (const auto &tok : split_exec_args(exec_hint)) {
            std::string b = to_lower_str(basename_only(tok));
            if (b == "env" || b.find('=') != std::string::npos || (!b.empty() && b.front() == '-')) {
                continue;
            }
            push_unique(b);
            break;
        }
    }

    std::string hay = to_lower_str(spinel::window_identity::app_match_text(app_id, title));
    struct FamilyMap {
        const char *needle;
        const char *bins[4];
    };
    static const FamilyMap kFamilies[] = {
        {"steam", {"steam", "steamwebhelper", "steam-runtime-s", "srt-bwrap"}},
        {"google-chrome", {"chrome", "google-chrome", "google-chrome-stable", nullptr}},
        {"chromium", {"chromium", nullptr, nullptr, nullptr}},
        {"firefox", {"firefox", "firefox-bin", nullptr, nullptr}},
        {"discord", {"discord", "discordcanary", nullptr, nullptr}},
        {"obsproject", {"obs", nullptr, nullptr, nullptr}},
        {"telegram", {"telegram-desktop", "telegram", nullptr, nullptr}},
        {"wechat", {"wechat", nullptr, nullptr, nullptr}},
        {"heroic", {"heroic", nullptr, nullptr, nullptr}},
        {"lutris", {"lutris", nullptr, nullptr, nullptr}},
        {"qbittorrent", {"qbittorrent", nullptr, nullptr, nullptr}},
        {"libreoffice", {"soffice.bin", "oosplash", "libreoffice", nullptr}},
        {"soffice", {"soffice.bin", "oosplash", nullptr, nullptr}},
        {"code", {"code", "code-oss", nullptr, nullptr}},
        {"obsidian", {"obsidian", nullptr, nullptr, nullptr}},
        {"papers", {"papers", nullptr, nullptr, nullptr}},
        {"evince", {"evince", nullptr, nullptr, nullptr}},
        {"amberol", {"amberol", nullptr, nullptr, nullptr}},
        {"mpv", {"mpv", nullptr, nullptr, nullptr}},
        {"vlc", {"vlc", nullptr, nullptr, nullptr}},
        {"kdenlive", {"kdenlive", nullptr, nullptr, nullptr}},
        {"gimp", {"gimp", nullptr, nullptr, nullptr}},
        {"spinel-files", {"spinel-files", nullptr, nullptr, nullptr}},
        {"spinel-terminal", {"spinel-terminal", nullptr, nullptr, nullptr}},
    };
    auto matches_family = [](const std::string &hay_str, std::string_view needle) {
        if (needle == "steam" && hay_str == "steamwebhelper") return true;
        return spinel::window_identity::has_token_boundary_match(hay_str, needle);
    };
    for (const auto &fam : kFamilies) {
        if (matches_family(hay, fam.needle)) {
            for (const char *b : fam.bins) {
                if (b) push_unique(b);
            }
        }
    }

    std::string laid = to_lower_str(trim_copy(app_id));
    if (!laid.empty()) {
        auto dot = laid.rfind('.');
        std::string tail = (dot == std::string::npos) ? laid : laid.substr(dot + 1);
        push_unique(laid);
        push_unique(tail);
    }
    return names;
}

bool quit_app_processes(const std::string &app_id, const std::string &title) {
    std::string laid = to_lower_str(trim_copy(app_id));
    if (laid == "spinel-webui" || laid == "org.spinelos.webui") {
        return true;  // Individual WebUI window already closed cleanly; keeps other WebUI tabs safe
    }
    if (spinel::window_identity::is_generic_proton_app_id(laid)) {
        // The compositor has closed this window. Generic UMU IDs are shared by
        // unrelated applications; never use one to terminate Steam or a prefix.
        return true;
    }

    if (laid.rfind("steam_app_", 0) == 0) {
        std::string game_id = laid.substr(10);
        if (is_all_digits(game_id)) {
            launch_async_task("", [game_id]() {
                std::this_thread::sleep_for(std::chrono::milliseconds(300));
                auto pids = find_user_pids_matching({}, game_id);
                terminate_pids_gracefully(pids, 1200);
            });
            return true;
        }
    }

    const bool is_steam_client =
        (laid == "steam" || laid == "steamwebhelper" || laid == "com.valvesoftware.steam");
    if (is_steam_client) {
        launch_async_task("", []() {
            if (has_executable("steam")) {
                spawn_argv_detached({"steam", "-shutdown"});
                std::this_thread::sleep_for(std::chrono::milliseconds(1600));
            } else {
                std::this_thread::sleep_for(std::chrono::milliseconds(300));
            }
            auto pids = find_user_pids_matching({"steam", "steamwebhelper", "steam-runtime-s", "steam-launch-wr", "srt-bwrap"});
            terminate_pids_gracefully(pids, 900);
        });
        return true;
    }

    std::string exec_hint;
    if (!laid.empty()) {
        const auto all_apps = scan_all_apps();
        for (const auto &a : all_apps) {
            if (to_lower_str(a.id) == laid) {
                exec_hint = a.exec;
                break;
            }
        }
        if (exec_hint.empty()) {
            for (const auto &a : all_apps) {
                if (spinel::window_identity::has_token_boundary_match(to_lower_str(a.id), laid)) {
                    exec_hint = a.exec;
                    break;
                }
            }
        }
    }

    auto names = derive_app_quit_process_names(app_id, title, exec_hint);
    if (names.empty()) return false;

    launch_async_task("", [names]() {
        std::this_thread::sleep_for(std::chrono::milliseconds(350));
        auto pids = find_user_pids_matching(names);
        terminate_pids_gracefully(pids, 1100);
    });
    return true;
}
