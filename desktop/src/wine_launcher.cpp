#include "wine_launcher.hpp"
#include "icon_resolver.hpp"
#include "windows_runtime.hpp"
#include "common.hpp"
#include "temp_memory.hpp"

#include <glib/gstdio.h>

#include <fcntl.h>

#include <algorithm>
#include <sstream>
#include <fstream>
#include <set>
#include <arpa/inet.h>

namespace fs = std::filesystem;

namespace {

GSubprocess *spawn_wine(const std::vector<std::string> &args, const fs::path &working_dir,
                       bool quiet, GError **error, const fs::path &target = {}, GCancellable *cancel = nullptr) {
    g_autofree char *runner = g_find_program_in_path("spinel-windows");
    if (!runner) {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND, "缺少 SpinelOS Windows 兼容环境管理组件。");
        return nullptr;
    }
    WindowsRuntimeProfile profile;
    if (!windows_runtime_profile(target, profile, error, cancel)) return nullptr;
    if (cancel && g_cancellable_set_error_if_cancelled(cancel, error)) return nullptr;
    if (!profile.ready) {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_NOT_INITIALIZED,
                            "请先准备此应用的兼容环境。默认使用 UMU-Proton，无需安装 Steam。");
        return nullptr;
    }

    const auto flags = quiet ?
        static_cast<GSubprocessFlags>(G_SUBPROCESS_FLAGS_STDOUT_SILENCE | G_SUBPROCESS_FLAGS_STDERR_SILENCE) :
        G_SUBPROCESS_FLAGS_STDERR_MERGE;
    g_autoptr(GSubprocessLauncher) launcher = g_subprocess_launcher_new(flags);
    if (quiet) {
        g_subprocess_launcher_setenv(launcher, "WINEDEBUG", "-all", TRUE);
    } else {
        append_app_log("[Wine] " + args.front());
        const fs::path log_path = fs::path(spinel_state_dir()) / "apps.log";
        int fd = open(log_path.c_str(), O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
        if (fd >= 0) g_subprocess_launcher_take_stdout_fd(launcher, fd);
    }
    if (!working_dir.empty()) g_subprocess_launcher_set_cwd(launcher, working_dir.c_str());

    // Refresh at each entry point, including applications launched by an older
    // file-manager process whose inherited environment may no longer be current.
    for (const char *key : {"http_proxy", "https_proxy", "HTTP_PROXY", "HTTPS_PROXY",
                            "all_proxy", "ALL_PROXY", "no_proxy", "NO_PROXY"}) {
        g_subprocess_launcher_unsetenv(launcher, key);
    }
    for (const auto &[key, value] : wine_proxy_environment(collect_active_proxy_envs())) {
        g_subprocess_launcher_setenv(launcher, key.c_str(), value.c_str(), TRUE);
    }

    const std::string selected_target = target.string();
    std::vector<const char *> argv{runner, "run", "--target", selected_target.c_str(), "--"};
    for (const auto &arg : args) argv.push_back(arg.c_str());
    argv.push_back(nullptr);
    return g_subprocess_launcher_spawnv(launcher, argv.data(), error);
}

bool path_within(const fs::path &path, const fs::path &dir) {
    const fs::path relative = path.lexically_relative(dir);
    return !relative.empty() && !relative.is_absolute() && *relative.begin() != "..";
}

// Wine writes two levels of escaping: desktop-entry string syntax, then Exec quoting.
bool read_wine_shortcut(const fs::path &file, WineShortcut &shortcut) {
    g_autoptr(GKeyFile) entry = g_key_file_new();
    if (!g_key_file_load_from_file(entry, file.c_str(), G_KEY_FILE_NONE, nullptr)) return false;
    constexpr auto group = G_KEY_FILE_DESKTOP_GROUP;
    g_autofree char *type = g_key_file_get_string(entry, group, "Type", nullptr);
    if (g_strcmp0(type, "Application") != 0 ||
        g_key_file_get_boolean(entry, group, "NoDisplay", nullptr) ||
        g_key_file_get_boolean(entry, group, "Hidden", nullptr)) return false;
    g_autofree char *name = g_key_file_get_locale_string(entry, group, "Name", nullptr, nullptr);
    g_autofree char *exec = g_key_file_get_string(entry, group, "Exec", nullptr);
    g_autofree char *wm_class = g_key_file_get_string(entry, group, "StartupWMClass", nullptr);
    if (!name || !*name || !exec) return false;
    if (wm_class && *wm_class && g_ascii_strcasecmp(fs::path(wm_class).extension().c_str(), ".exe") != 0) {
        return false;
    }

    int argc = 0;
    g_auto(GStrv) argv = nullptr;
    if (!g_shell_parse_argv(exec, &argc, &argv, nullptr) || argc != 4 ||
        std::string_view(argv[0]) != "env" || !std::string_view(argv[1]).starts_with("WINEPREFIX=") ||
        std::string_view(argv[2]) != "wine" || g_ascii_strncasecmp(argv[3], "C:\\", 3) != 0) return false;
    const fs::path prefix = fs::path(argv[1] + 11).lexically_normal();
    if (!is_spinel_windows_prefix(prefix)) return false;
    std::error_code ec;
    const fs::path drive = fs::canonical(prefix / "drive_c", ec);
    if (ec) return false;

    std::string relative = argv[3] + 3;
    std::replace(relative.begin(), relative.end(), '\\', '/');
    const fs::path link = fs::canonical(drive / relative, ec);
    if (ec || !path_within(link, drive) || g_ascii_strcasecmp(link.extension().c_str(), ".lnk") != 0 ||
        !fs::is_regular_file(link, ec)) return false;

    g_autofree char *workdir = g_key_file_get_string(entry, group, "Path", nullptr);
    if (workdir && *workdir) {
        const fs::path dir = fs::canonical(workdir, ec);
        if (!ec && path_within(dir, drive) && fs::is_directory(dir, ec)) shortcut.working_dir = dir;
    }
    g_autofree char *icon = g_key_file_get_string(entry, group, "Icon", nullptr);
    if (icon) shortcut.icon = icon;
    if (wm_class) shortcut.wm_class = wm_class;
    shortcut.name = name;
    shortcut.link = link;
    if (shortcut.icon.empty() || spinel::icons::resolve_icon_path(shortcut.icon).empty()) {
        spinel::icons::WindowsLinkInfo link_info;
        std::string extracted = spinel::icons::resolve_windows_lnk_icon(link, drive, &link_info);
        if (!extracted.empty()) shortcut.icon = std::move(extracted);
        if (shortcut.wm_class.empty() && !link_info.wm_class.empty()) shortcut.wm_class = std::move(link_info.wm_class);
        if (shortcut.working_dir.empty() && !link_info.working_dir.empty()) shortcut.working_dir = std::move(link_info.working_dir);
    }
    return true;
}

std::string match_name(const std::string &name) {
    g_autofree char *folded = g_utf8_casefold(name.c_str(), -1);
    std::string result;
    for (const char *p = folded; *p; p = g_utf8_next_char(p)) {
        if (g_unichar_isalnum(g_utf8_get_char(p)) || *p == '+' || *p == '#') {
            result.append(p, g_utf8_next_char(p) - p);
        }
    }
    return result;
}

std::string decode_registry_string(std::string_view value) {
    std::string result;
    auto hex_unit = [&](size_t at) -> int {
        if (at + 6 > value.size() || value[at] != '\\' || value[at + 1] != 'x') return -1;
        int unit = 0;
        for (size_t j = at + 2; j < at + 6; ++j) {
            const int digit = g_ascii_xdigit_value(value[j]);
            if (digit < 0) return -1;
            unit = unit * 16 + digit;
        }
        return unit;
    };
    for (size_t i = 0; i < value.size();) {
        if (const int unit = hex_unit(i); unit >= 0) {
            gunichar codepoint = unit;
            i += 6;
            if (unit >= 0xd800 && unit <= 0xdbff) {
                const int low = hex_unit(i);
                if (low >= 0xdc00 && low <= 0xdfff) {
                    codepoint = 0x10000 + ((unit - 0xd800) << 10) + low - 0xdc00;
                    i += 6;
                } else codepoint = 0xfffd;
            }
            if (!g_unichar_validate(codepoint) || codepoint == 0) codepoint = 0xfffd;
            char utf8[6];
            result.append(utf8, g_unichar_to_utf8(codepoint, utf8));
        } else if (value[i] == '\\' && i + 1 < value.size()) {
            const char escaped = value[i + 1];
            if (escaped == '\\' || escaped == '"') { result += escaped; i += 2; }
            else if (escaped == 'n' || escaped == 'r' || escaped == 't') {
                result += escaped == 'n' ? '\n' : escaped == 'r' ? '\r' : '\t';
                i += 2;
            } else result += value[i++];
        } else result += value[i++];
    }
    return result;
}

std::string registry_display_name(const std::string &value) {
    if (value.size() >= 2 && value.front() == '"' && value.back() == '"') {
        return trim_copy(decode_registry_string(std::string_view(value).substr(1, value.size() - 2)));
    }
    if (!value.starts_with("hex(2):") && !value.starts_with("hex(1):")) return {};
    std::string bytes;
    std::istringstream pieces(value.substr(7));
    for (std::string piece; std::getline(pieces, piece, ',');) {
        piece = trim_copy(piece);
        if (piece.size() != 2 || !g_ascii_isxdigit(piece[0]) || !g_ascii_isxdigit(piece[1])) return {};
        bytes += static_cast<char>((g_ascii_xdigit_value(piece[0]) << 4) | g_ascii_xdigit_value(piece[1]));
    }
    if (bytes.size() % 2 || bytes.size() < 2) return {};
    if (bytes.ends_with(std::string_view("\0\0", 2))) bytes.resize(bytes.size() - 2);
    g_autofree char *name = g_convert(bytes.data(), bytes.size(), "UTF-8", "UTF-16LE", nullptr, nullptr, nullptr);
    return name ? trim_copy(name) : "";
}

} // namespace

bool is_windows_executable(const fs::path &path) {
    std::error_code ec;
    const auto extension = path.extension().string();
    constexpr const char *extensions[] = {".exe", ".bat", ".cmd", ".msi", ".lnk"};
    const bool supported = std::any_of(std::begin(extensions), std::end(extensions),
        [&](const char *value) { return g_ascii_strcasecmp(extension.c_str(), value) == 0; });
    return supported && fs::is_regular_file(path, ec);
}

std::vector<std::pair<std::string, std::string>> wine_proxy_environment(
    const std::vector<std::pair<std::string, std::string>> &proxy_env) {
    auto value = [&](const char *key) {
        for (const auto &entry : proxy_env) if (entry.first == key) return entry.second;
        return std::string{};
    };
    auto endpoint = [](const std::string &url, bool socks) -> std::string {
        g_autoptr(GUri) uri = g_uri_parse(url.c_str(), G_URI_FLAGS_NONE, nullptr);
        if (!uri || !g_uri_get_host(uri) || g_uri_get_userinfo(uri)) return {};
        std::string scheme = g_uri_get_scheme(uri) ? g_uri_get_scheme(uri) : "";
        if (socks ? (scheme != "socks5" && scheme != "socks5h" && scheme != "socks4")
                  : (scheme != "http")) return {};
        int port = g_uri_get_port(uri);
        if (port < 0) port = socks ? 1080 : 80;
        if (port <= 0 || port > 65535) return {};
        std::string host = g_uri_get_host(uri);
        if (host.find(':') != std::string::npos) host = "[" + host + "]";
        return host + ":" + std::to_string(port);
    };
    std::string http = endpoint(value("http_proxy"), false);
    std::string socks = endpoint(value("all_proxy"), true);
    std::string server;
    if (!http.empty()) server = "http=" + http + ";https=" + http;
    if (!socks.empty()) server += (server.empty() ? "" : ";") + std::string("socks=") + socks;
    std::string bypass;
    std::istringstream input(value("no_proxy"));
    for (std::string item; std::getline(input, item, ',');) {
        item = trim_copy(item);
        auto slash = item.find('/');
        if (slash != std::string::npos) {
            in_addr address{};
            std::string bits = item.substr(slash + 1);
            if (inet_pton(AF_INET, item.substr(0, slash).c_str(), &address) != 1 ||
                (bits != "8" && bits != "16" && bits != "24" && bits != "32")) continue;
            int keep = std::stoi(bits) / 8;
            uint32_t ip = ntohl(address.s_addr);
            item.clear();
            for (int i = 0; i < 4; ++i) {
                if (i) item += '.';
                item += i < keep ? std::to_string((ip >> (24 - 8 * i)) & 255) : "*";
            }
        } else if (!item.empty() && item.front() == '.') {
            item = "*" + item;
        }
        if (item.empty()) continue;
        if (!bypass.empty()) bypass += ';';
        bypass += item;
    }
    auto blob = [](uint32_t magic, const std::string &proxy, const std::string &bypass, bool wininet) {
        std::string bytes;
        auto word = [&](uint32_t n) {
            for (int i = 0; i < 4; ++i) bytes += static_cast<char>((n >> (8 * i)) & 255);
        };
        word(magic);
        word(0);
        word(proxy.empty() ? 1 : (wininet ? 3 : 2));
        word(static_cast<uint32_t>(proxy.size()));
        bytes += proxy;
        word(static_cast<uint32_t>(bypass.size()));
        bytes += bypass;
        if (wininet) { word(0); bytes.append(32, '\0'); }
        static const char *hex = "0123456789abcdef";
        std::string encoded;
        for (unsigned char byte : bytes) {
            encoded += hex[byte >> 4];
            encoded += hex[byte & 15];
        }
        return encoded;
    };
    auto result = proxy_env;
    result.emplace_back("SPINEL_WINE_PROXY_ENABLED", server.empty() ? "0" : "1");
    result.emplace_back("SPINEL_WINE_PROXY_SERVER", server);
    result.emplace_back("SPINEL_WINE_PROXY_BYPASS", server.empty() ? "" : bypass);
    result.emplace_back("SPINEL_WINE_PROXY_WININET", blob(0x46, server, server.empty() ? "" : bypass, true));
    result.emplace_back("SPINEL_WINE_PROXY_WINHTTP", blob(0x18, http, http.empty() ? "" : bypass, false));
    result.emplace_back("SPINEL_WINE_PROXY_BOOT", trim_copy(read_first_line("/proc/sys/kernel/random/boot_id", "")));
    result.emplace_back("SPINEL_WINE_PROXY_GENERATION", std::to_string(g_get_monotonic_time()));
    return result;
}

void sync_wine_proxy_settings() {
    if (!has_executable("spinel-windows")) return;
    g_autoptr(GError) error = nullptr;
    g_autoptr(GSubprocessLauncher) launcher = g_subprocess_launcher_new(
        static_cast<GSubprocessFlags>(G_SUBPROCESS_FLAGS_STDOUT_SILENCE | G_SUBPROCESS_FLAGS_STDERR_SILENCE));
    for (const auto &[key, value] : wine_proxy_environment(collect_active_proxy_envs()))
        g_subprocess_launcher_setenv(launcher, key.c_str(), value.c_str(), TRUE);
    g_autoptr(GSubprocess) process = g_subprocess_launcher_spawn(launcher, &error, "spinel-windows", "sync-proxy", nullptr);
    if (!process && error) append_app_log(std::string("[Wine] 代理同步失败: ") + error->message);
}

bool wine_is_available() {
    return has_executable("spinel-windows");
}

GSubprocess *launch_windows_executable(const fs::path &path, GError **error, GCancellable *cancel) {
    if (!is_windows_executable(path)) {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
                            "请选择 Windows EXE、BAT、CMD、MSI 或 LNK 文件。");
        return nullptr;
    }

    std::error_code ec;
    const fs::path executable = fs::canonical(path, ec);
    if (ec) {
        g_set_error(error, G_IO_ERROR, G_IO_ERROR_FAILED, "无法读取目标路径：%s", ec.message().c_str());
        return nullptr;
    }
    return spawn_wine({executable.string()}, executable.parent_path(), false, error, executable, cancel);
}

fs::path spinel_wine_prefix() {
    return fs::path(g_get_user_data_dir()) / "spinelos" / "wine-prefix";
}

std::vector<WineShortcut> list_wine_shortcuts(GCancellable *cancel, GError **error) {
    std::vector<WineShortcut> shortcuts;
    std::error_code ec;
    const fs::path entries = fs::path(g_get_user_data_dir()) / "applications" / "wine";
    for (fs::recursive_directory_iterator it(entries, fs::directory_options::skip_permission_denied, ec), end;
         !ec && it != end; it.increment(ec)) {
        if (cancel && g_cancellable_set_error_if_cancelled(cancel, error)) return {};
        if (it->path().extension() != ".desktop") continue;
        std::error_code stat_error;
        if (!it->is_regular_file(stat_error)) continue;
        WineShortcut app;
        if (!read_wine_shortcut(it->path(), app)) continue;
        const fs::path relative = it->path().lexically_relative(entries);
        app.id = "wine:" + relative.string();
        if (relative.parent_path() != "Programs") app.folder = relative.parent_path().filename().string();
        shortcuts.push_back(std::move(app));
    }
    // Proton can disable winemenubuilder. Read installer-created Start Menu
    // links directly so applications remain discoverable without that helper.
    std::set<fs::path> seen;
    for (const auto &shortcut : shortcuts) seen.insert(shortcut.link);
    // Shortcut discovery only needs managed prefix directories, not engine
    // readiness. Keep launcher/Dock scans free of Python subprocess queries.
    std::vector<fs::path> prefixes{spinel_wine_prefix()};
    const auto managed = fs::path(g_get_user_data_dir()) / "spinelos/windows/apps";
    ec.clear();
    for (fs::directory_iterator it(managed, fs::directory_options::skip_permission_denied, ec), end;
         !ec && it != end; it.increment(ec)) {
        if (cancel && g_cancellable_set_error_if_cancelled(cancel, error)) return {};
        if (is_spinel_windows_prefix(it->path())) prefixes.push_back(it->path());
    }
    std::set<fs::path> scanned;
    for (const auto &prefix : prefixes) {
        if (!scanned.insert(prefix).second) continue;
        ec.clear();
        const fs::path drive = fs::canonical(prefix / "drive_c", ec);
        if (ec) continue;
        std::vector<fs::path> menus{drive / "ProgramData/Microsoft/Windows/Start Menu/Programs"};
        ec.clear();
        for (fs::directory_iterator user(drive / "users", fs::directory_options::skip_permission_denied, ec), end;
             !ec && user != end; user.increment(ec))
            menus.push_back(user->path() / "AppData/Roaming/Microsoft/Windows/Start Menu/Programs");
        for (const auto &menu : menus) {
            ec.clear();
            for (fs::recursive_directory_iterator it(menu, fs::directory_options::skip_permission_denied, ec), end;
                 !ec && it != end; it.increment(ec)) {
                if (cancel && g_cancellable_set_error_if_cancelled(cancel, error)) return {};
                if (g_ascii_strcasecmp(it->path().extension().c_str(), ".lnk") != 0) continue;
                std::error_code link_error;
                const fs::path link = fs::canonical(it->path(), link_error);
                if (link_error || !path_within(link, drive) || !fs::is_regular_file(link, link_error) || !seen.insert(link).second) continue;
                WineShortcut shortcut;
                g_autofree char *hash = g_compute_checksum_for_string(G_CHECKSUM_SHA256, link.c_str(), -1);
                shortcut.id = "wine:windows/" + std::string(hash);
                shortcut.name = link.stem().string();
                shortcut.folder = link.parent_path().filename().string();
                shortcut.link = link;
                spinel::icons::WindowsLinkInfo link_info;
                std::string extracted = spinel::icons::resolve_windows_lnk_icon(link, drive, &link_info);
                if (!extracted.empty()) shortcut.icon = std::move(extracted);
                if (!link_info.wm_class.empty()) shortcut.wm_class = std::move(link_info.wm_class);
                if (!link_info.working_dir.empty()) shortcut.working_dir = std::move(link_info.working_dir);
                shortcuts.push_back(std::move(shortcut));
            }
        }
    }
    std::ranges::sort(shortcuts, {}, &WineShortcut::id);
    return shortcuts;
}

GSubprocess *launch_wine_shortcut(const WineShortcut &shortcut, GError **error, GCancellable *cancel) {
    return spawn_wine({"start", "/unix", shortcut.link.string()}, shortcut.working_dir, false, error, shortcut.link, cancel);
}

std::vector<WineInstalledApp> parse_wine_uninstall_registry(std::string_view text, std::string_view root) {
    std::vector<WineInstalledApp> apps;
    const std::string prefix = "[" + std::string(root) + "\\";
    WineInstalledApp current;
    bool system_component = false;
    bool has_uninstaller = false;
    auto add_current = [&] {
        // These are prefix implementation dependencies, not independently
        // launchable user applications. Keep their files and registrations.
        const bool runtime_component = g_ascii_strncasecmp(current.name.c_str(), "Wine Mono ", 10) == 0 ||
                                       g_ascii_strncasecmp(current.name.c_str(), "Wine Gecko", 10) == 0;
        if (!current.key.empty() && !current.name.empty() && !system_component && !runtime_component && has_uninstaller) {
            apps.push_back(std::move(current));
        }
    };
    std::istringstream lines{std::string(text)};
    for (std::string line; std::getline(lines, line);) {
        line = trim_copy(line);
        if (line.starts_with("[")) {
            add_current();
            current = {};
            system_component = false;
            has_uninstaller = false;
            if (line.ends_with("]") && g_ascii_strncasecmp(line.c_str(), prefix.c_str(), prefix.size()) == 0) {
                std::string key = line.substr(prefix.size(), line.size() - prefix.size() - 1);
                if (key.find('\\') == std::string::npos) current.key = std::move(key);
            }
        } else if (!current.key.empty()) {
            while (line.ends_with("\\")) {
                std::string next;
                if (!std::getline(lines, next)) break;
                line.pop_back();
                line += trim_copy(next);
            }
            const auto split = line.find('=');
            if (split == std::string::npos) continue;
            const std::string name = line.substr(0, split);
            const std::string value = line.substr(split + 1);
            if (g_ascii_strcasecmp(name.c_str(), "\"DisplayName\"") == 0) {
                current.name = registry_display_name(value);
            } else if (g_ascii_strcasecmp(name.c_str(), "\"DisplayIcon\"") == 0) {
                current.display_icon = registry_display_name(value);
            } else if (g_ascii_strcasecmp(name.c_str(), "\"SystemComponent\"") == 0) {
                system_component = value == "dword:00000001";
            } else if (g_ascii_strcasecmp(name.c_str(), "\"UninstallString\"") == 0 ||
                       (g_ascii_strcasecmp(name.c_str(), "\"WindowsInstaller\"") == 0 && value == "dword:00000001")) {
                has_uninstaller = true;
            }
        }
    }
    add_current();
    return apps;
}

bool list_wine_installed_apps(std::vector<WineInstalledApp> &apps, GError **error, GCancellable *cancel) {
    // Read Wine's UTF-8 registry snapshots without booting a runtime, installing
    // components or exporting branches through Windows during a list refresh.
    auto profiles = windows_runtime_profiles(cancel, error);
    if (error && *error) return false;
    profiles.push_back({"legacy", "", "umu", "", {}, spinel_wine_prefix(), false});
    std::set<fs::path> seen;
    for (const auto &profile : profiles) {
        if (cancel && g_cancellable_set_error_if_cancelled(cancel, error)) return false;
        if (!seen.insert(profile.prefix).second) continue;
        const size_t before = apps.size();
        for (const auto &name : {"system.reg", "user.reg"}) {
            const fs::path file = profile.prefix / name;
            std::error_code ec;
            if (!fs::exists(file, ec)) continue;
            std::ifstream input(file);
            if (!input) {
                g_set_error(error, G_IO_ERROR, G_IO_ERROR_FAILED, "无法读取 Windows 应用注册表：%s", file.c_str());
                return false;
            }
            const std::string hive = std::string(name) == "system.reg" ? "HKEY_LOCAL_MACHINE" : "HKEY_CURRENT_USER";
            std::string text;
            for (std::string line; std::getline(input, line);) {
                if (cancel && g_cancellable_set_error_if_cancelled(cancel, error)) return false;
                if (line.starts_with("[")) {
                    const size_t end = line.find(']');
                    if (end == std::string::npos) continue;
                    const auto section = decode_registry_string(std::string_view(line).substr(1, end - 1));
                    line = "[" + hive + "\\" + section + "]";
                }
                text += line + "\n";
            }
            for (const auto &branch : {"Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall",
                                      "Software\\Wow6432Node\\Microsoft\\Windows\\CurrentVersion\\Uninstall"}) {
                auto entries = parse_wine_uninstall_registry(text, hive + "\\" + branch);
                for (auto &entry : entries) {
                    if (profile.prefix == spinel_wine_prefix() && std::ranges::any_of(profiles, [&](const auto &managed) {
                            return managed.prefix != profile.prefix && !managed.target.empty() &&
                                   path_within(managed.target, profile.prefix / "drive_c") &&
                                   match_name(managed.name) == match_name(entry.name);
                        })) continue;
                    entry.target = profile.prefix == spinel_wine_prefix() ? fs::path{} : profile.target;
                    entry.prefix = profile.prefix;
                    apps.push_back(std::move(entry));
                }
            }
        }
        if (apps.size() == before && !profile.target.empty())
            apps.push_back({{}, profile.name, profile.target, profile.prefix, {}});
    }
    std::ranges::sort(apps, [](const auto &left, const auto &right) {
        return g_utf8_collate(left.name.c_str(), right.name.c_str()) < 0;
    });
    return true;
}

const WineShortcut *find_wine_app_shortcut(const WineInstalledApp &app, const std::vector<WineShortcut> &shortcuts) {
    const std::string app_name = match_name(app.name);
    const std::string key = g_utf8_validate(app.key.c_str(), -1, nullptr) ? match_name(app.key) : "";
    int best_score = 0;
    const WineShortcut *best = nullptr;
    for (const auto &shortcut : shortcuts) {
        if (!app.prefix.empty() && !path_within(shortcut.link, app.prefix / "drive_c")) continue;
        const std::string name = match_name(shortcut.name);
        const std::string folder = match_name(shortcut.folder);
        if (name.empty() || name.starts_with("uninstall") || name.starts_with("卸载") ||
            name.ends_with("uninstall") || name.ends_with("卸载")) continue;
        int score = 0;
        if (name == app_name || (!key.empty() && name == key)) score = 3;
        else if (!folder.empty() && (folder == key || folder == app_name) && name.starts_with(folder)) score = 2;
        else if (name.size() >= 3 && app_name.starts_with(name)) score = 1;
        if (!score || score < best_score) continue;
        best = score > best_score ? &shortcut : nullptr;
        best_score = score;
    }
    return best;
}

GSubprocess *uninstall_wine_app(const std::string &key, GError **error, const fs::path &target, GCancellable *cancel) {
    return spawn_wine({"uninstaller", "--remove", key}, {}, false, error, target, cancel);
}
