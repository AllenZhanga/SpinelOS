#include "default_apps.hpp"
#include "system_control.hpp"
#include "sys_internal.hpp"
#include "ai/os_atomics.hpp"
#include "common.hpp"
#include "native_shell.hpp"
#include "steam_library.hpp"
#include "wine_launcher.hpp"

#include <arpa/inet.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <sstream>
#include <thread>
#include <vector>

namespace fs = std::filesystem;

namespace {

struct JsIdleCall {
    AppState *state;
    std::string script;
    bool also_bar = false;
};

gboolean run_js_idle(gpointer data) {
    std::unique_ptr<JsIdleCall> call(static_cast<JsIdleCall *>(data));
    if (!call->state || call->state->shutting_down.load()) return G_SOURCE_REMOVE;
    eval_js(call->state->settings_view, call->script);
    eval_js(call->state->monitor_view, call->script);
    if (call->also_bar) {
        eval_js(call->state->bar_view, call->script);
        eval_js(call->state->desktop_view, call->script);
    }
    return G_SOURCE_REMOVE;
}

std::vector<std::string> split_nmcli_escaped(const std::string &line) {
    std::vector<std::string> out;
    std::string cur;
    for (size_t i = 0; i < line.size(); ++i) {
        if (line[i] == '\\' && i + 1 < line.size()) {
            cur += line[i + 1];
            ++i;
        } else if (line[i] == ':') {
            out.push_back(std::move(cur));
            cur.clear();
        } else {
            cur += line[i];
        }
    }
    out.push_back(std::move(cur));
    return out;
}

bool is_valid_iface(const std::string &s) {
    if (s.empty() || s.size() > 32) return false;
    for (char ch : s) {
        unsigned char c = static_cast<unsigned char>(ch);
        if (!std::isalnum(c) && c != '_' && c != '-' && c != '.') return false;
    }
    return true;
}

bool is_valid_mac(const std::string &s) {
    if (s.size() != 17) return false;
    for (size_t i = 0; i < 17; ++i) {
        if (i % 3 == 2) {
            if (s[i] != ':') return false;
        } else if (!std::isxdigit(static_cast<unsigned char>(s[i]))) {
            return false;
        }
    }
    return true;
}

bool is_valid_proxy_url(const std::string &s) {
    if (s.empty()) return true;
    if (s.size() > 256) return false;
    bool ok_scheme = s.rfind("http://", 0) == 0 || s.rfind("https://", 0) == 0 ||
                     s.rfind("socks5://", 0) == 0 || s.rfind("socks5h://", 0) == 0 ||
                     s.rfind("socks4://", 0) == 0;
    if (!ok_scheme) return false;
    for (char ch : s) {
        unsigned char c = static_cast<unsigned char>(ch);
        if (c <= 0x20 || c == '"' || c == '\'' || c == '\\' || c == ';') return false;
    }
    return true;
}

std::string sanitize_no_proxy(const std::string &s) {
    std::string out;
    out.reserve(s.size());
    for (char ch : s) {
        unsigned char c = static_cast<unsigned char>(ch);
        if (std::isalnum(c) || c == ',' || c == '.' || c == ':' || c == '/' || c == '-' || c == '_') {
            out += ch;
        }
    }
    return out;
}

std::string detect_gpu_summary() {
    static std::once_flag gpu_once;
    static std::string cached_gpu;
    std::call_once(gpu_once, []() {
        std::string out;
        int rc = 1;
        if (run_argv_capture({"lspci", "-mm"}, out, rc) && rc == 0) {
            for (const auto &line : split_lines(out)) {
                if (line.find("\"VGA") == std::string::npos &&
                    line.find("\"3D") == std::string::npos &&
                    line.find("\"Display") == std::string::npos) {
                    continue;
                }
                // lspci -mm quotes fields: slot "Class" "Vendor" "Device" ...
                std::vector<std::string> quoted;
                size_t pos = 0;
                while ((pos = line.find('"', pos)) != std::string::npos) {
                    size_t end = line.find('"', pos + 1);
                    if (end == std::string::npos) break;
                    quoted.push_back(line.substr(pos + 1, end - pos - 1));
                    pos = end + 1;
                }
                if (quoted.size() >= 3 && !quoted[2].empty()) {
                    cached_gpu = quoted[2];
                    break;
                }
            }
        }
        if (cached_gpu.empty()) cached_gpu = "Generic DRM/Mesa";
    });
    return cached_gpu;
}

std::string collapse_spaces(const std::string &raw) {
    std::string out;
    bool prev_space = false;
    for (unsigned char c : raw) {
        if (std::isspace(c)) {
            if (!out.empty() && !prev_space) out.push_back(' ');
            prev_space = true;
        } else {
            out.push_back(static_cast<char>(c));
            prev_space = false;
        }
    }
    if (!out.empty() && out.back() == ' ') out.pop_back();
    return out;
}

std::string ascii_lower(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    return s;
}

bool is_dmi_placeholder(const std::string &value) {
    std::string low = ascii_lower(trim_copy(value));
    return low.empty() || low == "to be filled by o.e.m." || low == "default string" ||
           low == "system product name" || low == "system manufacturer" ||
           low == "not specified" || low == "none" || low == "n/a";
}

std::string detect_cpu_summary() {
    std::string model;
    std::ifstream ifs("/proc/cpuinfo");
    std::string line;
    while (std::getline(ifs, line)) {
        if (line.rfind("model name", 0) == 0) {
            auto colon = line.find(':');
            if (colon != std::string::npos) {
                model = collapse_spaces(line.substr(colon + 1));
                break;
            }
        }
    }
    if (model.empty()) model = "x86_64 Processor";
    unsigned threads = std::thread::hardware_concurrency();
    if (threads > 0) model += " (" + std::to_string(threads) + " 线程)";
    return model;
}

std::string detect_board_summary() {
    auto join_pair = [](const std::string &vendor, const std::string &name) -> std::string {
        std::string v = is_dmi_placeholder(vendor) ? "" : collapse_spaces(vendor);
        std::string n = is_dmi_placeholder(name) ? "" : collapse_spaces(name);
        if (!v.empty() && !n.empty()) {
            std::string lv = ascii_lower(v), ln = ascii_lower(n);
            return ln.rfind(lv, 0) == 0 ? n : (v + " " + n);
        }
        return !n.empty() ? n : v;
    };
    std::string board = join_pair(
        read_first_line("/sys/devices/virtual/dmi/id/board_vendor", ""),
        read_first_line("/sys/devices/virtual/dmi/id/board_name", ""));
    if (!board.empty()) return board;
    std::string product = join_pair(
        read_first_line("/sys/devices/virtual/dmi/id/sys_vendor", ""),
        read_first_line("/sys/devices/virtual/dmi/id/product_name", ""));
    return product.empty() ? "标准 x86_64 主板" : product;
}

std::string detect_mem_total_summary() {
    std::ifstream ifs("/proc/meminfo");
    std::string line;
    while (std::getline(ifs, line)) {
        if (line.rfind("MemTotal:", 0) == 0) {
            unsigned long long kb = 0;
            std::istringstream ss(line.substr(9));
            if (ss >> kb && kb > 0) {
                double gib = static_cast<double>(kb) / (1024.0 * 1024.0);
                std::ostringstream out;
                out.setf(std::ios::fixed);
                out.precision(gib >= 10.0 ? 1 : 2);
                out << gib << " GiB";
                return out.str();
            }
            break;
        }
    }
    return "--";
}

std::string detect_root_fs_summary() {
    std::ifstream ifs("/proc/mounts");
    std::string line;
    std::string fallback;
    while (std::getline(ifs, line)) {
        std::istringstream ss(line);
        std::string src, target, fstype;
        if (!(ss >> src >> target >> fstype)) continue;
        if (target != "/") continue;
        std::string summary = fstype + " (" + src + ")";
        if (fstype != "rootfs" && src != "rootfs") return summary;
        if (fallback.empty()) fallback = summary;
    }
    return fallback.empty() ? "unknown" : fallback;
}

std::string detect_hostname_summary() {
    std::string host = trim_copy(read_first_line("/proc/sys/kernel/hostname", ""));
    return host.empty() ? "spinelos" : host;
}

std::string detect_network_status() {
    std::error_code ec;
    fs::path net_dir("/sys/class/net");
    if (!fs::is_directory(net_dir, ec)) return "Offline";
    for (const auto &entry : fs::directory_iterator(net_dir, ec)) {
        std::string iface = entry.path().filename().string();
        if (iface == "lo" || iface.rfind("veth", 0) == 0 || iface.rfind("docker", 0) == 0 || iface.rfind("br-", 0) == 0) {
            continue;
        }
        std::string oper = trim_copy(read_first_line((entry.path() / "operstate").string(), ""));
        std::string carrier = trim_copy(read_first_line((entry.path() / "carrier").string(), ""));
        if (oper == "up" || carrier == "1") {
            bool is_wifi = fs::exists(entry.path() / "wireless", ec) || iface.rfind("wl", 0) == 0;
            return iface + (is_wifi ? " (wifi)" : " (ethernet)");
        }
    }
    return "Offline";
}

bool detect_low_fx_mode() {
    std::error_code ec;
    fs::path drm_dir("/sys/class/drm");
    if (!fs::is_directory(drm_dir, ec)) return true;

    for (const auto &entry : fs::directory_iterator(drm_dir, ec)) {
        std::string name = entry.path().filename().string();
        if (name.rfind("card", 0) != 0 || name.find('-') != std::string::npos) continue;
        std::string vendor = trim_copy(read_first_line((entry.path() / "device/vendor").string(), ""));
        if (vendor == "0x10de" || vendor == "0x1002" || vendor == "0x8086") {
            return false;  // Real NVIDIA, AMD, or Intel GPU present
        }
    }
    return true;
}

}  // namespace

void sync_mangohud_config(const PerfConfig &cfg) {
    std::error_code ec;
    fs::path mh_dir = fs::path(home_dir()) / ".config/MangoHud";
    fs::create_directories(mh_dir, ec);
    std::ofstream ofs(mh_dir / "MangoHud.conf");
    if (!ofs.is_open()) return;

    ofs << "# Managed by SpinelOS Performance Control\n";
    if (cfg.mangohud == "off") {
        ofs << "no_display\n";
        ofs << "toggle_hud=Shift_R+F12\n";
        return;
    }
    ofs << "position=top-left\n";
    ofs << "background_alpha=0.45\n";
    ofs << "font_size=20\n";
    ofs << "toggle_hud=Shift_R+F12\n";
    ofs << "fps\n";
    ofs << "gpu_stats\n";
    ofs << "gpu_temp\n";
    ofs << "cpu_stats\n";
    ofs << "cpu_temp\n";
    if (cfg.mangohud == "full") {
        ofs << "frametime=1\n";
        ofs << "frame_timing=1\n";
        ofs << "ram\n";
        ofs << "vram\n";
        ofs << "gamemode\n";
    } else {
        ofs << "frametime=0\n";
        ofs << "legacy_layout=0\n";
        ofs << "horizontal\n";
    }
}

namespace sys_internal {

fs::path config_dir() {
    return fs::path(home_dir()) / ".config/spinelos";
}

void post_js_to_main(AppState *state, std::string script, bool also_bar) {
    if (!state || state->shutting_down.load()) return;
    g_idle_add(run_js_idle, new JsIdleCall{state, std::move(script), also_bar});
}

std::string detect_mem_usage(int *used_mb_out) {
    std::ifstream ifs("/proc/meminfo");
    if (!ifs.is_open()) return "N/A";
    long total_kb = 0;
    long avail_kb = 0;
    std::string key;
    long val = 0;
    std::string unit;
    while (ifs >> key >> val >> unit) {
        if (key == "MemTotal:") total_kb = val;
        else if (key == "MemAvailable:") avail_kb = val;
    }
    if (total_kb <= 0) return "N/A";
    long used_mb = (total_kb - avail_kb) / 1024;
    long total_mb = total_kb / 1024;
    if (used_mb_out) *used_mb_out = static_cast<int>(used_mb);
    std::ostringstream oss;
    oss << used_mb << " / " << total_mb << " MB";
    return oss.str();
}

}  // namespace sys_internal

PerfConfig load_perf_config() {
    PerfConfig cfg;
    std::ifstream ifs(sys_internal::config_dir() / "perf.conf");
    if (!ifs.is_open()) return cfg;

    std::string line;
    while (std::getline(ifs, line)) {
        auto eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string k = trim_copy(line.substr(0, eq));
        std::string v = trim_copy(line.substr(eq + 1));
        if (k == "mangohud" && (v == "off" || v == "compact" || v == "full")) cfg.mangohud = v;
        else if (k == "fps_limit") {
            int fps = std::atoi(v.c_str());
            if (fps == 0 || fps == 60 || fps == 90 || fps == 120 || fps == 144) cfg.fps_limit = fps;
        } else if (k == "fsr") cfg.fsr = (v == "true");
        else if (k == "gamemode") cfg.gamemode = (v == "true");
        else if (k == "render_res" && (v == "native" || v == "720p" || v == "900p" || v == "1080p")) {
            cfg.render_res = v;
        }
    }
    return cfg;
}

ProxyConfig load_proxy_config() {
    ProxyConfig cfg;
    std::ifstream ifs(sys_internal::config_dir() / "proxy.conf");
    if (!ifs.is_open()) return cfg;
    std::string line;
    while (std::getline(ifs, line)) {
        auto eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string k = trim_copy(line.substr(0, eq));
        std::string v = trim_copy(line.substr(eq + 1));
        if (k == "enabled") cfg.enabled = (v == "true" || v == "1");
        else if (k == "http_proxy" && is_valid_proxy_url(v)) cfg.http_proxy = v;
        else if (k == "socks_proxy" && is_valid_proxy_url(v)) cfg.socks_proxy = v;
        else if (k == "no_proxy") {
            std::string clean = sanitize_no_proxy(v);
            if (!clean.empty()) cfg.no_proxy = clean;
        }
    }
    return cfg;
}

void sync_gsettings_proxy(const ProxyConfig &cfg) {
    if (!has_executable("gsettings")) return;
    auto parse_host_port = [](const std::string &url, std::string &host_out, std::string &port_out) {
        auto pos = url.find("://");
        std::string rest = (pos != std::string::npos) ? url.substr(pos + 3) : url;
        auto slash = rest.find('/');
        if (slash != std::string::npos) rest = rest.substr(0, slash);
        auto colon = rest.rfind(':');
        if (colon == std::string::npos) return false;
        host_out = rest.substr(0, colon);
        port_out = rest.substr(colon + 1);
        return !host_out.empty() && !port_out.empty();
    };
    std::string out;
    int rc = 1;
    if (!cfg.enabled || (cfg.http_proxy.empty() && cfg.socks_proxy.empty())) {
        run_argv_capture({"gsettings", "set", "org.gnome.system.proxy", "mode", "none"}, out, rc);
        return;
    }
    run_argv_capture({"gsettings", "set", "org.gnome.system.proxy", "mode", "manual"}, out, rc);
    std::string h, p;
    if (parse_host_port(cfg.http_proxy, h, p)) {
        run_argv_capture({"gsettings", "set", "org.gnome.system.proxy.http", "enabled", "true"}, out, rc);
        run_argv_capture({"gsettings", "set", "org.gnome.system.proxy.http", "host", h}, out, rc);
        run_argv_capture({"gsettings", "set", "org.gnome.system.proxy.http", "port", p}, out, rc);
        run_argv_capture({"gsettings", "set", "org.gnome.system.proxy.https", "host", h}, out, rc);
        run_argv_capture({"gsettings", "set", "org.gnome.system.proxy.https", "port", p}, out, rc);
    }
    if (parse_host_port(cfg.socks_proxy, h, p)) {
        run_argv_capture({"gsettings", "set", "org.gnome.system.proxy.socks", "host", h}, out, rc);
        run_argv_capture({"gsettings", "set", "org.gnome.system.proxy.socks", "port", p}, out, rc);
    }
}

ProxyConfig resolve_effective_proxy() {
    ProxyConfig cfg;
    cfg.enabled = resolve_active_proxy_fields(cfg.http_proxy, cfg.socks_proxy, cfg.no_proxy);
    return cfg;
}

std::vector<std::pair<std::string, std::string>> build_effective_proxy_envs() {
    return collect_active_proxy_envs();
}

void launch_browser_command(std::vector<std::string> args, const std::string &tag,
                            const std::string &working_dir, std::size_t program_index) {
    if (program_index >= args.size()) return;
    std::string bin_lower = fs::path(args[program_index]).filename().string();
    for (char &ch : bin_lower) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    bool is_chromium_like = bin_lower.find("chromium") != std::string::npos ||
                            bin_lower.find("chrome") != std::string::npos ||
                            bin_lower.find("brave") != std::string::npos ||
                            bin_lower.find("msedge") != std::string::npos;

    auto has_arg = [&](const std::string &prefix) {
        return std::any_of(args.begin(), args.end(), [&](const std::string &a) {
            return a == prefix || a.rfind(prefix, 0) == 0;
        });
    };

    if (is_chromium_like) {
        if (!has_arg("--ozone-platform=")) args.push_back("--ozone-platform=wayland");
        if (!has_arg("--enable-wayland-ime")) args.push_back("--enable-wayland-ime");
        if (!has_arg("--wayland-text-input-version=")) args.push_back("--wayland-text-input-version=3");
    }

    auto envs = build_effective_proxy_envs();
    envs.emplace_back("XDG_CURRENT_DESKTOP", "SpinelOS:GNOME");

    ProxyConfig p = resolve_effective_proxy();
    // When GSettings is present, Chromium dynamically watches org.gnome.system.proxy via XDG_CURRENT_DESKTOP=SpinelOS:GNOME.
    // Only pin --proxy-server if GSettings is unavailable so live proxy toggling works without restarting Chromium.
    if (is_chromium_like && !has_executable("gsettings") && p.enabled && (!p.http_proxy.empty() || !p.socks_proxy.empty())) {
        std::string srv = !p.http_proxy.empty() ? p.http_proxy : p.socks_proxy;
        if (!has_arg("--proxy-server=")) args.push_back("--proxy-server=" + srv);
        if (!p.no_proxy.empty() && !has_arg("--proxy-bypass-list=")) {
            args.push_back("--proxy-bypass-list=" + p.no_proxy);
        }
    }

    spawn_argv_logged(args, tag, envs, working_dir);
}

namespace {
GAppLaunchContext *default_launch_context() {
    GdkDisplay *display = gdk_display_get_default();
    auto *context = display ? G_APP_LAUNCH_CONTEXT(gdk_display_get_app_launch_context(display)) : g_app_launch_context_new();
    g_app_launch_context_setenv(context, "XDG_CURRENT_DESKTOP", "SpinelOS:GNOME");
    for (const auto &kv : build_effective_proxy_envs()) g_app_launch_context_setenv(context, kv.first.c_str(), kv.second.c_str());
    return context;
}
}
bool open_default_uri(const std::string &uri, const std::string &tag) {
    g_autoptr(GAppLaunchContext) context = default_launch_context();
    g_autoptr(GError) error = nullptr;
    const bool ok = spinel::defaults::launch_uri(uri, context, &error);
    if (!ok) append_app_log("[" + tag + "] " + (error ? error->message : "无法打开默认应用。"));
    return ok;
}
bool open_path_default(const std::string &path, const std::string &tag) {
    g_autoptr(GFile) file = g_file_new_for_path(path.c_str());
    g_autofree char *uri = g_file_get_uri(file);
    return uri && open_default_uri(uri, tag);
}

bool launch_default_browser(const std::string &tag) {
    g_autoptr(GAppLaunchContext) context = default_launch_context();
    g_autoptr(GError) error = nullptr;
    const bool ok = spinel::defaults::launch_browser(context, &error);
    if (!ok) append_app_log("[" + tag + "] " + (error ? error->message : "无法打开默认浏览器。"));
    return ok;
}

bool open_url_in_browser(const std::string &url, const std::string &tag) {
    std::string clean = trim_copy(url);
    if (clean.rfind("https://", 0) != 0 && clean.rfind("http://", 0) != 0) {
        return false;
    }
    for (const char *ch : {" ", "\t", "\r", "\n"}) {
        if (clean.find(ch) != std::string::npos) return false;
    }

    return open_default_uri(clean, tag);
}

void sync_process_proxy_env() {
    ProxyConfig cfg = resolve_effective_proxy();
    std::string sig = (cfg.enabled ? "1|" : "0|") + cfg.http_proxy + "|" + cfg.socks_proxy + "|" + cfg.no_proxy;
    static std::mutex s_proxy_env_mu;
    static std::string last_synced_sig;

    const char *vars[] = {
        "http_proxy", "https_proxy", "HTTP_PROXY", "HTTPS_PROXY",
        "all_proxy", "ALL_PROXY", "no_proxy", "NO_PROXY"
    };

    bool changed = false;
    std::vector<std::pair<std::string, std::string>> envs;
    {
        std::lock_guard<std::mutex> lk(s_proxy_env_mu);
        changed = (sig != last_synced_sig);
        if (!cfg.enabled || (cfg.http_proxy.empty() && cfg.socks_proxy.empty())) {
            bool any_present = false;
            for (const char *v : vars) {
                if (std::getenv(v) != nullptr) {
                    any_present = true;
                    break;
                }
            }
            if (!changed && !any_present) return;
            for (const char *v : vars) {
                if (std::getenv(v) != nullptr) unsetenv(v);
            }
            last_synced_sig = sig;
        } else {
            envs = build_effective_proxy_envs();
            bool any_diff = false;
            for (const auto &kv : envs) {
                const char *cur = std::getenv(kv.first.c_str());
                if (!cur || kv.second != cur) {
                    any_diff = true;
                    break;
                }
            }
            if (!changed && !any_diff) return;
            for (const auto &kv : envs) {
                const char *cur = std::getenv(kv.first.c_str());
                if (!cur || kv.second != cur) {
                    setenv(kv.first.c_str(), kv.second.c_str(), 1);
                }
            }
            last_synced_sig = sig;
        }
    }

    if (!changed) return;
    sync_wine_proxy_settings();
    if (!cfg.enabled || (cfg.http_proxy.empty() && cfg.socks_proxy.empty())) {
        if (has_executable("systemctl")) {
            spawn_argv_detached({"systemctl", "--user", "unset-environment",
                                 "http_proxy", "https_proxy", "HTTP_PROXY", "HTTPS_PROXY",
                                 "all_proxy", "ALL_PROXY", "no_proxy", "NO_PROXY"});
        }
        return;
    }
    if (has_executable("systemctl")) {
        spawn_argv_detached({"systemctl", "--user", "import-environment",
                             "http_proxy", "https_proxy", "HTTP_PROXY", "HTTPS_PROXY",
                             "all_proxy", "ALL_PROXY", "no_proxy", "NO_PROXY"},
                            envs);
    }
    if (has_executable("dbus-update-activation-environment")) {
        spawn_argv_detached({"dbus-update-activation-environment", "--systemd",
                             "http_proxy", "https_proxy", "HTTP_PROXY", "HTTPS_PROXY",
                             "all_proxy", "ALL_PROXY", "no_proxy", "NO_PROXY"},
                            envs);
    }
}

void push_proxy_config(AppState *state) {
    if (!state || state->shutting_down.load()) return;
    ProxyConfig cfg = load_proxy_config();
    ProxyConfig eff = resolve_effective_proxy();
    std::string ext_addr = (!cfg.enabled && eff.enabled) ? (!eff.http_proxy.empty() ? eff.http_proxy : eff.socks_proxy) : "";
    std::string gw;
    if (has_executable("ip")) {
        std::string route_out;
        int route_rc = 1;
        if (run_argv_capture({"ip", "route"}, route_out, route_rc) && route_rc == 0) {
            for (const auto &line : split_lines(route_out)) {
                if (line.rfind("default ", 0) == 0) {
                    std::istringstream iss(line);
                    std::string tok;
                    while (iss >> tok) {
                        if (tok == "via" && (iss >> tok)) {
                            gw = tok;
                            break;
                        }
                    }
                    if (!gw.empty()) break;
                }
            }
        }
    }
    std::ostringstream js;
    js << "window.__spinelProxyConfig && window.__spinelProxyConfig({"
       << "\"enabled\":" << (cfg.enabled ? "true" : "false") << ","
       << "\"external_proxy\":\"" << json_escape(ext_addr) << "\","
       << "\"http_proxy\":\"" << json_escape(cfg.http_proxy) << "\","
       << "\"socks_proxy\":\"" << json_escape(cfg.socks_proxy) << "\","
       << "\"no_proxy\":\"" << json_escape(cfg.no_proxy) << "\","
       << "\"gateway\":\"" << json_escape(gw) << "\""
       << "});";
    sys_internal::post_js_to_main(state, js.str(), false);
}

void update_proxy_config(AppState *state, const std::string &payload) {
    ProxyConfig cfg = load_proxy_config();
    for (const auto &line : split_lines(payload)) {
        auto eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string k = trim_copy(line.substr(0, eq));
        std::string v = trim_copy(line.substr(eq + 1));
        if (k == "enabled") cfg.enabled = (v == "true" || v == "1");
        else if (k == "http_proxy") {
            if (!is_valid_proxy_url(v)) {
                eval_js(state ? state->settings_view : nullptr,
                        "window.__spinelProxyAction && window.__spinelProxyAction(false, \"HTTP 代理地址格式无效（需以 http://、https:// 或 socks5:// 开头）\");");
                return;
            }
            cfg.http_proxy = v;
        } else if (k == "socks_proxy") {
            if (!is_valid_proxy_url(v)) {
                eval_js(state ? state->settings_view : nullptr,
                        "window.__spinelProxyAction && window.__spinelProxyAction(false, \"SOCKS 代理地址格式无效（需以 socks5:// 等开头）\");");
                return;
            }
            cfg.socks_proxy = v;
        } else if (k == "no_proxy") {
            std::string clean = sanitize_no_proxy(v);
            if (!clean.empty()) cfg.no_proxy = clean;
        }
    }
    if (cfg.http_proxy.empty() && cfg.socks_proxy.empty()) {
        cfg.enabled = false;
    }

    std::ostringstream out;
    out << "enabled=" << (cfg.enabled ? "true" : "false") << "\n"
        << "http_proxy=" << cfg.http_proxy << "\n"
        << "socks_proxy=" << cfg.socks_proxy << "\n"
        << "no_proxy=" << cfg.no_proxy << "\n";
    write_private_text_file((sys_internal::config_dir() / "proxy.conf").string(), out.str());
    sync_gsettings_proxy(cfg);
    sync_process_proxy_env();
    append_app_log(cfg.enabled
        ? ("[Proxy] 已启用系统代理: http=" + cfg.http_proxy + " socks=" + cfg.socks_proxy)
        : "[Proxy] 已关闭系统代理（直连模式）");
    if (state) {
        push_proxy_config(state);
        std::string pg_out;
        int pg_rc = 1;
        bool steam_running = run_argv_capture({"pgrep", "-f", "ubuntu12_32/steam"}, pg_out, pg_rc) && pg_rc == 0;
        std::string ok_msg = cfg.enabled
            ? (steam_running
                ? "系统代理已启用！检测到 Steam 正在运行，再次点击任意 Steam 启动按钮会自动用新代理重启它。"
                : "系统代理已启用，对新启动的 Steam / 商店 / 终端立即生效。")
            : "已关闭代理并恢复直连。";
        eval_js(state->settings_view,
                "window.__spinelProxyAction && window.__spinelProxyAction(true,\"" + json_escape(ok_msg) + "\");");
    }
}

void push_perf_config(AppState *state) {
    if (!state) return;
    PerfConfig cfg = load_perf_config();
    std::ostringstream js;
    js << "window.__spinelPerfConfig && window.__spinelPerfConfig({"
       << "\"mangohud\":\"" << cfg.mangohud << "\","
       << "\"fps_limit\":" << cfg.fps_limit << ","
       << "\"fsr\":" << (cfg.fsr ? "true" : "false") << ","
       << "\"gamemode\":" << (cfg.gamemode ? "true" : "false") << ","
       << "\"render_res\":\"" << cfg.render_res << "\""
       << "});";
    std::string script = js.str();
    eval_js(state->games_view, script);
    eval_js(state->settings_view, script);
    eval_js(state->desktop_view, script);
    eval_js(state->bar_view, script);
    eval_js(state->cc_view, script);
    if (state->settings_view) {
        gtk_widget_queue_draw(GTK_WIDGET(state->settings_view));
    }
}

void update_perf_config(AppState *state, const std::string &payload) {
    PerfConfig cfg = load_perf_config();
    for (const auto &line : split_lines(payload)) {
        auto eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string k = line.substr(0, eq);
        std::string v = line.substr(eq + 1);
        if (k == "mangohud" && (v == "off" || v == "compact" || v == "full")) cfg.mangohud = v;
        else if (k == "fps_limit") {
            int fps = std::atoi(v.c_str());
            if (fps == 0 || fps == 60 || fps == 90 || fps == 120 || fps == 144) cfg.fps_limit = fps;
        } else if (k == "fsr") cfg.fsr = (v == "true");
        else if (k == "gamemode") cfg.gamemode = (v == "true");
        else if (k == "render_res" && (v == "native" || v == "720p" || v == "900p" || v == "1080p")) {
            cfg.render_res = v;
        }
    }

    std::ostringstream perf_out;
    perf_out << "mangohud=" << cfg.mangohud << "\n"
             << "fps_limit=" << cfg.fps_limit << "\n"
             << "fsr=" << (cfg.fsr ? "true" : "false") << "\n"
             << "gamemode=" << (cfg.gamemode ? "true" : "false") << "\n"
             << "render_res=" << cfg.render_res << "\n";
    write_text_file((sys_internal::config_dir() / "perf.conf").string(), perf_out.str());
    sync_mangohud_config(cfg);
    spinel::ai::sync_vram_with_gamemode(cfg.gamemode);
    push_perf_config(state);
    native_shell_sync_perf(state);

    if (state && state->settings_view) {
        SteamPerfApplyResult sr = apply_perf_to_steam_configs(cfg);
        std::string msg;
        bool ok = true;
        if (sr.steam_running) {
            msg = "系统性能预设与 MangoHud.conf 已保存；检测到 Steam 正在运行，退出 Steam 后点击右侧「写入全部 Steam 游戏」即可同步进库内游戏属性。";
        } else if (sr.games_updated > 0) {
            msg = "已自动保存系统预设、MangoHud.conf，并直接写入 " + std::to_string(sr.games_updated) + " 款 Steam 游戏配置！";
        } else {
            msg = "已保存系统性能预设与 MangoHud.conf（主机大屏、游戏中心及后续安装的 Steam 游戏均自动生效）。";
        }
        eval_js(state->settings_view,
                "window.__spinelPerfFeedback && window.__spinelPerfFeedback(" +
                    std::string(ok ? "true" : "false") + ",\"" + json_escape(msg) + "\");");
    }
}

TelemetrySnapshot collect_telemetry() {
    static const std::string cached_gpu = detect_gpu_summary();
    static const std::string cached_cpu = detect_cpu_summary();
    static const std::string cached_board = detect_board_summary();
    static const std::string cached_kernel = read_first_line("/proc/sys/kernel/osrelease", "Linux");
    static const std::string cached_root_fs = detect_root_fs_summary();
    static const std::string cached_mem_total = detect_mem_total_summary();
    static const bool cached_live = is_live_iso_env();
    static const bool cached_low_fx = detect_low_fx_mode();

    TelemetrySnapshot snap;
    snap.gpu = cached_gpu;
    snap.cpu = cached_cpu;
    snap.board = cached_board;
    snap.hostname = detect_hostname_summary();
    snap.root_fs = cached_root_fs;
    snap.mem_total = cached_mem_total;
    snap.mem = sys_internal::detect_mem_usage(&snap.mem_used_mb);
    snap.net = detect_network_status();
    snap.kernel = cached_kernel;
    snap.spinel_version = trim_copy(read_first_line("/etc/spinelos/version", "0.0.0-dev"));
    snap.is_live = cached_live;
    snap.low_fx = cached_low_fx;

    std::error_code ec;
    for (const auto &entry : fs::directory_iterator("/sys/class/power_supply", ec)) {
        std::string nm = entry.path().filename().string();
        if (nm.rfind("BAT", 0) != 0) continue;
        std::string cap_s = trim_copy(read_first_line((entry.path() / "capacity").string(), ""));
        if (!cap_s.empty()) {
            snap.battery_pct = std::clamp(std::atoi(cap_s.c_str()), 0, 100);
            std::string st = trim_copy(read_first_line((entry.path() / "status").string(), ""));
            snap.battery_charging = (st == "Charging" || st == "Full");
            break;
        }
    }
    return snap;
}

MediaSnapshot collect_media_state() {
    MediaSnapshot snap;
    if (has_executable("wpctl")) {
        std::string vol_out;
        int vol_rc = 1;
        if (run_argv_capture({"wpctl", "get-volume", "@DEFAULT_AUDIO_SINK@"}, vol_out, vol_rc) && vol_rc == 0) {
            auto pos = vol_out.find("Volume:");
            if (pos != std::string::npos) {
                double v = std::atof(vol_out.c_str() + pos + 7);
                snap.volume = std::clamp(static_cast<int>(v * 100.0 + 0.5), 0, 100);
            }
            snap.volume_muted = (vol_out.find("MUTED") != std::string::npos);
        }
    }

    if (has_executable("brightnessctl")) {
        std::string b_out;
        int b_rc = 1;
        if (run_argv_capture({"brightnessctl", "-m"}, b_out, b_rc) && b_rc == 0 && !b_out.empty()) {
            auto p = b_out.find('%');
            if (p != std::string::npos) {
                auto comma = b_out.rfind(',', p);
                if (comma != std::string::npos) {
                    snap.brightness = std::clamp(std::atoi(b_out.substr(comma + 1, p - comma - 1).c_str()), 5, 100);
                }
            }
        }
    }
    std::error_code ec;
    if (snap.brightness < 0) {
        for (const auto &entry : fs::directory_iterator("/sys/class/backlight", ec)) {
            std::string cur_s = trim_copy(read_first_line((entry.path() / "brightness").string(), ""));
            std::string max_s = trim_copy(read_first_line((entry.path() / "max_brightness").string(), ""));
            long long cur = cur_s.empty() ? -1 : std::atoll(cur_s.c_str());
            long long maxv = max_s.empty() ? 0 : std::atoll(max_s.c_str());
            if (cur >= 0 && maxv > 0) {
                snap.brightness = std::clamp(static_cast<int>((cur * 100) / maxv), 5, 100);
                break;
            }
        }
    }

    for (const auto &entry : fs::directory_iterator("/sys/class/power_supply", ec)) {
        std::string nm = entry.path().filename().string();
        if (nm.rfind("BAT", 0) != 0) continue;
        std::string cap_s = trim_copy(read_first_line((entry.path() / "capacity").string(), ""));
        if (!cap_s.empty()) {
            snap.battery_pct = std::clamp(std::atoi(cap_s.c_str()), 0, 100);
            std::string st = trim_copy(read_first_line((entry.path() / "status").string(), ""));
            snap.battery_charging = (st == "Charging" || st == "Full");
            break;
        }
    }

    if (has_executable("powerprofilesctl")) {
        std::string pp_out;
        int pp_rc = 1;
        if (run_argv_capture({"powerprofilesctl", "get"}, pp_out, pp_rc) && pp_rc == 0) {
            snap.power_profile = trim_copy(pp_out);
        }
    }
    return snap;
}

void push_telemetry_to_view(WebKitWebView *view) {
    if (!view) return;
    TelemetrySnapshot snap = collect_telemetry();
    std::string gpu = json_escape(snap.gpu);
    std::string cpu = json_escape(snap.cpu);
    std::string board = json_escape(snap.board);
    std::string hostname = json_escape(snap.hostname);
    std::string root_fs = json_escape(snap.root_fs);
    std::string mem_total = json_escape(snap.mem_total);
    std::string mem = json_escape(snap.mem);
    std::string net = json_escape(snap.net);
    std::string kernel = json_escape(snap.kernel);
    std::string spinel_ver = json_escape(snap.spinel_version);

    std::ostringstream js;
    js << "window.__spinelUpdateTelemetry && window.__spinelUpdateTelemetry({"
       << "\"gpu\":\"" << gpu << "\","
       << "\"cpu\":\"" << cpu << "\","
       << "\"board\":\"" << board << "\","
       << "\"hostname\":\"" << hostname << "\","
       << "\"root_fs\":\"" << root_fs << "\","
       << "\"mem_total\":\"" << mem_total << "\","
       << "\"mem\":\"" << mem << "\","
       << "\"net\":\"" << net << "\","
       << "\"kernel\":\"" << kernel << "\","
       << "\"spinel_version\":\"" << spinel_ver << "\","
       << "\"is_live\":" << (snap.is_live ? "true" : "false") << ","
       << "\"low_fx\":" << (snap.low_fx ? "true" : "false")
       << "});";
    eval_js(view, js.str());
}

void push_cc_media_state(AppState *state) {
    if (!state || !state->cc_view) return;
    MediaSnapshot snap = collect_media_state();
    std::ostringstream js;
    js << "window.__spinelControlState && window.__spinelControlState({"
       << "\"volume\":" << snap.volume << ","
       << "\"brightness\":" << snap.brightness
       << "});";
    eval_js(state->cc_view, js.str());
}

void push_wifi_state(AppState *state, bool rescan) {
    if (!state || state->wifi_busy.exchange(true)) return;

    launch_async_task("", [state, rescan]() {
        std::string dev_out;
        int dev_rc = 0;
        run_argv_capture({"nmcli", "-t", "-f", "DEVICE,TYPE,STATE,CONNECTION", "dev", "status"}, dev_out, dev_rc);

        std::vector<std::string> wifi_args = {"nmcli", "-t", "-f", "ACTIVE,SSID,SIGNAL,SECURITY", "dev", "wifi", "list"};
        if (rescan) {
            wifi_args.push_back("--rescan");
            wifi_args.push_back("yes");
        }
        std::string wifi_out;
        int wifi_rc = 0;
        run_argv_capture(wifi_args, wifi_out, wifi_rc);

        struct WifiNet {
            bool active = false;
            std::string ssid;
            int signal = 0;
            std::string security;
        };
        std::map<std::string, WifiNet> by_ssid;
        for (const auto &line : split_lines(wifi_out)) {
            if (line.empty()) continue;
            auto cols = split_nmcli_escaped(line);
            if (cols.size() < 4) continue;
            std::string ssid = cols[1];
            if (ssid.empty()) continue;
            bool active = (cols[0] == "yes");
            int sig = std::atoi(cols[2].c_str());
            std::string sec = cols[3];

            auto it = by_ssid.find(ssid);
            if (it == by_ssid.end() || active || (!it->second.active && sig > it->second.signal)) {
                by_ssid[ssid] = WifiNet{active, ssid, sig, sec};
            }
        }

        std::ostringstream js;
        js << "window.__spinelWifiState && window.__spinelWifiState({\"interfaces\":[";
        bool first_dev = true;
        for (const auto &line : split_lines(dev_out)) {
            if (line.empty()) continue;
            auto cols = split_nmcli_escaped(line);
            if (cols.size() < 4 || (cols[1] != "wifi" && cols[1] != "ethernet")) continue;
            const std::string &dev = cols[0];
            const std::string &con_name = cols[3];

            std::string ip_cidr, gw, dns_csv, ip_method = "auto";
            if (is_valid_iface(dev)) {
                std::string dinfo;
                int drc = 0;
                if (run_argv_capture({"nmcli", "-t", "-f", "IP4.ADDRESS,IP4.GATEWAY,IP4.DNS", "dev", "show", dev}, dinfo, drc) && drc == 0) {
                    std::vector<std::string> dns_list;
                    for (const auto &dl : split_lines(dinfo)) {
                        auto p = dl.find(':');
                        if (p == std::string::npos) continue;
                        std::string k = dl.substr(0, p);
                        std::string v = trim_copy(dl.substr(p + 1));
                        if (k.rfind("IP4.ADDRESS", 0) == 0 && ip_cidr.empty()) ip_cidr = v;
                        else if (k.rfind("IP4.GATEWAY", 0) == 0 && gw.empty() && v != "--") gw = v;
                        else if (k.rfind("IP4.DNS", 0) == 0 && !v.empty() && v != "--") dns_list.push_back(v);
                    }
                    for (size_t i = 0; i < dns_list.size(); ++i) {
                        if (i) dns_csv += ", ";
                        dns_csv += dns_list[i];
                    }
                }
                if (!con_name.empty() && con_name != "--") {
                    std::string cinfo;
                    int crc = 0;
                    if (run_argv_capture({"nmcli", "-t", "-f", "ipv4.method,ipv4.dns", "con", "show", con_name}, cinfo, crc) && crc == 0) {
                        for (const auto &cl : split_lines(cinfo)) {
                            auto p = cl.find(':');
                            if (p == std::string::npos) continue;
                            std::string k = cl.substr(0, p);
                            std::string v = trim_copy(cl.substr(p + 1));
                            if (k == "ipv4.method" && v == "manual") ip_method = "manual";
                            else if (k == "ipv4.dns" && !v.empty() && v != "--") dns_csv = v;
                        }
                    }
                }
            }

            std::string ip_only = ip_cidr;
            std::string prefix_only = "24";
            auto sl = ip_cidr.find('/');
            if (sl != std::string::npos) {
                ip_only = ip_cidr.substr(0, sl);
                prefix_only = ip_cidr.substr(sl + 1);
            }

            if (!first_dev) js << ",";
            first_dev = false;
            js << "{\"device\":\"" << json_escape(dev) << "\","
               << "\"type\":\"" << json_escape(cols[1]) << "\","
               << "\"state\":\"" << json_escape(cols[2]) << "\","
               << "\"connection\":\"" << json_escape(con_name == "--" ? "" : con_name) << "\","
               << "\"method\":\"" << json_escape(ip_method) << "\","
               << "\"ip\":\"" << json_escape(ip_only) << "\","
               << "\"prefix\":\"" << json_escape(prefix_only) << "\","
               << "\"gateway\":\"" << json_escape(gw) << "\","
               << "\"dns\":\"" << json_escape(dns_csv) << "\"}";
        }
        js << "],\"networks\":[";
        bool first_net = true;
        for (const auto &kv : by_ssid) {
            const auto &n = kv.second;
            if (!first_net) js << ",";
            first_net = false;
            js << "{\"active\":" << (n.active ? "true" : "false") << ","
               << "\"ssid\":\"" << json_escape(n.ssid) << "\","
               << "\"signal\":" << n.signal << ","
               << "\"security\":\"" << json_escape(n.security) << "\"}";
        }
        js << "]});";

        state->wifi_busy.store(false);
        sys_internal::post_js_to_main(state, js.str());
    });
}

void connect_wifi(AppState *state, const std::string &payload) {
    if (!state || state->wifi_busy.exchange(true)) return;

    std::string ssid;
    std::string password;
    for (const auto &line : split_lines(payload)) {
        auto eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string k = line.substr(0, eq);
        std::string v = line.substr(eq + 1);
        if (k == "ssid") ssid = v;
        else if (k == "password") password = v;
    }

    if (ssid.empty()) {
        state->wifi_busy.store(false);
        sys_internal::post_js_to_main(state, "window.__spinelWifiAction && window.__spinelWifiAction(false, \"Wi-Fi 名称不能为空。\");");
        return;
    }

    launch_async_task("", [state, ssid, password]() {
        std::vector<std::string> args = {"nmcli", "dev", "wifi", "connect", "--", ssid};
        if (!password.empty()) {
            args.push_back("password");
            args.push_back(password);
        }
        std::string out;
        int rc = 0;
        run_argv_capture(args, out, rc);
        state->wifi_busy.store(false);

        std::ostringstream js;
        js << "window.__spinelWifiAction && window.__spinelWifiAction("
           << (rc == 0 ? "true" : "false") << ",\""
           << json_escape(out.empty() ? (rc == 0 ? "已连接" : "连接失败") : out) << "\");";
        sys_internal::post_js_to_main(state, js.str());
        push_wifi_state(state, false);
    });
}

void disconnect_iface(AppState *state, const std::string &iface) {
    if (!state || !is_valid_iface(iface) || state->wifi_busy.exchange(true)) return;
    launch_async_task("", [state, iface]() {
        std::string out;
        int rc = 0;
        run_argv_capture({"nmcli", "dev", "disconnect", iface}, out, rc);
        state->wifi_busy.store(false);

        std::ostringstream js;
        js << "window.__spinelWifiAction && window.__spinelWifiAction("
           << (rc == 0 ? "true" : "false") << ",\"" << json_escape(out) << "\");";
        sys_internal::post_js_to_main(state, js.str());
        push_wifi_state(state, false);
    });
}

bool is_valid_ipv4_addr(const std::string &ip) {
    if (ip.empty() || ip.size() > 15) return false;
    struct in_addr addr{};
    return inet_pton(AF_INET, ip.c_str(), &addr) == 1;
}

bool parse_ipv4_mask_prefix(const std::string &mask_or_prefix, int &prefix_out) {
    std::string s = trim_copy(mask_or_prefix);
    if (s.empty()) return false;
    if (s.front() == '/') s.erase(s.begin());
    if (s.empty()) return false;

    bool all_digits = std::all_of(s.begin(), s.end(), [](unsigned char c) { return std::isdigit(c) != 0; });
    if (all_digits) {
        int p = std::atoi(s.c_str());
        if (p >= 1 && p <= 32) {
            prefix_out = p;
            return true;
        }
        return false;
    }

    struct in_addr addr{};
    if (inet_pton(AF_INET, s.c_str(), &addr) != 1) return false;
    uint32_t m = ntohl(addr.s_addr);
    if (m == 0) return false;
    // Verify contiguous leading 1s: ~m + 1 must be a power of two (including 0 when m == 0xffffffff)
    uint32_t inv = ~m;
    if ((inv & (inv + 1)) != 0) return false;
    int bits = 0;
    while (m & 0x80000000u) {
        ++bits;
        m <<= 1;
    }
    prefix_out = bits;
    return bits >= 1 && bits <= 32;
}

void apply_iface_ip_config(AppState *state, const std::string &payload) {
    if (!state || state->shutting_down.load() || state->wifi_busy.exchange(true)) return;

    std::string device, con_name, method = "auto", ip, mask = "24", gateway, dns_raw;
    for (const auto &line : split_lines(payload)) {
        auto eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string k = trim_copy(line.substr(0, eq));
        std::string v = trim_copy(line.substr(eq + 1));
        if (k == "device") device = v;
        else if (k == "connection") con_name = v;
        else if (k == "method") method = v;
        else if (k == "ip") ip = v;
        else if (k == "mask") mask = v;
        else if (k == "gateway") gateway = v;
        else if (k == "dns") dns_raw = v;
    }

    auto fail_fast = [&](const std::string &msg) {
        state->wifi_busy.store(false);
        sys_internal::post_js_to_main(state,
            "window.__spinelWifiAction && window.__spinelWifiAction(false,\"" + json_escape(msg) + "\");");
    };

    if (!is_valid_iface(device)) {
        fail_fast("无效的网络接口名称: " + device);
        return;
    }

    // Parse & validate DNS list (comma or whitespace separated)
    std::string normalized_dns;
    {
        std::string tmp = dns_raw;
        for (char &ch : tmp) {
            if (ch == ',' || ch == ';') ch = ' ';
        }
        std::istringstream iss(tmp);
        std::string tok;
        while (iss >> tok) {
            if (!is_valid_ipv4_addr(tok)) {
                fail_fast("DNS 地址格式无效: " + tok);
                return;
            }
            if (!normalized_dns.empty()) normalized_dns += ' ';
            normalized_dns += tok;
        }
    }

    bool manual = (method == "manual");
    int prefix = 24;
    if (manual) {
        if (!is_valid_ipv4_addr(ip)) {
            fail_fast("静态 IPv4 地址格式无效: " + ip);
            return;
        }
        if (!parse_ipv4_mask_prefix(mask, prefix)) {
            fail_fast("子网掩码或前缀格式无效: " + mask);
            return;
        }
        if (!gateway.empty() && !is_valid_ipv4_addr(gateway)) {
            fail_fast("默认网关 IPv4 格式无效: " + gateway);
            return;
        }
    }

    launch_async_task("", [state, device, con_name, manual, ip, prefix, gateway, normalized_dns]() {
        std::string target_con = con_name;
        if (target_con.empty() || target_con == "--") {
            std::string out;
            int rc = 0;
            if (run_argv_capture({"nmcli", "-t", "-f", "GENERAL.CONNECTION", "dev", "show", device}, out, rc) && rc == 0) {
                for (const auto &l : split_lines(out)) {
                    auto p = l.find(':');
                    if (p != std::string::npos) {
                        std::string v = trim_copy(l.substr(p + 1));
                        if (!v.empty() && v != "--") target_con = v;
                    }
                }
            }
        }

        std::string out;
        int rc = 1;
        if (target_con.empty()) {
            target_con = "wired-" + device;
            run_argv_capture({"nmcli", "con", "add", "type", "ethernet", "ifname", device, "con-name", target_con}, out, rc);
        }

        std::vector<std::string> mod_args = {"nmcli", "con", "modify", target_con};
        if (manual) {
            mod_args.insert(mod_args.end(), {
                "ipv4.method", "manual",
                "ipv4.addresses", ip + "/" + std::to_string(prefix),
                "ipv4.gateway", gateway
            });
        } else {
            mod_args.insert(mod_args.end(), {
                "ipv4.method", "auto",
                "ipv4.addresses", "",
                "ipv4.gateway", ""
            });
        }
        if (!normalized_dns.empty()) {
            mod_args.insert(mod_args.end(), {
                "ipv4.dns", normalized_dns,
                "ipv4.ignore-auto-dns", "yes"
            });
        } else {
            mod_args.insert(mod_args.end(), {
                "ipv4.dns", "",
                "ipv4.ignore-auto-dns", "no"
            });
        }

        bool ok = run_argv_capture(mod_args, out, rc) && rc == 0;
        if (ok) {
            std::string up_out;
            int up_rc = 1;
            ok = run_argv_capture({"nmcli", "con", "up", target_con, "ifname", device}, up_out, up_rc) && up_rc == 0;
            if (!ok) out = up_out;
        }

        state->wifi_busy.store(false);
        std::string msg = ok
            ? ("已应用网络配置 (" + device + ": " + (manual ? (ip + "/" + std::to_string(prefix)) : "DHCP 自动获取") +
               (normalized_dns.empty() ? "" : (" · DNS " + normalized_dns)) + ")")
            : ("应用网络配置失败: " + (out.empty() ? target_con : trim_copy(out)));
        sys_internal::post_js_to_main(state,
            "window.__spinelWifiAction && window.__spinelWifiAction(" +
                std::string(ok ? "true" : "false") + ",\"" + json_escape(msg) + "\");");
        push_wifi_state(state, false);
        push_proxy_config(state);
    });
}

bool route_audio_to_bluetooth_sink(const std::string &mac) {
    if (!has_executable("pactl") || mac.size() != 17) return false;
    std::string mac_under_up;
    std::string mac_under_lo;
    for (char ch : mac) {
        char c = (ch == ':') ? '_' : ch;
        mac_under_up.push_back(static_cast<char>(std::toupper(static_cast<unsigned char>(c))));
        mac_under_lo.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    }

    std::string matched_sink;
    for (int attempt = 0; attempt < 5; ++attempt) {
        std::string sinks_out;
        int sinks_rc = 1;
        if (run_argv_capture({"pactl", "list", "short", "sinks"}, sinks_out, sinks_rc) && sinks_rc == 0) {
            for (const auto &line : split_lines(sinks_out)) {
                if (line.find("bluez_output.") == std::string::npos &&
                    line.find("bluez_sink.") == std::string::npos) {
                    continue;
                }
                if (line.find(mac_under_up) == std::string::npos &&
                    line.find(mac_under_lo) == std::string::npos) {
                    continue;
                }
                std::istringstream iss(line);
                std::string id_col, sink_name;
                if ((iss >> id_col >> sink_name) && !sink_name.empty()) {
                    matched_sink = sink_name;
                    break;
                }
            }
        }
        if (!matched_sink.empty()) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(350));
    }
    if (matched_sink.empty()) return false;

    std::string out;
    int rc = 1;
    if (!run_argv_capture({"pactl", "set-default-sink", matched_sink}, out, rc) || rc != 0) {
        return false;
    }

    std::string inputs_out;
    int inputs_rc = 1;
    if (run_argv_capture({"pactl", "list", "short", "sink-inputs"}, inputs_out, inputs_rc) && inputs_rc == 0) {
        for (const auto &line : split_lines(inputs_out)) {
            std::istringstream iss(line);
            std::string input_id;
            if ((iss >> input_id) && !input_id.empty() &&
                std::all_of(input_id.begin(), input_id.end(), [](unsigned char c) { return std::isdigit(c); })) {
                std::string mv_out;
                int mv_rc = 1;
                run_argv_capture({"pactl", "move-sink-input", input_id, matched_sink}, mv_out, mv_rc);
            }
        }
    }
    append_app_log("[BT] 蓝牙音频已连接，自动切换默认输出: " + matched_sink);
    return true;
}

namespace {

bool has_bluetooth_adapter() {
    std::error_code ec;
    if (!fs::exists("/sys/class/bluetooth", ec)) return false;
    fs::directory_iterator it("/sys/class/bluetooth", ec);
    return !ec && it != fs::directory_iterator();
}

bool is_bluetooth_service_active() {
    std::string out;
    int rc = 1;
    return run_argv_capture({"systemctl", "is-active", "--quiet", "bluetooth"}, out, rc) && rc == 0;
}

}  // namespace

void push_bt_state(AppState *state, bool do_scan) {
    if (!state || state->bt_busy.exchange(true)) return;

    if (!launch_async_task("", [state, do_scan]() {
        if (!has_bluetooth_adapter()) {
            state->bt_busy.store(false);
            sys_internal::post_js_to_main(
                state,
                "window.__spinelBtState && window.__spinelBtState({\"available\":false,\"reason\":\"no_adapter\",\"powered\":false,\"devices\":[]});");
            return;
        }
        if (!is_bluetooth_service_active()) {
            state->bt_busy.store(false);
            sys_internal::post_js_to_main(
                state,
                "window.__spinelBtState && window.__spinelBtState({\"available\":false,\"reason\":\"service_inactive\",\"powered\":false,\"devices\":[]});");
            return;
        }

        if (do_scan) {
            std::string scan_out;
            int scan_rc = 0;
            run_argv_capture({"timeout", "8", "bluetoothctl", "--timeout", "6", "scan", "on"}, scan_out, scan_rc);
        }

        std::string show_out;
        int show_rc = 0;
        run_argv_capture({"timeout", "3", "bluetoothctl", "show"}, show_out, show_rc);
        bool powered = (show_out.find("Powered: yes") != std::string::npos);

        std::string devs_out;
        int devs_rc = 0;
        run_argv_capture({"timeout", "3", "bluetoothctl", "devices"}, devs_out, devs_rc);

        std::ostringstream js;
        js << "window.__spinelBtState && window.__spinelBtState({\"available\":true,\"reason\":\"\","
           << "\"powered\":" << (powered ? "true" : "false") << ",\"devices\":[";

        bool first = true;
        for (const auto &line : split_lines(devs_out)) {
            if (line.rfind("Device ", 0) != 0 || line.size() < 25) continue;
            std::string mac = line.substr(7, 17);
            if (!is_valid_mac(mac)) continue;
            std::string name = trim_copy(line.substr(24));

            std::string info_out;
            int info_rc = 0;
            run_argv_capture({"timeout", "3", "bluetoothctl", "info", mac}, info_out, info_rc);
            bool paired = (info_out.find("Paired: yes") != std::string::npos);
            bool connected = (info_out.find("Connected: yes") != std::string::npos);
            std::string icon;
            for (const auto &iline : split_lines(info_out)) {
                auto pos = iline.find("Icon:");
                if (pos != std::string::npos) {
                    icon = trim_copy(iline.substr(pos + 5));
                    break;
                }
            }

            if (!first) js << ",";
            first = false;
            js << "{\"mac\":\"" << mac << "\","
               << "\"name\":\"" << json_escape(name.empty() ? mac : name) << "\","
               << "\"paired\":" << (paired ? "true" : "false") << ","
               << "\"connected\":" << (connected ? "true" : "false") << ","
               << "\"icon\":\"" << json_escape(icon) << "\"}";
        }
        js << "]});";

        state->bt_busy.store(false);
        sys_internal::post_js_to_main(state, js.str());
    })) {
        state->bt_busy.store(false);
    }
}

void set_bt_power(AppState *state, bool on) {
    if (!state || state->bt_busy.exchange(true)) return;
    if (!launch_async_task("", [state, on]() {
        if (has_bluetooth_adapter() && is_bluetooth_service_active()) {
            std::string out;
            int rc = 0;
            run_argv_capture({"timeout", "4", "bluetoothctl", "power", on ? "on" : "off"}, out, rc);
        }
        state->bt_busy.store(false);
        push_bt_state(state, false);
    })) {
        state->bt_busy.store(false);
    }
}

void bt_device_action(AppState *state, const std::string &action, const std::string &mac) {
    if (!state || !is_valid_mac(mac) || state->bt_busy.exchange(true)) return;
    if (!launch_async_task("", [state, action, mac]() {
        if (!has_bluetooth_adapter() || !is_bluetooth_service_active()) {
            state->bt_busy.store(false);
            sys_internal::post_js_to_main(
                state,
                "window.__spinelBtAction && window.__spinelBtAction(false,\"当前未检测到可用蓝牙控制器或蓝牙服务未运行。\");");
            push_bt_state(state, false);
            return;
        }
        std::string out;
        int rc = 0;
        bool switched_audio = false;
        if (action == "connect") {
            run_argv_capture({"timeout", "4", "bluetoothctl", "trust", mac}, out, rc);
            run_argv_capture({"timeout", "8", "bluetoothctl", "pair", mac}, out, rc);
            run_argv_capture({"timeout", "8", "bluetoothctl", "connect", mac}, out, rc);
            if (rc == 0) {
                switched_audio = route_audio_to_bluetooth_sink(mac);
            }
        } else if (action == "disconnect") {
            run_argv_capture({"timeout", "4", "bluetoothctl", "disconnect", mac}, out, rc);
        } else if (action == "remove") {
            run_argv_capture({"timeout", "4", "bluetoothctl", "remove", mac}, out, rc);
        }
        state->bt_busy.store(false);

        std::string msg = out;
        if (switched_audio) {
            msg = trim_copy(msg) + "\n已自动切换系统音频输出至蓝牙设备。";
        }
        std::ostringstream js;
        js << "window.__spinelBtAction && window.__spinelBtAction("
           << (rc == 0 ? "true" : "false") << ",\"" << json_escape(msg) << "\");";
        sys_internal::post_js_to_main(state, js.str());
        if (switched_audio && !state->shutting_down.load()) {
            g_idle_add(+[](gpointer d) -> gboolean {
                auto *st = static_cast<AppState *>(d);
                if (st && !st->shutting_down.load()) native_shell_sync_telemetry(st);
                return G_SOURCE_REMOVE;
            }, state);
        }
        push_bt_state(state, false);
    })) {
        state->bt_busy.store(false);
    }
}
