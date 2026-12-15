#include "process_task.hpp"
#include "system_control.hpp"
#include "sys_internal.hpp"
#include "ai/agent_perms.hpp"
#include "common.hpp"
#include "desktop_apps.hpp"
#include "native_shell.hpp"
#include "net_traffic.hpp"
#include "relay_client.hpp"
#include "sandbox_manager.hpp"
#include "temp_memory.hpp"
#include "ime/control.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <sstream>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

#include <fcntl.h>
#include <pwd.h>
#include <gio/gio.h>
#include <gtk/gtk.h>
#if SPINEL_HAS_WEBKIT
#include <malloc.h>
#endif
#include <signal.h>
#include <sys/file.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

namespace fs = std::filesystem;

using sys_internal::detect_mem_usage;
using sys_internal::post_js_to_main;

namespace sys_internal {

std::string read_tail_lines(const fs::path &p, size_t max_lines) {
    std::ifstream ifs(p);
    if (!ifs.is_open()) return "";
    std::vector<std::string> ring;
    std::string line;
    while (std::getline(ifs, line)) {
        ring.push_back(std::move(line));
        if (ring.size() > max_lines) {
            ring.erase(ring.begin());
        }
    }
    std::ostringstream oss;
    for (size_t i = 0; i < ring.size(); ++i) {
        if (i > 0) oss << '\n';
        oss << ring[i];
    }
    return oss.str();
}

std::string collect_logs_bundle_text(const std::string &source) {
    if (source == "shell") {
        std::string txt = read_tail_lines("/tmp/spinel-shell.log", 260);
        if (txt.empty()) {
            txt = "暂无 /tmp/spinel-shell.log 记录（请确认从桌面自启或 dev-deploy 启动）。";
        }
        return "=== /tmp/spinel-shell.log ===\n" + txt;
    }

    if (source == "compositor") {
        std::string txt = read_tail_lines("/tmp/spinel-labwc.log", 220);
        if (txt.empty()) {
            txt = "暂无 /tmp/spinel-labwc.log 记录。";
        }
        return "=== /tmp/spinel-labwc.log ===\n" + txt;
    }

    if (source == "mcp") {
        fs::path audit_log = fs::path(spinel_state_dir()) / "mcp_audit.log";
        auto entries = spinel::ai::tail_agent_audit(200);
        if (entries.empty()) {
            return "=== MCP 能力调用审计日志 (" + audit_log.string() + ") ===\n"
                   "暂无 MCP 能力调用审计记录。\n"
                   "当外部 Coding Agent (Antigravity / Codex / Claude 等) 调用 spinel-os-mcp 或触发审批时，记录会出现在这里。";
        }
        std::ostringstream oss;
        oss << "=== MCP 能力调用审计日志 (" << audit_log.string() << ") ===\n";
        for (auto it = entries.rbegin(); it != entries.rend(); ++it) {
            std::time_t tt = static_cast<std::time_t>(it->ts);
            std::tm tmv{};
            localtime_r(&tt, &tmv);
            char tbuf[32]{};
            std::strftime(tbuf, sizeof(tbuf), "%Y-%m-%d %H:%M:%S", &tmv);
            const char *dec_zh = (it->decision == "allow")
                                     ? "放行"
                                     : (it->decision == "require_approval" ? "审批" : "拦截");
            oss << "[" << tbuf << "] [" << dec_zh << "] "
                << it->client_id << " -> " << it->capability;
            if (!it->detail.empty()) oss << "  (" << it->detail << ")";
            oss << "\n";
        }
        return oss.str();
    }

    if (source == "system") {
        std::ostringstream oss;
        oss << "=== 运行环境与图形诊断 ===\n";
        oss << "User: " << run_cmd_capture("id 2>/dev/null") << "\n";
        oss << "Kernel: " << read_first_line("/proc/sys/kernel/osrelease", "unknown") << "\n";
        oss << "Session: WAYLAND_DISPLAY=" << (std::getenv("WAYLAND_DISPLAY") ? std::getenv("WAYLAND_DISPLAY") : "")
            << " | WLR_RENDERER=" << (std::getenv("WLR_RENDERER") ? std::getenv("WLR_RENDERER") : "auto")
            << " | GSK_RENDERER=" << (std::getenv("GSK_RENDERER") ? std::getenv("GSK_RENDERER") : "auto") << "\n";
        oss << "WebKit: DMABUF_DISABLED=" << (std::getenv("WEBKIT_DISABLE_DMABUF_RENDERER") ? std::getenv("WEBKIT_DISABLE_DMABUF_RENDERER") : "0")
            << " | COMPOSITING_DISABLED=" << (std::getenv("WEBKIT_DISABLE_COMPOSITING_MODE") ? std::getenv("WEBKIT_DISABLE_COMPOSITING_MODE") : "0") << "\n";
        oss << "GPU:\n" << run_cmd_capture("lspci -k 2>/dev/null | grep -EA3 'VGA|3D|Display' || true") << "\n";
        oss << "DRM:\n" << run_cmd_capture("ls -l /dev/dri 2>/dev/null || true") << "\n\n";
        oss << "=== journalctl -b (最近 100 条) ===\n";
        std::string j = run_cmd_capture("journalctl -b -n 100 --no-pager 2>&1 || dmesg 2>&1 | tail -n 80");
        oss << (j.empty() ? "(无可用系统日志)" : j);
        return oss.str();
    }

    fs::path app_log = fs::path(spinel_state_dir()) / "apps.log";
    std::string txt = read_tail_lines(app_log, 240);
    if (txt.empty()) {
        txt = "暂无应用启动日志。\n点击桌面或游戏中心中的 Steam、主机大屏、终端或应用商店软件后，输出与报错会实时记录在:\n" + app_log.string();
    }
    std::ostringstream out;
    out << "=== " << app_log.string() << " ===\n" << txt;

    fs::path steam_console = fs::path(home_dir()) / ".local/share/Steam/logs/console-linux.txt";
    std::string st = read_tail_lines(steam_console, 45);
    if (!st.empty()) {
        out << "\n\n=== Steam console-linux.txt (最近 45 行) ===\n" << st;
    }
    fs::path steam_boot = fs::path(home_dir()) / ".local/share/Steam/logs/bootstrap_log.txt";
    std::string sb = read_tail_lines(steam_boot, 20);
    if (!sb.empty()) {
        out << "\n\n=== Steam bootstrap_log.txt (最近 20 行) ===\n" << sb;
    }
    return out.str();
}

}  // namespace sys_internal

using sys_internal::collect_logs_bundle_text;
using sys_internal::read_tail_lines;

namespace {

struct NativeLogWindowCtx {
    AppState *state = nullptr;
    GtkWindow *win = nullptr;
    GtkTextView *text_view = nullptr;
    std::string current_source = "apps";
    std::string banner;
};

void refresh_native_log_view(NativeLogWindowCtx *ctx) {
    if (!ctx || !ctx->text_view) return;
    std::string content;
    if (!ctx->banner.empty()) {
        content = "[提示] " + ctx->banner + "\n\n";
    }
    content += collect_logs_bundle_text(ctx->current_source);
    GtkTextBuffer *buf = gtk_text_view_get_buffer(ctx->text_view);
    gtk_text_buffer_set_text(buf, content.c_str(), -1);
}

void on_native_log_tab_clicked(GtkButton *btn, gpointer user_data) {
    auto *ctx = static_cast<NativeLogWindowCtx *>(user_data);
    const char *src = static_cast<const char *>(g_object_get_data(G_OBJECT(btn), "log-src"));
    if (ctx && src) {
        ctx->current_source = src;
        refresh_native_log_view(ctx);
    }
}

void on_native_log_refresh_clicked(GtkButton *, gpointer user_data) {
    refresh_native_log_view(static_cast<NativeLogWindowCtx *>(user_data));
}

void on_native_log_copy_clicked(GtkButton *btn, gpointer user_data) {
    auto *ctx = static_cast<NativeLogWindowCtx *>(user_data);
    if (!ctx || !ctx->text_view) return;
    GtkTextBuffer *buf = gtk_text_view_get_buffer(ctx->text_view);
    GtkTextIter start, end;
    gtk_text_buffer_get_bounds(buf, &start, &end);
    g_autofree char *txt = gtk_text_buffer_get_text(buf, &start, &end, FALSE);
    if (txt) {
        GdkDisplay *display = gdk_display_get_default();
        if (display) {
            gdk_clipboard_set_text(gdk_display_get_clipboard(display), txt);
            gtk_button_set_label(btn, "已复制!");
        }
    }
}

bool valid_app_id(const std::string &s) {
    if (s.empty() || s.size() > 160) return false;
    for (unsigned char c : s) {
        if (!(std::isalnum(c) || c == '.' || c == '_' || c == '-')) return false;
    }
    return true;
}

std::vector<std::string> split_semi(const std::string &v) {
    std::vector<std::string> out;
    std::stringstream ss(v);
    std::string item;
    while (std::getline(ss, item, ';')) {
        item = trim_copy(item);
        if (!item.empty()) out.push_back(item);
    }
    return out;
}

bool list_has_token(const std::vector<std::string> &tokens, const std::string &tok) {
    bool has = false;
    for (const auto &t : tokens) {
        if (t == tok) has = true;
        else if (t == ("!" + tok)) has = false;
    }
    return has;
}

struct FlatpakPermEntry {
    std::string id;
    std::string name;
    bool home = false;
    bool host = false;
    bool network = false;
    bool devices = false;
    bool dri = false;
    bool audio = false;
};

FlatpakPermEntry inspect_flatpak_app_perms(const std::string &id, const std::string &name) {
    FlatpakPermEntry e;
    e.id = id;
    e.name = name;
    std::string out;
    int rc = 1;
    if (!run_argv_capture({"flatpak", "info", "--show-permissions", id}, out, rc) || rc != 0) {
        return e;
    }
    std::istringstream iss(out);
    std::string line;
    std::string section;
    std::vector<std::string> fs_toks, sh_toks, dev_toks, sock_toks;
    while (std::getline(iss, line)) {
        line = trim_copy(line);
        if (line.empty()) continue;
        if (line.front() == '[' && line.back() == ']') {
            section = line;
            continue;
        }
        if (section != "[Context]") continue;
        auto eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string k = trim_copy(line.substr(0, eq));
        std::string v = trim_copy(line.substr(eq + 1));
        auto toks = split_semi(v);
        if (k == "filesystems") fs_toks.insert(fs_toks.end(), toks.begin(), toks.end());
        else if (k == "shared") sh_toks.insert(sh_toks.end(), toks.begin(), toks.end());
        else if (k == "devices") dev_toks.insert(dev_toks.end(), toks.begin(), toks.end());
        else if (k == "sockets") sock_toks.insert(sock_toks.end(), toks.begin(), toks.end());
    }
    e.host = list_has_token(fs_toks, "host");
    e.home = e.host || list_has_token(fs_toks, "home");
    e.network = list_has_token(sh_toks, "network");
    e.devices = list_has_token(dev_toks, "all");
    e.dri = e.devices || list_has_token(dev_toks, "dri");
    e.audio = list_has_token(sock_toks, "pulseaudio") || list_has_token(sock_toks, "pipewire");
    return e;
}

struct ProcRow {
    int pid = 0;
    std::string name;
    std::string cmd;
    double cpu_pct = 0.0;
    long rss_mb = 0;
    bool is_core = false;
    bool own = false;
};

bool read_total_cpu_jiffies(unsigned long long &total_out, unsigned long long &idle_out) {
    std::ifstream ifs("/proc/stat");
    if (!ifs.is_open()) return false;
    std::string tag;
    unsigned long long u = 0, n = 0, s = 0, id = 0, io = 0, irq = 0, sirq = 0, st = 0;
    if (!(ifs >> tag >> u >> n >> s >> id >> io >> irq >> sirq >> st) || tag != "cpu") return false;
    idle_out = id + io;
    total_out = u + n + s + id + io + irq + sirq + st;
    return true;
}

std::string read_trimmed_line(const fs::path &p) {
    std::ifstream ifs(p);
    if (!ifs.is_open()) return "";
    std::string line;
    std::getline(ifs, line);
    return trim_copy(line);
}

std::string collapse_ascii_ws(const std::string &raw) {
    std::string out;
    bool prev = false;
    for (unsigned char c : raw) {
        if (std::isspace(c)) {
            if (!out.empty() && !prev) out.push_back(' ');
            prev = true;
        } else {
            out.push_back(static_cast<char>(c));
            prev = false;
        }
    }
    if (!out.empty() && out.back() == ' ') out.pop_back();
    return out;
}

struct StaticCpuTopology {
    std::string model;
    int physical_cores = 1;
    int logical_cores = 1;
    int max_mhz = 0;
    std::string cache_l1d;
    std::string cache_l1i;
    std::string cache_l2;
    std::string cache_l3;
};

const StaticCpuTopology &get_static_cpu_topology() {
    static std::once_flag once;
    static StaticCpuTopology topo;
    std::call_once(once, []() {
        topo.logical_cores = static_cast<int>(std::max(1L, sysconf(_SC_NPROCESSORS_ONLN)));
        std::ifstream ifs("/proc/cpuinfo");
        std::string line;
        std::set<std::pair<int, int>> cpuinfo_cores;
        int cur_pkg = 0;
        int cur_core = -1;
        while (std::getline(ifs, line)) {
            auto colon = line.find(':');
            if (colon == std::string::npos) continue;
            std::string key = trim_copy(line.substr(0, colon));
            std::string val = collapse_ascii_ws(line.substr(colon + 1));
            if (key == "model name" && topo.model.empty()) {
                topo.model = val;
            } else if (key == "physical id") {
                cur_pkg = std::atoi(val.c_str());
            } else if (key == "core id") {
                cur_core = std::atoi(val.c_str());
                cpuinfo_cores.emplace(cur_pkg, cur_core);
            }
        }
        if (topo.model.empty()) topo.model = "x86_64 Processor";

        std::set<std::pair<std::string, std::string>> phys_pairs;
        struct CacheAccum {
            uint64_t total_kib = 0;
            int instances = 0;
            std::set<std::string> seen_groups;
        };
        CacheAccum l1d, l1i, l2, l3;

        std::error_code ec;
        const fs::path sys_cpu("/sys/devices/system/cpu");
        for (const auto &entry : fs::directory_iterator(sys_cpu, ec)) {
            std::string name = entry.path().filename().string();
            if (name.rfind("cpu", 0) != 0 || name.size() <= 3 ||
                !std::all_of(name.begin() + 3, name.end(), ::isdigit)) {
                continue;
            }
            std::string pkg_id = read_trimmed_line(entry.path() / "topology/physical_package_id");
            std::string core_id = read_trimmed_line(entry.path() / "topology/core_id");
            if (!core_id.empty()) {
                phys_pairs.emplace(pkg_id.empty() ? "0" : pkg_id, core_id);
            }
            std::string max_khz = read_trimmed_line(entry.path() / "cpufreq/cpuinfo_max_freq");
            if (!max_khz.empty()) {
                int mhz = static_cast<int>(std::strtoll(max_khz.c_str(), nullptr, 10) / 1000);
                if (mhz > topo.max_mhz) topo.max_mhz = mhz;
            }

            fs::path cache_dir = entry.path() / "cache";
            std::error_code cec;
            for (const auto &centry : fs::directory_iterator(cache_dir, cec)) {
                std::string cname = centry.path().filename().string();
                if (cname.rfind("index", 0) != 0) continue;
                std::string lvl = read_trimmed_line(centry.path() / "level");
                std::string ctype = read_trimmed_line(centry.path() / "type");
                std::string size_str = read_trimmed_line(centry.path() / "size");
                std::string shared = read_trimmed_line(centry.path() / "shared_cpu_list");
                uint64_t kib = parse_cpu_cache_kib(size_str);
                if (kib == 0 || shared.empty()) continue;

                CacheAccum *acc = nullptr;
                if (lvl == "1" && ctype == "Data") acc = &l1d;
                else if (lvl == "1" && ctype == "Instruction") acc = &l1i;
                else if (lvl == "2") acc = &l2;
                else if (lvl == "3") acc = &l3;
                if (!acc) continue;

                if (acc->seen_groups.insert(shared).second) {
                    acc->total_kib += kib;
                    acc->instances += 1;
                }
            }
        }

        if (!phys_pairs.empty()) topo.physical_cores = static_cast<int>(phys_pairs.size());
        else if (!cpuinfo_cores.empty()) topo.physical_cores = static_cast<int>(cpuinfo_cores.size());
        else topo.physical_cores = topo.logical_cores;

        topo.cache_l1d = format_cpu_cache_label(l1d.total_kib, l1d.instances);
        topo.cache_l1i = format_cpu_cache_label(l1i.total_kib, l1i.instances);
        topo.cache_l2 = format_cpu_cache_label(l2.total_kib, l2.instances);
        topo.cache_l3 = format_cpu_cache_label(l3.total_kib, l3.instances);
    });
    return topo;
}

bool cached_monitor_sudo_nopass(bool force_refresh = false) {
    static std::mutex mtx;
    static bool initialized = false;
    static bool nopass = false;
    static std::chrono::steady_clock::time_point last_check{};
    std::lock_guard<std::mutex> lock(mtx);
    auto now = std::chrono::steady_clock::now();
    if (!force_refresh && initialized &&
        std::chrono::duration_cast<std::chrono::seconds>(now - last_check).count() < 30) {
        return nopass;
    }
    std::string out;
    int rc = 1;
    nopass = run_argv_capture({"sudo", "-n", "true"}, out, rc) && rc == 0;
    last_check = now;
    initialized = true;
    return nopass;
}

#if SPINEL_HAS_WEBKIT
std::map<std::string, std::string> parse_monitor_kv(const std::string &payload) {
    std::map<std::string, std::string> kv;
    for (const auto &line : split_lines(payload)) {
        auto eq = line.find('=');
        if (eq == std::string::npos) continue;
        kv[trim_copy(line.substr(0, eq))] = line.substr(eq + 1);
    }
    return kv;
}
#endif

}  // namespace

uint64_t parse_cpu_cache_kib(const std::string &raw) {
    std::string s = trim_copy(raw);
    if (s.empty() || !std::isdigit(static_cast<unsigned char>(s[0]))) return 0;
    char *end = nullptr;
    unsigned long long num = std::strtoull(s.c_str(), &end, 10);
    if (num == 0 || end == s.c_str()) return 0;
    std::string unit = trim_copy(end);
    for (char &c : unit) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    if (unit.empty() || unit == "K" || unit == "KB" || unit == "KIB") return static_cast<uint64_t>(num);
    if (unit == "M" || unit == "MB" || unit == "MIB") return static_cast<uint64_t>(num) * 1024ULL;
    if (unit == "G" || unit == "GB" || unit == "GIB") return static_cast<uint64_t>(num) * 1024ULL * 1024ULL;
    return 0;
}

std::string format_cpu_cache_label(uint64_t total_kib, int instances) {
    if (total_kib == 0) return "--";
    std::ostringstream oss;
    if (total_kib >= 1024ULL) {
        double mib = static_cast<double>(total_kib) / 1024.0;
        if (std::abs(mib - std::round(mib)) < 0.05) {
            oss << static_cast<long long>(std::llround(mib)) << " MiB";
        } else {
            oss << std::fixed << std::setprecision(1) << mib << " MiB";
        }
    } else {
        oss << total_kib << " KiB";
    }
    if (instances > 0) oss << " (" << instances << "×)";
    return oss.str();
}

CpuDetailSnapshot collect_cpu_detail_snapshot() {
    const auto &topo = get_static_cpu_topology();
    CpuDetailSnapshot snap;
    snap.model = topo.model;
    snap.physical_cores = topo.physical_cores;
    snap.logical_cores = topo.logical_cores;
    snap.max_mhz = topo.max_mhz;
    snap.cache_l1d = topo.cache_l1d;
    snap.cache_l1i = topo.cache_l1i;
    snap.cache_l2 = topo.cache_l2;
    snap.cache_l3 = topo.cache_l3;
    snap.governor = read_trimmed_line("/sys/devices/system/cpu/cpu0/cpufreq/scaling_governor");

    static std::mutex cpu_stat_mtx;
    static std::map<int, std::pair<unsigned long long, unsigned long long>> prev_core_ticks;
    {
        std::lock_guard<std::mutex> lock(cpu_stat_mtx);
        std::map<int, std::pair<unsigned long long, unsigned long long>> next_ticks;
        std::ifstream stat_ifs("/proc/stat");
        std::string line;
        long mhz_sum = 0;
        int mhz_cnt = 0;
        while (std::getline(stat_ifs, line)) {
            if (line.rfind("cpu", 0) != 0 || line.size() < 4 ||
                !std::isdigit(static_cast<unsigned char>(line[3]))) {
                continue;
            }
            std::istringstream iss(line);
            std::string tag;
            unsigned long long u = 0, n = 0, s = 0, id = 0, io = 0, irq = 0, sirq = 0, st = 0;
            if (!(iss >> tag >> u >> n >> s >> id >> io >> irq >> sirq >> st)) continue;
            int core_idx = std::atoi(tag.c_str() + 3);
            unsigned long long idle = id + io;
            unsigned long long total = u + n + s + idle + irq + sirq + st;
            next_ticks[core_idx] = {total, idle};

            double pct = 0.0;
            auto it = prev_core_ticks.find(core_idx);
            if (it != prev_core_ticks.end() && total > it->second.first) {
                unsigned long long dt = total - it->second.first;
                unsigned long long di = (idle >= it->second.second) ? (idle - it->second.second) : 0;
                pct = std::clamp(100.0 * static_cast<double>(dt - di) / static_cast<double>(dt), 0.0, 100.0);
            }

            std::string cur_khz = read_trimmed_line(
                fs::path("/sys/devices/system/cpu") / ("cpu" + std::to_string(core_idx)) / "cpufreq/scaling_cur_freq");
            int mhz = cur_khz.empty() ? 0 : static_cast<int>(std::strtoll(cur_khz.c_str(), nullptr, 10) / 1000);
            if (mhz > 0) {
                mhz_sum += mhz;
                ++mhz_cnt;
            }
            snap.cores.push_back({core_idx, pct, mhz});
        }
        prev_core_ticks = std::move(next_ticks);
        if (mhz_cnt > 0) snap.avg_mhz = static_cast<int>(mhz_sum / mhz_cnt);
    }

    auto sensor_priority = [](const std::string &name) -> int {
        if (name == "coretemp") return 5;
        if (name == "k10temp") return 4;
        if (name == "zenpower" || name == "zenpower3") return 4;
        if (name == "cpu_thermal") return 3;
        if (name == "acpitz") return 1;
        return 0;
    };

    int best_prio = 0;
    fs::path best_hwmon;
    std::error_code ec;
    for (const auto &entry : fs::directory_iterator("/sys/class/hwmon", ec)) {
        std::string name = read_trimmed_line(entry.path() / "name");
        int prio = sensor_priority(name);
        if (prio > best_prio) {
            best_prio = prio;
            best_hwmon = entry.path();
        }
    }

    if (!best_hwmon.empty()) {
        std::vector<std::pair<int, fs::path>> temp_inputs;
        for (const auto &entry : fs::directory_iterator(best_hwmon, ec)) {
            std::string fname = entry.path().filename().string();
            if (fname.rfind("temp", 0) != 0 || fname.rfind("_input") != fname.size() - 6) continue;
            int idx = std::atoi(fname.c_str() + 4);
            temp_inputs.emplace_back(idx, entry.path());
        }
        std::sort(temp_inputs.begin(), temp_inputs.end(),
                  [](const auto &a, const auto &b) { return a.first < b.first; });
        double fallback_pkg = -1.0;
        for (const auto &[idx, inp_path] : temp_inputs) {
            std::string val_str = read_trimmed_line(inp_path);
            if (val_str.empty()) continue;
            long millic = std::strtol(val_str.c_str(), nullptr, 10);
            if (millic <= 0 || millic > 150000) continue;
            double deg = static_cast<double>(millic) / 1000.0;
            if (fallback_pkg < 0.0) fallback_pkg = deg;

            std::string lbl_name = "temp" + std::to_string(idx) + "_label";
            std::string label = read_trimmed_line(best_hwmon / lbl_name);
            if (label.rfind("Package", 0) == 0 || label == "Tctl" || label == "Tdie") {
                snap.temp_c = deg;
            } else if (!label.empty() && snap.core_temps.size() < 24) {
                snap.core_temps.push_back({label, deg});
            }
        }
        if (snap.temp_c < 0.0 && fallback_pkg >= 0.0) snap.temp_c = fallback_pkg;
    }

    if (snap.temp_c < 0.0) {
        for (const auto &entry : fs::directory_iterator("/sys/class/thermal", ec)) {
            if (entry.path().filename().string().rfind("thermal_zone", 0) != 0) continue;
            std::string val_str = read_trimmed_line(entry.path() / "temp");
            if (val_str.empty()) continue;
            long millic = std::strtol(val_str.c_str(), nullptr, 10);
            if (millic > 0 && millic <= 150000) {
                snap.temp_c = static_cast<double>(millic) / 1000.0;
                break;
            }
        }
    }
    return snap;
}

MemoryDetailSnapshot collect_memory_detail_snapshot() {
    MemoryDetailSnapshot snap;
    std::ifstream ifs("/proc/meminfo");
    if (!ifs.is_open()) return snap;
    std::map<std::string, long long> kb;
    std::string line;
    while (std::getline(ifs, line)) {
        auto colon = line.find(':');
        if (colon == std::string::npos) continue;
        std::string key = line.substr(0, colon);
        long long val = std::strtoll(line.c_str() + colon + 1, nullptr, 10);
        kb[key] = val;
    }
    auto mb = [&](const char *k) -> int {
        auto it = kb.find(k);
        return it == kb.end() ? 0 : static_cast<int>(it->second / 1024);
    };
    snap.total_mb = mb("MemTotal");
    snap.free_mb = mb("MemFree");
    snap.available_mb = kb.count("MemAvailable") ? mb("MemAvailable") : snap.free_mb;
    snap.used_mb = std::max(0, snap.total_mb - snap.available_mb);
    snap.anon_mb = mb("AnonPages");
    snap.buffers_mb = mb("Buffers");
    snap.shmem_mb = mb("Shmem");
    // /proc/meminfo "Cached" includes Shmem; separate pure page cache so caches aren't double-counted.
    snap.cached_mb = std::max(0, mb("Cached") - snap.shmem_mb);
    snap.reclaimable_mb = std::max(mb("SReclaimable"), mb("KReclaimable"));
    snap.dirty_mb = mb("Dirty");
    snap.swap_total_mb = mb("SwapTotal");
    snap.swap_used_mb = std::max(0, snap.swap_total_mb - mb("SwapFree"));
    return snap;
}

/* ==================== Logs & Native Log Window ==================== */

void push_system_logs(AppState *state, const std::string &source) {
    if (!state || (!state->monitor_view && !state->settings_view)) return;
    std::string src = (source == "shell" || source == "compositor" || source == "system" || source == "mcp")
                          ? source
                          : "apps";
    launch_async_task("logs:fetch", [state, src]() {
        std::string txt = collect_logs_bundle_text(src);
        std::ostringstream js;
        js << "window.__spinelLogsData && window.__spinelLogsData({"
           << "\"source\":\"" << src << "\","
           << "\"text\":\"" << json_escape(txt) << "\""
           << "});";
        post_js_to_main(state, js.str(), false);
    });
}

void clear_system_logs(AppState *state, const std::string &source) {
    if (!state) return;
    std::error_code ec;
    if (source == "mcp") {
        fs::path audit_log = fs::path(spinel_state_dir()) / "mcp_audit.log";
        fs::resize_file(audit_log, 0, ec);
    } else {
        fs::path app_log = fs::path(spinel_state_dir()) / "apps.log";
        fs::resize_file(app_log, 0, ec);
        append_app_log("[Logs] 已清空应用启动日志");
    }
    push_system_logs(state, source);
}

void open_native_log_window(AppState *state, const std::string &banner) {
    auto *ctx = new NativeLogWindowCtx{state, nullptr, nullptr, "apps", banner};

    GtkWidget *win = gtk_window_new();
    ctx->win = GTK_WINDOW(win);
    gtk_window_set_title(ctx->win, "Spinel OS 系统日志与诊断 (原生排障视图)");
    gtk_window_set_default_size(ctx->win, 880, 580);

    GtkWidget *root = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
    gtk_widget_set_margin_top(root, 12);
    gtk_widget_set_margin_bottom(root, 12);
    gtk_widget_set_margin_start(root, 12);
    gtk_widget_set_margin_end(root, 12);

    GtkWidget *bar = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    struct SrcBtn { const char *label; const char *src; };
    const SrcBtn btns[] = {
        {"应用 / Steam", "apps"},
        {"桌面壳 (spinel-shell)", "shell"},
        {"合成器 (labwc)", "compositor"},
        {"系统与环境", "system"}
    };
    for (const auto &b : btns) {
        GtkWidget *w = gtk_button_new_with_label(b.label);
        g_object_set_data_full(G_OBJECT(w), "log-src", g_strdup(b.src), g_free);
        g_signal_connect(w, "clicked", G_CALLBACK(on_native_log_tab_clicked), ctx);
        gtk_box_append(GTK_BOX(bar), w);
    }

    GtkWidget *spacer = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
    gtk_widget_set_hexpand(spacer, TRUE);
    gtk_box_append(GTK_BOX(bar), spacer);

    GtkWidget *refresh_btn = gtk_button_new_with_label("刷新");
    g_signal_connect(refresh_btn, "clicked", G_CALLBACK(on_native_log_refresh_clicked), ctx);
    gtk_box_append(GTK_BOX(bar), refresh_btn);

    GtkWidget *copy_btn = gtk_button_new_with_label("复制日志");
    g_signal_connect(copy_btn, "clicked", G_CALLBACK(on_native_log_copy_clicked), ctx);
    gtk_box_append(GTK_BOX(bar), copy_btn);

    gtk_box_append(GTK_BOX(root), bar);

    GtkWidget *scroll = gtk_scrolled_window_new();
    gtk_widget_set_vexpand(scroll, TRUE);
    gtk_widget_set_hexpand(scroll, TRUE);

    GtkWidget *tv = gtk_text_view_new();
    ctx->text_view = GTK_TEXT_VIEW(tv);
    gtk_text_view_set_editable(ctx->text_view, FALSE);
    gtk_text_view_set_monospace(ctx->text_view, TRUE);
    gtk_text_view_set_wrap_mode(ctx->text_view, GTK_WRAP_WORD_CHAR);
    gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scroll), tv);
    gtk_box_append(GTK_BOX(root), scroll);

    gtk_window_set_child(ctx->win, root);
    g_signal_connect_swapped(win, "destroy", G_CALLBACK(+[](gpointer data) {
        delete static_cast<NativeLogWindowCtx *>(data);
    }), ctx);

    refresh_native_log_view(ctx);
    gtk_window_present(ctx->win);
}

/* ==================== Security, Perms & Processes ==================== */

void push_perms_state(AppState *state) {
    if (!state || !state->settings_view) return;
    std::string out;
    int rc = 1;
    bool polkit_installed = fs::exists("/usr/lib/polkit-gnome/polkit-gnome-authentication-agent-1");
    bool polkit_running = run_argv_capture({"pgrep", "-f", "polkit-gnome-authentication-agent-1"}, out, rc) && rc == 0;
    bool portal_running = run_argv_capture({"pgrep", "-x", "xdg-desktop-portal"}, out, rc) && rc == 0;
    bool portal_gtk = run_argv_capture({"pgrep", "-x", "xdg-desktop-portal-gtk"}, out, rc) && rc == 0;
    bool portal_wlr = run_argv_capture({"pgrep", "-x", "xdg-desktop-portal-wlr"}, out, rc) && rc == 0;
    std::error_code ec;
    bool portal_conf = fs::exists("/etc/xdg/xdg-desktop-portal/spinelos-portals.conf", ec) ||
                       fs::exists("/etc/xdg/xdg-desktop-portal/portals.conf", ec);

    std::string login_user;
    if (struct passwd *pw = ::getpwuid(::getuid()); pw && pw->pw_name) {
        login_user = pw->pw_name;
    } else if (const char *u = std::getenv("USER"); u && *u) {
        login_user = u;
    }
    bool autologin_enabled = fs::exists("/etc/systemd/system/getty@tty1.service.d/autologin.conf", ec);
    bool greetd_installed = fs::exists("/usr/lib/systemd/system/greetd.service", ec) ||
                            fs::exists("/etc/systemd/system/greetd.service", ec);
    std::string st_out;
    int st_rc = 1;
    bool greetd_enabled = greetd_installed &&
                          run_argv_capture({"systemctl", "is-enabled", "greetd.service"}, st_out, st_rc) &&
                          st_rc == 0 && trim_copy(st_out) == "enabled";
    bool sshd_installed = fs::exists("/usr/lib/systemd/system/sshd.service", ec) ||
                          fs::exists("/etc/systemd/system/sshd.service", ec);
    bool sshd_active = sshd_installed &&
                       run_argv_capture({"systemctl", "is-active", "sshd.service"}, st_out, st_rc) &&
                       st_rc == 0 && trim_copy(st_out) == "active";
    bool sshd_enabled = sshd_installed &&
                        run_argv_capture({"systemctl", "is-enabled", "sshd.service"}, st_out, st_rc) &&
                        st_rc == 0 && trim_copy(st_out) == "enabled";
    bool sudo_nopass = run_argv_capture({"sudo", "-n", "true"}, st_out, st_rc) && st_rc == 0;

    std::vector<FlatpakPermEntry> apps;
    if (has_executable("flatpak")) {
        std::string list_out;
        int list_rc = 1;
        if (run_argv_capture({"flatpak", "list", "--app", "--columns=application,name"}, list_out, list_rc) && list_rc == 0) {
            std::istringstream iss(list_out);
            std::string line;
            while (std::getline(iss, line)) {
                line = trim_copy(line);
                if (line.empty()) continue;
                auto tab = line.find('\t');
                std::string id = trim_copy(tab == std::string::npos ? line : line.substr(0, tab));
                std::string name = trim_copy(tab == std::string::npos ? line : line.substr(tab + 1));
                if (!valid_app_id(id)) continue;
                apps.push_back(inspect_flatpak_app_perms(id, name.empty() ? id : name));
            }
        }
    }

    struct PortalEntry {
        std::string table;
        std::string id;
        std::string app;
        std::string perms;
    };
    std::vector<PortalEntry> portal_entries;
    if (has_executable("flatpak")) {
        std::string p_out;
        int p_rc = 1;
        if (run_argv_capture({"flatpak", "permission-show"}, p_out, p_rc) && p_rc == 0) {
            std::istringstream iss(p_out);
            std::string line;
            while (std::getline(iss, line)) {
                line = trim_copy(line);
                if (line.empty() || line.rfind("Table", 0) == 0) continue;
                std::istringstream ls(line);
                std::string tbl, pid, papp, rest;
                if (!(ls >> tbl >> pid >> papp)) continue;
                std::getline(ls, rest);
                rest = trim_copy(rest);
                if (valid_app_id(papp) || papp == "all") {
                    portal_entries.push_back({tbl, pid, papp, rest});
                }
            }
        }
    }

    std::ostringstream js;
    js << "window.__spinelPermsData && window.__spinelPermsData({"
       << "\"polkit_installed\":" << (polkit_installed ? "true" : "false") << ","
       << "\"polkit_running\":" << (polkit_running ? "true" : "false") << ","
       << "\"portal_running\":" << (portal_running ? "true" : "false") << ","
       << "\"portal_gtk\":" << (portal_gtk ? "true" : "false") << ","
       << "\"portal_wlr\":" << (portal_wlr ? "true" : "false") << ","
       << "\"portal_conf\":" << (portal_conf ? "true" : "false") << ","
       << "\"login_user\":\"" << json_escape(login_user) << "\","
       << "\"autologin_enabled\":" << (autologin_enabled ? "true" : "false") << ","
       << "\"greetd_installed\":" << (greetd_installed ? "true" : "false") << ","
       << "\"greetd_enabled\":" << (greetd_enabled ? "true" : "false") << ","
       << "\"sshd_installed\":" << (sshd_installed ? "true" : "false") << ","
       << "\"sshd_active\":" << (sshd_active ? "true" : "false") << ","
       << "\"sshd_enabled\":" << (sshd_enabled ? "true" : "false") << ","
       << "\"sudo_nopass\":" << (sudo_nopass ? "true" : "false") << ","
       << "\"apps\":[";
    for (size_t i = 0; i < apps.size(); ++i) {
        if (i > 0) js << ",";
        js << "{"
           << "\"id\":\"" << json_escape(apps[i].id) << "\","
           << "\"name\":\"" << json_escape(apps[i].name) << "\","
           << "\"home\":" << (apps[i].home ? "true" : "false") << ","
           << "\"host\":" << (apps[i].host ? "true" : "false") << ","
           << "\"network\":" << (apps[i].network ? "true" : "false") << ","
           << "\"devices\":" << (apps[i].devices ? "true" : "false") << ","
           << "\"dri\":" << (apps[i].dri ? "true" : "false") << ","
           << "\"audio\":" << (apps[i].audio ? "true" : "false")
           << "}";
    }
    js << "],\"portal_entries\":[";
    for (size_t i = 0; i < portal_entries.size(); ++i) {
        if (i > 0) js << ",";
        js << "{"
           << "\"table\":\"" << json_escape(portal_entries[i].table) << "\","
           << "\"id\":\"" << json_escape(portal_entries[i].id) << "\","
           << "\"app\":\"" << json_escape(portal_entries[i].app) << "\","
           << "\"perms\":\"" << json_escape(portal_entries[i].perms) << "\""
           << "}";
    }
    js << "]});";
    eval_js(state->settings_view, js.str());
    push_sandbox_state(state);
}

void apply_flatpak_perm(AppState *state, const std::string &payload) {
    if (!has_executable("flatpak")) return;
    std::string app_id, key, val;
    std::istringstream iss(payload);
    std::string line;
    while (std::getline(iss, line)) {
        line = trim_copy(line);
        if (line.rfind("app=", 0) == 0) app_id = line.substr(4);
        else if (line.rfind("key=", 0) == 0) key = line.substr(4);
        else if (line.rfind("val=", 0) == 0) val = line.substr(4);
    }
    if (!valid_app_id(app_id)) return;
    bool enable = (val == "true" || val == "1");
    std::string flag;
    if (key == "home") flag = enable ? "--filesystem=home" : "--nofilesystem=home";
    else if (key == "host") flag = enable ? "--filesystem=host" : "--nofilesystem=host";
    else if (key == "network") flag = enable ? "--share=network" : "--unshare=network";
    else if (key == "devices") flag = enable ? "--device=all" : "--nodevice=all";
    else if (key == "dri") flag = enable ? "--device=dri" : "--nodevice=dri";
    else if (key == "audio") flag = enable ? "--socket=pulseaudio" : "--nosocket=pulseaudio";
    else return;

    std::string out;
    int rc = 1;
    run_argv_capture({"flatpak", "override", "--user", flag, app_id}, out, rc);
    append_app_log("[Perms] flatpak override " + flag + " " + app_id + (rc == 0 ? " (OK)" : " (ERR)"));
    if (state && state->settings_view) {
        std::string msg = rc == 0 ? ("已更新 " + app_id + " 权限 (" + flag + ")，重启该应用生效。") : ("权限修改失败: " + out);
        eval_js(state->settings_view,
                "window.__spinelPermsFeedback && window.__spinelPermsFeedback(" +
                    std::string(rc == 0 ? "true" : "false") + ",\"" + json_escape(msg) + "\");");
    }
    push_perms_state(state);
}

void reset_flatpak_app_perms(AppState *state, const std::string &app_id) {
    if (!valid_app_id(app_id) || !has_executable("flatpak")) return;
    std::string out;
    int rc = 1;
    run_argv_capture({"flatpak", "override", "--user", "--reset", app_id}, out, rc);
    append_app_log("[Perms] 恢复应用默认权限: " + app_id);
    if (state && state->settings_view) {
        std::string msg = rc == 0 ? ("已将 " + app_id + " 权限恢复为应用默认。") : ("重置失败: " + out);
        eval_js(state->settings_view,
                "window.__spinelPermsFeedback && window.__spinelPermsFeedback(" +
                    std::string(rc == 0 ? "true" : "false") + ",\"" + json_escape(msg) + "\");");
    }
    push_perms_state(state);
}

void reset_portal_perm(AppState *state, const std::string &payload) {
    if (!has_executable("flatpak")) return;
    std::string table, pid, app_id;
    std::istringstream iss(payload);
    std::string line;
    while (std::getline(iss, line)) {
        line = trim_copy(line);
        if (line.rfind("table=", 0) == 0) table = line.substr(6);
        else if (line.rfind("id=", 0) == 0) pid = line.substr(3);
        else if (line.rfind("app=", 0) == 0) app_id = line.substr(4);
    }
    if (table.empty() || pid.empty() || app_id.empty()) return;
    std::string out;
    int rc = 1;
    run_argv_capture({"flatpak", "permission-remove", table, pid, app_id}, out, rc);
    append_app_log("[Perms] 撤销动态授权记录: " + table + " / " + pid + " / " + app_id);
    push_perms_state(state);
}

void restart_polkit_agent(AppState *state) {
    const char *agent = "/usr/lib/polkit-gnome/polkit-gnome-authentication-agent-1";
    if (!fs::exists(agent)) {
        if (state && state->settings_view) {
            eval_js(state->settings_view,
                    "window.__spinelPermsFeedback && window.__spinelPermsFeedback(false, \"尚未安装 polkit-gnome，请先运行 ./scripts/dev-deploy.sh --full 安装权限代理组件。\");");
        }
        return;
    }
    bool healthy_in_session = false;
    {
        std::string p_out;
        int p_rc = 1;
        if (run_argv_capture({"pgrep", "-f", "polkit-gnome-authentication-agent-1"}, p_out, p_rc) && p_rc == 0) {
            for (const auto &pid_str : split_lines(p_out)) {
                std::string tpid = trim_copy(pid_str);
                if (tpid.empty()) continue;
                std::ifstream cg("/proc/" + tpid + "/cgroup");
                std::string cg_txt((std::istreambuf_iterator<char>(cg)), std::istreambuf_iterator<char>());
                if (cg_txt.find("session-") != std::string::npos) {
                    healthy_in_session = true;
                    break;
                }
            }
        }
    }
    if (healthy_in_session) {
        if (state && state->settings_view) {
            eval_js(state->settings_view,
                    "window.__spinelPermsFeedback && window.__spinelPermsFeedback(true, \"Polkit 代理已在当前图形会话正常运行。\");");
        }
        push_perms_state(state);
        return;
    }
    spawn_argv_detached({"sh", "-c", "pkill -f '/usr/lib/polkit-gnome/[p]olkit-gnome-authentication-agent-1' 2>/dev/null || true; sleep 0.1; setsid -f /usr/lib/polkit-gnome/polkit-gnome-authentication-agent-1 >/tmp/spinel-polkit.log 2>&1 </dev/null"});
    append_app_log("[Perms] 已启动 Polkit 管理员授权弹窗代理");
    if (state) {
        g_timeout_add(400, +[](gpointer d) -> gboolean {
            auto *st = static_cast<AppState *>(d);
            if (!st || st->shutting_down.load()) return G_SOURCE_REMOVE;
            eval_js(st->settings_view,
                    "window.__spinelPermsFeedback && window.__spinelPermsFeedback(true, \"Polkit 管理员授权弹窗代理已就绪。\");");
            push_perms_state(st);
            return G_SOURCE_REMOVE;
        }, state);
    }
}

void reload_desktop_portals(AppState *state) {
    spawn_argv_detached({"sh", "-c", "dbus-update-activation-environment --systemd WAYLAND_DISPLAY XDG_CURRENT_DESKTOP GTK_THEME 2>/dev/null || true; systemctl --user restart xdg-desktop-portal xdg-desktop-portal-gtk xdg-desktop-portal-wlr >/dev/null 2>&1 || true"});
    append_app_log("[Perms] 已重载 xdg-desktop-portal 权限弹窗网关");
    if (state) {
        g_timeout_add(600, +[](gpointer d) -> gboolean {
            auto *st = static_cast<AppState *>(d);
            if (!st || st->shutting_down.load()) return G_SOURCE_REMOVE;
            eval_js(st->settings_view,
                    "window.__spinelPermsFeedback && window.__spinelPermsFeedback(true, \"已重载权限弹窗服务。\");");
            push_perms_state(st);
            return G_SOURCE_REMOVE;
        }, state);
    }
}

namespace {

bool run_perms_sudo_cmd(const std::vector<std::string> &args,
                        const std::string &password,
                        std::string &out,
                        int &rc) {
    std::string probe_out;
    int probe_rc = 1;
    bool nopass = run_argv_capture({"sudo", "-n", "true"}, probe_out, probe_rc) && probe_rc == 0;
    if (!nopass && password.empty()) {
        out = "需要当前用户管理员密码（sudo）才能修改系统登录或 SSH 配置。";
        rc = 2;
        return false;
    }
    std::vector<std::string> cmd = nopass
        ? std::vector<std::string>{"sudo", "-n"}
        : std::vector<std::string>{"sudo", "-S", "-p", ""};
    cmd.insert(cmd.end(), args.begin(), args.end());
    return run_argv_stdin_capture(cmd, nopass ? "" : password, out, rc) && rc == 0;
}

void post_perms_feedback_and_refresh(AppState *state, bool ok, const std::string &msg) {
    append_app_log(std::string("[Perms] ") + (ok ? "" : "[ERR] ") + msg);
    if (!state) return;
    struct RefreshCtx {
        AppState *state;
        bool ok;
        std::string msg;
    };
    auto *ctx = new RefreshCtx{state, ok, msg};
    g_idle_add(+[](gpointer d) -> gboolean {
        std::unique_ptr<RefreshCtx> c(static_cast<RefreshCtx *>(d));
        if (c->state && !c->state->shutting_down.load() && c->state->settings_view) {
            eval_js(c->state->settings_view,
                    "window.__spinelPermsFeedback && window.__spinelPermsFeedback(" +
                        std::string(c->ok ? "true" : "false") + ",\"" + json_escape(c->msg) + "\");");
            push_perms_state(c->state);
        }
        return G_SOURCE_REMOVE;
    }, ctx);
}

}  // namespace

bool is_valid_login_username(const std::string &user) {
    if (user.empty() || user.size() > 32 || user == "root") return false;
    unsigned char first = static_cast<unsigned char>(user[0]);
    if (!(first >= 'a' && first <= 'z') && first != '_') return false;
    for (unsigned char c : user) {
        if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-') continue;
        return false;
    }
    return true;
}

bool parse_login_mode_value(const std::string &raw, std::string &out_mode) {
    std::string m = trim_copy(raw);
    if (m == "autologin" || m == "password") {
        out_mode = m;
        return true;
    }
    return false;
}

void set_login_mode(AppState *state, const std::string &payload) {
    std::string raw_mode, password;
    std::istringstream iss(payload);
    std::string line;
    while (std::getline(iss, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.rfind("mode=", 0) == 0) raw_mode = trim_copy(line.substr(5));
        else if (line.rfind("password=", 0) == 0) password = line.substr(9);
    }
    std::string mode;
    if (!parse_login_mode_value(raw_mode, mode)) {
        post_perms_feedback_and_refresh(state, false, "无效的登录方式参数（仅支持 autologin / password）。");
        return;
    }
    std::string user;
    if (struct passwd *pw = ::getpwuid(::getuid()); pw && pw->pw_name) {
        user = pw->pw_name;
    } else if (const char *u = std::getenv("USER"); u && *u) {
        user = u;
    }
    if (mode == "autologin" && !is_valid_login_username(user)) {
        post_perms_feedback_and_refresh(state, false, "无法识别当前普通用户名，已拒绝修改自动登录配置。");
        return;
    }

    launch_async_task("perms:login-mode", [state, mode, user, password]() {
        std::vector<std::string> args = {"/usr/local/bin/spinel-login-setup"};
        if (mode == "autologin") {
            args.push_back("--autologin");
            args.push_back(user);
        } else {
            args.push_back("--password-login");
        }
        std::string out;
        int rc = 1;
        bool ok = run_perms_sudo_cmd(args, password, out, rc);
        if (ok) {
            std::string msg = (mode == "autologin")
                ? ("已开启「开机自动登录（" + user + "）」，下次重启将直接进入桌面，无需输入密码。")
                : "已切换为「开机账号密码登录（greetd）」，下次重启或注销后生效。";
            post_perms_feedback_and_refresh(state, true, msg);
        } else {
            std::string detail = trim_copy(out);
            if (detail.find("incorrect password") != std::string::npos || detail.find("Sorry") != std::string::npos) {
                detail = "管理员密码验证失败，请重试。";
            } else if (detail.empty()) {
                detail = "执行 spinel-login-setup 失败 (exit=" + std::to_string(rc) + ")";
            }
            post_perms_feedback_and_refresh(state, false, "修改登录方式失败: " + detail);
        }
    });
}

void set_ssh_service(AppState *state, const std::string &payload) {
    std::string enable_str, password;
    std::istringstream iss(payload);
    std::string line;
    while (std::getline(iss, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.rfind("enable=", 0) == 0) enable_str = trim_copy(line.substr(7));
        else if (line.rfind("password=", 0) == 0) password = line.substr(9);
    }
    bool enable = (enable_str == "true" || enable_str == "1");
    std::error_code ec;
    bool sshd_installed = fs::exists("/usr/lib/systemd/system/sshd.service", ec) ||
                          fs::exists("/etc/systemd/system/sshd.service", ec);
    if (enable && !sshd_installed) {
        post_perms_feedback_and_refresh(state, false, "系统未安装 OpenSSH，请先在终端执行：sudo pacman -S --needed openssh");
        return;
    }

    launch_async_task("perms:ssh", [state, enable, password]() {
        std::vector<std::string> args = {"systemctl", enable ? "enable" : "disable", "--now", "sshd.service"};
        std::string out;
        int rc = 1;
        bool ok = run_perms_sudo_cmd(args, password, out, rc);
        if (ok) {
            post_perms_feedback_and_refresh(
                state, true,
                enable ? "已启动并设置开机自启 SSH 远程维护服务 (sshd)。"
                       : "已停止并关闭开机自启 SSH 远程维护服务 (sshd)。");
        } else {
            std::string detail = trim_copy(out);
            if (detail.find("incorrect password") != std::string::npos || detail.find("Sorry") != std::string::npos) {
                detail = "管理员密码验证失败，请重试。";
            } else if (detail.empty()) {
                detail = "systemctl 操作失败 (exit=" + std::to_string(rc) + ")";
            }
            post_perms_feedback_and_refresh(state, false, "修改 SSH 服务失败: " + detail);
        }
    });
}

void push_process_list(AppState *state) {
    if (!state || (!state->monitor_view && !state->settings_view)) return;
    static unsigned long long prev_total = 0;
    static unsigned long long prev_idle = 0;
    static std::map<int, unsigned long long> prev_proc_ticks;

    unsigned long long cur_total = 0, cur_idle = 0;
    read_total_cpu_jiffies(cur_total, cur_idle);
    unsigned long long delta_total = (prev_total > 0 && cur_total > prev_total) ? (cur_total - prev_total) : 0;
    unsigned long long delta_idle = (prev_idle > 0 && cur_idle >= prev_idle) ? (cur_idle - prev_idle) : 0;
    double sys_cpu = (delta_total > 0)
        ? std::clamp(100.0 * static_cast<double>(delta_total - delta_idle) / static_cast<double>(delta_total), 0.0, 100.0)
        : 0.0;
    long num_cpus = std::max(1L, sysconf(_SC_NPROCESSORS_ONLN));
    long page_kb = std::max(1L, sysconf(_SC_PAGESIZE) / 1024);

    uid_t my_uid = getuid();
    std::map<int, unsigned long long> next_ticks;
    std::vector<ProcRow> rows;
    int total_procs = 0;

    std::error_code ec;
    for (const auto &entry : fs::directory_iterator("/proc", ec)) {
        std::string fname = entry.path().filename().string();
        if (fname.empty() || !std::all_of(fname.begin(), fname.end(), ::isdigit)) continue;
        int pid = std::atoi(fname.c_str());
        if (pid <= 0) continue;
        ++total_procs;

        std::ifstream stat_ifs(entry.path() / "stat");
        if (!stat_ifs.is_open()) continue;
        std::string stat_line;
        std::getline(stat_ifs, stat_line);
        auto lp = stat_line.find('(');
        auto rp = stat_line.rfind(')');
        if (lp == std::string::npos || rp == std::string::npos || rp <= lp) continue;

        std::string comm = stat_line.substr(lp + 1, rp - lp - 1);
        std::istringstream rest(stat_line.substr(rp + 2));
        std::string state_ch;
        long ppid = 0, pgrp = 0, sess = 0, tty = 0, tpgid = 0;
        unsigned long flags = 0, minflt = 0, cminflt = 0, majflt = 0, cmajflt = 0;
        unsigned long long utime = 0, stime = 0;
        long cutime = 0, cstime = 0, prio = 0, nicev = 0, nthreads = 0, itreal = 0;
        unsigned long long start = 0, vsize = 0;
        long rss_pages = 0;
        rest >> state_ch >> ppid >> pgrp >> sess >> tty >> tpgid >> flags >> minflt >> cminflt
             >> majflt >> cmajflt >> utime >> stime >> cutime >> cstime >> prio >> nicev
             >> nthreads >> itreal >> start >> vsize >> rss_pages;

        unsigned long long p_ticks = utime + stime;
        next_ticks[pid] = p_ticks;
        double cpu_pct = 0.0;
        if (delta_total > 0) {
            auto it = prev_proc_ticks.find(pid);
            if (it != prev_proc_ticks.end() && p_ticks >= it->second) {
                cpu_pct = 100.0 * static_cast<double>(p_ticks - it->second) * static_cast<double>(num_cpus) /
                          static_cast<double>(delta_total);
            }
        }
        long rss_mb = (rss_pages * page_kb) / 1024;
        std::ifstream rollup_ifs(entry.path() / "smaps_rollup");
        if (rollup_ifs.is_open()) {
            std::string rline;
            while (std::getline(rollup_ifs, rline)) {
                if (rline.rfind("Pss:", 0) == 0) {
                    long pss_kb = std::strtol(rline.c_str() + 4, nullptr, 10);
                    if (pss_kb > 0) rss_mb = pss_kb / 1024;
                    break;
                }
            }
        }
        if (rss_mb < 2 && cpu_pct < 0.2) continue;

        struct stat st_buf{};
        bool own = (::stat(entry.path().c_str(), &st_buf) == 0 && st_buf.st_uid == my_uid);

        std::string cmdline;
        std::ifstream cmd_ifs(entry.path() / "cmdline", std::ios::binary);
        if (cmd_ifs.is_open()) {
            std::string raw((std::istreambuf_iterator<char>(cmd_ifs)), std::istreambuf_iterator<char>());
            for (char &c : raw) if (c == '\0') c = ' ';
            cmdline = trim_copy(raw);
            if (cmdline.size() > 96) cmdline = cmdline.substr(0, 93) + "...";
        }
        if (cmdline.empty()) cmdline = comm;

        bool is_core = (pid <= 2 || comm == "labwc" || comm == "spinel-shell" || comm == "systemd" ||
                        comm == "dbus-daemon" || comm == "dbus-broker");
        rows.push_back({pid, comm, cmdline, cpu_pct, rss_mb, is_core, own});
    }

    prev_total = cur_total;
    prev_idle = cur_idle;
    prev_proc_ticks = std::move(next_ticks);

    std::sort(rows.begin(), rows.end(), [](const ProcRow &a, const ProcRow &b) {
        if (std::abs(a.cpu_pct - b.cpu_pct) > 0.4) return a.cpu_pct > b.cpu_pct;
        return a.rss_mb > b.rss_mb;
    });
    if (rows.size() > 60) rows.resize(60);

    int mem_used = 0;
    std::string mem_str = detect_mem_usage(&mem_used);
    CpuDetailSnapshot cpu_det = collect_cpu_detail_snapshot();
    MemoryDetailSnapshot mem_det = collect_memory_detail_snapshot();
    static spinel::net_traffic::NetTrafficSampler net_sampler;
    const int64_t net_now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
    spinel::net_traffic::NetTrafficSnapshot net_det = net_sampler.sample_host(net_now_ms);
    const bool sudo_nopass = cached_monitor_sudo_nopass(false);

    std::ostringstream js;
    js << "window.__spinelProcessList && window.__spinelProcessList({"
       << "\"cpu_pct\":" << static_cast<int>(sys_cpu + 0.5) << ","
       << "\"mem\":\"" << json_escape(mem_str) << "\","
       << "\"tmpfs_bytes\":";
    if (const auto bytes = tmpfs_used_bytes("/tmp")) js << *bytes;
    else js << "null";
    js << ",\"memory_cleanup_running\":" << (state->memory_cleanup_running ? "true" : "false") << ","
       << "\"sudo_nopass\":" << (sudo_nopass ? "true" : "false") << ","
       << "\"total_procs\":" << total_procs << ","
       << "\"cpu_detail\":{"
       << "\"model\":\"" << json_escape(cpu_det.model) << "\","
       << "\"physical_cores\":" << cpu_det.physical_cores << ","
       << "\"logical_cores\":" << cpu_det.logical_cores << ",";
    if (cpu_det.temp_c >= 0.0) {
        char tbuf[16];
        std::snprintf(tbuf, sizeof(tbuf), "%.1f", cpu_det.temp_c);
        js << "\"temp_c\":" << tbuf << ",";
    } else {
        js << "\"temp_c\":null,";
    }
    js << "\"avg_mhz\":" << cpu_det.avg_mhz << ","
       << "\"max_mhz\":" << cpu_det.max_mhz << ","
       << "\"governor\":\"" << json_escape(cpu_det.governor) << "\","
       << "\"cache_l1d\":\"" << json_escape(cpu_det.cache_l1d) << "\","
       << "\"cache_l1i\":\"" << json_escape(cpu_det.cache_l1i) << "\","
       << "\"cache_l2\":\"" << json_escape(cpu_det.cache_l2) << "\","
       << "\"cache_l3\":\"" << json_escape(cpu_det.cache_l3) << "\","
       << "\"core_temps\":[";
    for (size_t i = 0; i < cpu_det.core_temps.size(); ++i) {
        if (i > 0) js << ",";
        char tbuf[16];
        std::snprintf(tbuf, sizeof(tbuf), "%.1f", cpu_det.core_temps[i].temp_c);
        js << "{\"label\":\"" << json_escape(cpu_det.core_temps[i].label) << "\",\"temp_c\":" << tbuf << "}";
    }
    js << "],\"cores\":[";
    for (size_t i = 0; i < cpu_det.cores.size(); ++i) {
        if (i > 0) js << ",";
        char pbuf[16];
        std::snprintf(pbuf, sizeof(pbuf), "%.1f", cpu_det.cores[i].pct);
        js << "{\"id\":" << cpu_det.cores[i].id << ",\"pct\":" << pbuf << ",\"mhz\":" << cpu_det.cores[i].mhz << "}";
    }
    js << "]},"
       << "\"mem_detail\":{"
       << "\"total_mb\":" << mem_det.total_mb << ","
       << "\"available_mb\":" << mem_det.available_mb << ","
       << "\"used_mb\":" << mem_det.used_mb << ","
       << "\"free_mb\":" << mem_det.free_mb << ","
       << "\"anon_mb\":" << mem_det.anon_mb << ","
       << "\"buffers_mb\":" << mem_det.buffers_mb << ","
       << "\"cached_mb\":" << mem_det.cached_mb << ","
       << "\"reclaimable_mb\":" << mem_det.reclaimable_mb << ","
       << "\"dirty_mb\":" << mem_det.dirty_mb << ","
       << "\"shmem_mb\":" << mem_det.shmem_mb << ","
       << "\"swap_total_mb\":" << mem_det.swap_total_mb << ","
       << "\"swap_used_mb\":" << mem_det.swap_used_mb
       << "},"
       << "\"net_detail\":{"
       << "\"rx_bps\":" << std::fixed << std::setprecision(1) << net_det.rx_bps << ","
       << "\"tx_bps\":" << net_det.tx_bps << ","
       << "\"peak_rx_bps\":" << net_det.peak_rx_bps << ","
       << "\"peak_tx_bps\":" << net_det.peak_tx_bps << ","
       << "\"session_rx_bytes\":" << net_det.session_rx_bytes << ","
       << "\"session_tx_bytes\":" << net_det.session_tx_bytes << ","
       << "\"total_rx_bytes\":" << net_det.total_rx_bytes << ","
       << "\"total_tx_bytes\":" << net_det.total_tx_bytes << ","
       << "\"primary_iface\":\"" << json_escape(net_det.primary_iface) << "\","
       << "\"primary_kind\":\"" << json_escape(net_det.primary_kind) << "\","
       << "\"has_tunnel_active\":" << (net_det.has_tunnel_active ? "true" : "false") << ","
       << "\"rx_history\":[";
    for (size_t i = 0; i < net_det.rx_history.size(); ++i) {
        if (i > 0) js << ",";
        js << net_det.rx_history[i];
    }
    js << "],\"tx_history\":[";
    for (size_t i = 0; i < net_det.tx_history.size(); ++i) {
        if (i > 0) js << ",";
        js << net_det.tx_history[i];
    }
    js << "],\"interfaces\":[";
    for (size_t i = 0; i < net_det.interfaces.size(); ++i) {
        if (i > 0) js << ",";
        const auto &ifn = net_det.interfaces[i];
        js << "{"
           << "\"name\":\"" << json_escape(ifn.name) << "\","
           << "\"kind\":\"" << json_escape(ifn.kind) << "\","
           << "\"is_physical\":" << (ifn.is_physical ? "true" : "false") << ","
           << "\"is_tunnel\":" << (ifn.is_tunnel ? "true" : "false") << ","
           << "\"is_up\":" << (ifn.is_up ? "true" : "false") << ","
           << "\"counted_in_total\":" << (ifn.counted_in_total ? "true" : "false") << ","
           << "\"rx_bps\":" << ifn.rx_bps << ","
           << "\"tx_bps\":" << ifn.tx_bps << ","
           << "\"total_rx_bytes\":" << ifn.total_rx_bytes << ","
           << "\"total_tx_bytes\":" << ifn.total_tx_bytes << ","
           << "\"session_rx_bytes\":" << ifn.session_rx_bytes << ","
           << "\"session_tx_bytes\":" << ifn.session_tx_bytes
           << "}";
    }
    js << "]},"
       << "\"procs\":[";
    for (size_t i = 0; i < rows.size(); ++i) {
        if (i > 0) js << ",";
        char cbuf[16];
        std::snprintf(cbuf, sizeof(cbuf), "%.1f", rows[i].cpu_pct);
        js << "{"
           << "\"pid\":" << rows[i].pid << ","
           << "\"name\":\"" << json_escape(rows[i].name) << "\","
           << "\"cmd\":\"" << json_escape(rows[i].cmd) << "\","
           << "\"cpu\":" << cbuf << ","
           << "\"mem_mb\":" << rows[i].rss_mb << ","
           << "\"is_core\":" << (rows[i].is_core ? "true" : "false") << ","
           << "\"own\":" << (rows[i].own ? "true" : "false")
           << "}";
    }
    js << "]});";
    eval_js(state->monitor_view, js.str());
    eval_js(state->settings_view, js.str());
}

void cleanup_monitor_memory(AppState *state, const std::string &payload) {
#if SPINEL_HAS_WEBKIT
    GApplication *app = g_application_get_default();
    if (!state || !state->monitor_view || !app || state->memory_cleanup_running) return;
    auto kv = parse_monitor_kv(payload);
    std::string mode = kv.count("mode") ? trim_copy(kv["mode"]) : "auto";
    std::string password = kv.count("password") ? kv["password"] : "";
    bool sudo_nopass = cached_monitor_sudo_nopass(true);
    if (mode.empty() || mode == "auto") {
        if (sudo_nopass || !password.empty()) {
            mode = "deep";
        } else {
            eval_js(state->monitor_view,
                    "window.__spinelMemoryCleanupNeedAuth && window.__spinelMemoryCleanupNeedAuth();");
            return;
        }
    }

    struct Cleanup {
        GApplication *app = nullptr;
        AppState *state = nullptr;
        std::string mode;
        std::string password;
        bool sudo_nopass = false;
        TempMemoryCleanup temporary;
        bool kernel_attempted = false;
        bool kernel_dropped = false;
        std::string kernel_error;
        int cache_freed_mb = 0;
        int free_gained_mb = 0;
        int avail_gained_mb = 0;
        int dirty_flushed_mb = 0;
        int anon_mb = 0;
    };
    auto *cleanup = new Cleanup();
    cleanup->app = app;
    cleanup->state = state;
    cleanup->mode = mode;
    cleanup->password = password;
    cleanup->sudo_nopass = sudo_nopass;
    state->memory_cleanup_running = true;
    g_application_hold(app);
    g_autoptr(GTask) task = g_task_new(app, nullptr,
        +[](GObject *, GAsyncResult *async, gpointer data) {
            auto *cleanup = static_cast<Cleanup *>(data);
            std::unique_ptr<Cleanup> worker_res(
                static_cast<Cleanup *>(g_task_propagate_pointer(G_TASK(async), nullptr)));
            if (worker_res) {
                cleanup->temporary = worker_res->temporary;
                cleanup->kernel_attempted = worker_res->kernel_attempted;
                cleanup->kernel_dropped = worker_res->kernel_dropped;
                cleanup->kernel_error = worker_res->kernel_error;
                cleanup->cache_freed_mb = worker_res->cache_freed_mb;
                cleanup->free_gained_mb = worker_res->free_gained_mb;
                cleanup->avail_gained_mb = worker_res->avail_gained_mb;
                cleanup->dirty_flushed_mb = worker_res->dirty_flushed_mb;
                cleanup->anon_mb = worker_res->anon_mb;
            } else {
                cleanup->temporary.incomplete = true;
            }

            auto *session = webkit_network_session_get_default();
            auto *manager = webkit_network_session_get_website_data_manager(session);
            webkit_website_data_manager_clear(manager, WEBKIT_WEBSITE_DATA_MEMORY_CACHE, 0, nullptr,
                +[](GObject *source, GAsyncResult *async, gpointer data) {
                    std::unique_ptr<Cleanup> cleanup(static_cast<Cleanup *>(data));
                    const bool cache_cleared = webkit_website_data_manager_clear_finish(
                        WEBKIT_WEBSITE_DATA_MANAGER(source), async, nullptr);
                    const bool heap_released = malloc_trim(0) != 0;
                    cleanup->state->memory_cleanup_running = false;

                    const auto &temporary = cleanup->temporary;
                    std::ostringstream script;
                    script << "if(window.__spinelMemoryCleanupResult){window.__spinelMemoryCleanupResult({"
                           << "\"mode\":\"" << json_escape(cleanup->mode) << "\","
                           << "\"kernel_attempted\":" << (cleanup->kernel_attempted ? "true" : "false") << ","
                           << "\"kernel_dropped\":" << (cleanup->kernel_dropped ? "true" : "false") << ","
                           << "\"kernel_error\":\"" << json_escape(cleanup->kernel_error) << "\","
                           << "\"cache_freed_mb\":" << cleanup->cache_freed_mb << ","
                           << "\"free_gained_mb\":" << cleanup->free_gained_mb << ","
                           << "\"avail_gained_mb\":" << cleanup->avail_gained_mb << ","
                           << "\"dirty_flushed_mb\":" << cleanup->dirty_flushed_mb << ","
                           << "\"anon_mb\":" << cleanup->anon_mb << ","
                           << "\"directories\":" << temporary.directories_removed << ","
                           << "\"tmpfs_bytes\":";
                    if (temporary.released_bytes) script << *temporary.released_bytes;
                    else script << "null";
                    script << ",\"incomplete\":" << (temporary.incomplete ? "true" : "false")
                           << ",\"cache_cleared\":" << (cache_cleared ? "true" : "false")
                           << ",\"heap_released\":" << (heap_released ? "true" : "false")
                           << "});} else if(window.__spinelMemoryCleanup||window.__spinelTempCleanup){"
                           << "(window.__spinelMemoryCleanup||window.__spinelTempCleanup)("
                           << temporary.directories_removed << ",";
                    if (temporary.released_bytes) script << *temporary.released_bytes;
                    else script << "null";
                    script << "," << (temporary.incomplete ? "true" : "false")
                           << "," << (cache_cleared ? "true" : "false")
                           << "," << (heap_released ? "true" : "false") << ");}";
                    eval_js(cleanup->state->monitor_view, script.str());
                    g_application_release(cleanup->app);
                }, cleanup);
        }, cleanup);
    g_task_set_task_data(task, new std::tuple<std::string, std::string, bool>(mode, password, sudo_nopass),
        +[](gpointer p) { delete static_cast<std::tuple<std::string, std::string, bool> *>(p); });
    g_task_run_in_thread(task, +[](GTask *task, gpointer, gpointer task_data, GCancellable *) {
        const auto *cfg = static_cast<const std::tuple<std::string, std::string, bool> *>(task_data);
        const std::string &mode = std::get<0>(*cfg);
        const std::string &password = std::get<1>(*cfg);
        const bool nopass = std::get<2>(*cfg);

        auto *out_res = new Cleanup{};
        MemoryDetailSnapshot before = collect_memory_detail_snapshot();
        out_res->temporary = clean_temp_memory("/tmp");

        if (mode == "deep") {
            out_res->kernel_attempted = true;
            static constexpr const char *kDropCachesScript =
                "sync && echo 3 > /proc/sys/vm/drop_caches && "
                "if [ -w /proc/sys/vm/compact_memory ]; then echo 1 > /proc/sys/vm/compact_memory || true; fi";
            std::vector<std::string> cmd = nopass
                ? std::vector<std::string>{"sudo", "-n", "sh", "-c", kDropCachesScript}
                : std::vector<std::string>{"sudo", "-S", "-p", "", "sh", "-c", kDropCachesScript};
            std::string cmd_out;
            int rc = 1;
            if (!nopass && password.empty()) {
                out_res->kernel_error = "需要管理员密码授权以释放内核页缓存";
            } else if (run_argv_stdin_capture(cmd, nopass ? "" : password, cmd_out, rc) && rc == 0) {
                out_res->kernel_dropped = true;
                append_app_log("[Monitor] 已同步脏页并释放内核 PageCache/Dentries/Inodes");
            } else {
                out_res->kernel_error = nopass ? "内核缓存释放权限不足" : "管理员密码验证失败，无法释放内核页缓存";
            }
        }

        MemoryDetailSnapshot after = collect_memory_detail_snapshot();
        const int cache_before = before.buffers_mb + before.cached_mb + before.reclaimable_mb;
        const int cache_after = after.buffers_mb + after.cached_mb + after.reclaimable_mb;
        out_res->cache_freed_mb = std::max(0, cache_before - cache_after);
        out_res->free_gained_mb = after.free_mb - before.free_mb;
        out_res->avail_gained_mb = after.available_mb - before.available_mb;
        out_res->dirty_flushed_mb = std::max(0, before.dirty_mb - after.dirty_mb);
        out_res->anon_mb = after.anon_mb;

        g_task_return_pointer(task, out_res, +[](gpointer result) {
            delete static_cast<Cleanup *>(result);
        });
    });
#else
    (void)state;
    (void)payload;
#endif
}

void kill_process_by_pid(AppState *state, int pid, bool force) {
    if (pid <= 1 || pid == getpid()) {
        if (state) {
            const char *self_err =
                "window.__spinelProcsFeedback && window.__spinelProcsFeedback(false, \"无法结束系统核心自身进程。\");";
            eval_js(state->monitor_view, self_err);
            eval_js(state->settings_view, self_err);
        }
        return;
    }
    int sig = force ? SIGKILL : SIGTERM;
    int rc = ::kill(static_cast<pid_t>(pid), sig);
    bool ok = (rc == 0);
    std::string msg = ok
        ? ("已向进程 PID " + std::to_string(pid) + (force ? " 发送强制结束 (SIGKILL)" : " 发送结束信号 (SIGTERM)"))
        : ("无法结束 PID " + std::to_string(pid) + "（可能需要管理员权限或进程已退出）");
    append_app_log("[Proc] " + msg);
    if (state) {
        std::string script =
            "window.__spinelProcsFeedback && window.__spinelProcsFeedback(" +
            std::string(ok ? "true" : "false") + ",\"" + json_escape(msg) + "\");";
        eval_js(state->monitor_view, script);
        eval_js(state->settings_view, script);
    }
    if (state) {
        g_timeout_add(180, +[](gpointer d) -> gboolean {
            auto *st = static_cast<AppState *>(d);
            if (!st || st->shutting_down.load()) return G_SOURCE_REMOVE;
            push_process_list(st);
            return G_SOURCE_REMOVE;
        }, state);
    }
}

