#include "shell/desktop_widgets.hpp"
#include "shell_internal.hpp"

#include "ai/agent_tracker.hpp"
#include "ai/os_atomics.hpp"
#include "ai/task_inbox.hpp"
#include "common.hpp"
#include "desktop_widgets_model.hpp"
#include "process_task.hpp"
#include "system_control.hpp"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

namespace fs = std::filesystem;

namespace shell_internal {

namespace {

struct TelemetrySample {
    double cpu_pct = 0.0;
    double ram_used_gb = 0.0;
    double ram_total_gb = 0.0;
    double ram_pct = 0.0;
    int gpu_temp_c = -1;
};

struct NetSpeedSample {
    double rx_bps = 0.0;
    double tx_bps = 0.0;
    std::string iface;
};

struct WidgetCardRuntime {
    spinel::widgets::DesktopWidgetSpec spec;
    NativeShellState *ns = nullptr;
    GtkWidget *card = nullptr;
    GtkWidget *primary_lbl = nullptr;
    GtkWidget *secondary_lbl = nullptr;
    GtkWidget *meter_da = nullptr;
    GtkWidget *action_btn = nullptr;
    double cpu_pct = 0.0;
    double ram_pct = 0.0;
    bool timer_running = false;
    int remaining_sec = 1500;
    std::string drop_status;
    std::string last_watch_text;
    int64_t last_watch_ms = 0;
    std::shared_ptr<std::atomic<bool>> watch_in_flight = std::make_shared<std::atomic<bool>>(false);
    int drag_start_x = 0;
    int drag_start_y = 0;
    double drag_ptr_start_x = 0.0;
    double drag_ptr_start_y = 0.0;
    bool dragging = false;
    bool drag_moved = false;
};

struct WidgetTransientState {
    std::string kind;
    bool timer_running = false;
    int remaining_sec = 1500;
    std::string drop_status;
    std::string last_watch_text;
    int64_t last_watch_ms = 0;
};

struct WidgetsRuntime {
    std::vector<std::unique_ptr<WidgetCardRuntime>> cards;
    unsigned long long prev_cpu_total = 0;
    unsigned long long prev_cpu_idle = 0;
    unsigned long long prev_net_rx = 0;
    unsigned long long prev_net_tx = 0;
    int64_t prev_net_ms = 0;
    int dragging_count = 0;
    bool reload_deferred = false;
    int64_t ignore_monitor_until_ms = 0;
    std::shared_ptr<std::atomic<bool>> alive = std::make_shared<std::atomic<bool>>(false);
};

WidgetsRuntime &widgets_rt() {
    static WidgetsRuntime rt;
    return rt;
}

int64_t now_mono_ms() {
    return g_get_monotonic_time() / 1000;
}

bool run_argv_capture_timeout(const std::vector<std::string> &argv,
                              std::string &out,
                              int &rc_out,
                              int timeout_ms = 4000) {
    out.clear();
    rc_out = -1;
    if (argv.empty()) return false;

    int pipefd[2]{-1, -1};
    if (::pipe2(pipefd, O_CLOEXEC) != 0) return false;

    pid_t pid = ::fork();
    if (pid < 0) {
        ::close(pipefd[0]);
        ::close(pipefd[1]);
        return false;
    }
    if (pid == 0) {
        ::signal(SIGCHLD, SIG_DFL);
        ::signal(SIGPIPE, SIG_DFL);
        ::close(pipefd[0]);
        ::dup2(pipefd[1], STDOUT_FILENO);
        ::dup2(pipefd[1], STDERR_FILENO);
        if (pipefd[1] > STDERR_FILENO) ::close(pipefd[1]);
        std::vector<char *> cargv;
        cargv.reserve(argv.size() + 1);
        for (const auto &s : argv) cargv.push_back(const_cast<char *>(s.c_str()));
        cargv.push_back(nullptr);
        ::execvp(cargv[0], cargv.data());
        _exit(127);
    }
    ::close(pipefd[1]);

    const int64_t deadline = now_mono_ms() + timeout_ms;
    char buf[1024];
    constexpr size_t kMaxOut = 8192;
    bool timed_out = false;
    while (out.size() < kMaxOut) {
        int64_t rem = deadline - now_mono_ms();
        if (rem <= 0) {
            timed_out = true;
            break;
        }
        struct pollfd pfd{pipefd[0], POLLIN, 0};
        int prc = ::poll(&pfd, 1, static_cast<int>(std::min<int64_t>(rem, 250)));
        if (prc > 0 && (pfd.revents & (POLLIN | POLLHUP))) {
            ssize_t n = ::read(pipefd[0], buf, std::min(sizeof(buf), kMaxOut - out.size()));
            if (n <= 0) break;
            out.append(buf, static_cast<size_t>(n));
        } else if (prc < 0 && errno != EINTR) {
            break;
        }
    }
    ::close(pipefd[0]);

    int st = 0;
    if (::waitpid(pid, &st, timed_out ? WNOHANG : 0) == 0 && timed_out) {
        ::kill(pid, SIGKILL);
        ::waitpid(pid, &st, 0);
        rc_out = 124;
        if (out.empty()) out = "(命令执行超时)";
        return false;
    }
    rc_out = WIFEXITED(st) ? WEXITSTATUS(st) : 1;
    return true;
}

bool parse_hex_rgb(const std::string &hex, double &r, double &g, double &b) {
    std::string s = trim_copy(hex);
    if (!s.empty() && s[0] == '#') s.erase(0, 1);
    if (s.size() != 6) return false;
    unsigned int val = 0;
    if (std::sscanf(s.c_str(), "%x", &val) != 1) return false;
    r = ((val >> 16) & 0xFF) / 255.0;
    g = ((val >> 8) & 0xFF) / 255.0;
    b = (val & 0xFF) / 255.0;
    return true;
}

TelemetrySample sample_host_hud() {
    TelemetrySample t;
    auto &rt = widgets_rt();

    std::ifstream stat_in("/proc/stat");
    std::string cpu_lbl;
    unsigned long long u = 0, n = 0, sy = 0, id = 0, io = 0, ir = 0, si = 0, st = 0;
    if (stat_in >> cpu_lbl >> u >> n >> sy >> id >> io >> ir >> si >> st) {
        unsigned long long idle = id + io;
        unsigned long long total = u + n + sy + idle + ir + si + st;
        if (rt.prev_cpu_total > 0 && total > rt.prev_cpu_total) {
            unsigned long long dt = total - rt.prev_cpu_total;
            unsigned long long di = (idle >= rt.prev_cpu_idle) ? (idle - rt.prev_cpu_idle) : 0;
            t.cpu_pct = std::clamp(100.0 * static_cast<double>(dt - di) / static_cast<double>(dt), 0.0, 100.0);
        }
        rt.prev_cpu_total = total;
        rt.prev_cpu_idle = idle;
    }

    std::ifstream mem_in("/proc/meminfo");
    std::string k;
    unsigned long long kb = 0;
    std::string unit;
    unsigned long long mem_total_kb = 0, mem_avail_kb = 0;
    while (mem_in >> k >> kb >> unit) {
        if (k == "MemTotal:") mem_total_kb = kb;
        else if (k == "MemAvailable:") mem_avail_kb = kb;
        if (mem_total_kb && mem_avail_kb) break;
    }
    if (mem_total_kb > 0) {
        unsigned long long used_kb = (mem_total_kb > mem_avail_kb) ? (mem_total_kb - mem_avail_kb) : 0;
        t.ram_total_gb = static_cast<double>(mem_total_kb) / (1024.0 * 1024.0);
        t.ram_used_gb = static_cast<double>(used_kb) / (1024.0 * 1024.0);
        t.ram_pct = std::clamp(100.0 * static_cast<double>(used_kb) / static_cast<double>(mem_total_kb), 0.0, 100.0);
    }

    std::error_code ec;
    for (const auto &card : fs::directory_iterator("/sys/class/drm", ec)) {
        std::string name = card.path().filename().string();
        if (name.rfind("card", 0) != 0 || name.find('-') != std::string::npos) continue;
        fs::path hwmon_dir = card.path() / "device" / "hwmon";
        if (!fs::is_directory(hwmon_dir, ec)) continue;
        for (const auto &hw : fs::directory_iterator(hwmon_dir, ec)) {
            std::string raw_temp = trim_copy(read_first_line((hw.path() / "temp1_input").string()));
            if (!raw_temp.empty()) {
                long mv = std::atol(raw_temp.c_str());
                if (mv > 1000 && mv < 150000) {
                    t.gpu_temp_c = static_cast<int>(mv / 1000);
                    break;
                }
            }
        }
        if (t.gpu_temp_c >= 0) break;
    }
    return t;
}

std::string format_mm_ss(int sec) {
    sec = std::max(0, sec);
    int m = sec / 60;
    int s = sec % 60;
    char buf[32]{};
    std::snprintf(buf, sizeof(buf), "%02d:%02d", m, s);
    return buf;
}

std::string format_rate_bps(double bps) {
    char buf[48]{};
    if (bps < 1024.0) {
        std::snprintf(buf, sizeof(buf), "%.0f B/s", std::max(0.0, bps));
    } else if (bps < 1024.0 * 1024.0) {
        std::snprintf(buf, sizeof(buf), "%.1f KB/s", bps / 1024.0);
    } else if (bps < 1024.0 * 1024.0 * 1024.0) {
        std::snprintf(buf, sizeof(buf), "%.2f MB/s", bps / (1024.0 * 1024.0));
    } else {
        std::snprintf(buf, sizeof(buf), "%.2f GB/s", bps / (1024.0 * 1024.0 * 1024.0));
    }
    return buf;
}

NetSpeedSample sample_host_net_speed(int64_t now_ms) {
    NetSpeedSample sample;
    std::ifstream ifs("/proc/net/dev");
    if (!ifs.is_open()) return sample;

    std::string line;
    unsigned long long total_rx = 0;
    unsigned long long total_tx = 0;
    unsigned long long top_bytes = 0;
    while (std::getline(ifs, line)) {
        auto colon = line.find(':');
        if (colon == std::string::npos) continue;
        std::string iface = trim_copy(line.substr(0, colon));
        if (iface == "lo" || iface.rfind("docker", 0) == 0 ||
            iface.rfind("veth", 0) == 0 || iface.rfind("br-", 0) == 0) {
            continue;
        }
        std::istringstream iss(line.substr(colon + 1));
        unsigned long long rx_bytes = 0, rx_pkts = 0, rx_errs = 0, rx_drop = 0,
                           rx_fifo = 0, rx_frame = 0, rx_comp = 0, rx_multi = 0,
                           tx_bytes = 0;
        if (iss >> rx_bytes >> rx_pkts >> rx_errs >> rx_drop >> rx_fifo >> rx_frame >> rx_comp >> rx_multi >> tx_bytes) {
            total_rx += rx_bytes;
            total_tx += tx_bytes;
            if (rx_bytes + tx_bytes >= top_bytes) {
                top_bytes = rx_bytes + tx_bytes;
                sample.iface = iface;
            }
        }
    }

    auto &rt = widgets_rt();
    if (rt.prev_net_ms > 0 && now_ms > rt.prev_net_ms) {
        double dt = static_cast<double>(now_ms - rt.prev_net_ms) / 1000.0;
        if (dt > 0.05) {
            if (total_rx >= rt.prev_net_rx) {
                sample.rx_bps = static_cast<double>(total_rx - rt.prev_net_rx) / dt;
            }
            if (total_tx >= rt.prev_net_tx) {
                sample.tx_bps = static_cast<double>(total_tx - rt.prev_net_tx) / dt;
            }
        }
    }
    rt.prev_net_rx = total_rx;
    rt.prev_net_tx = total_tx;
    rt.prev_net_ms = now_ms;
    return sample;
}

struct ChecklistEntry {
    bool checked = false;
    std::string text;
};

std::vector<ChecklistEntry> parse_checklist_entries(const std::string &content) {
    std::vector<ChecklistEntry> out;
    for (const auto &raw_ln : split_lines(content)) {
        std::string ln = trim_copy(raw_ln);
        if (ln.empty()) continue;
        ChecklistEntry e;
        if (ln.rfind("[x] ", 0) == 0 || ln.rfind("[X] ", 0) == 0) {
            e.checked = true;
            e.text = trim_copy(ln.substr(4));
        } else if (ln.rfind("[ ] ", 0) == 0) {
            e.checked = false;
            e.text = trim_copy(ln.substr(4));
        } else {
            e.checked = false;
            e.text = ln;
        }
        if (!e.text.empty()) out.push_back(std::move(e));
        if (out.size() >= 8) break;
    }
    return out;
}

std::string serialize_checklist_entries(const std::vector<ChecklistEntry> &items) {
    std::ostringstream oss;
    for (size_t i = 0; i < items.size(); ++i) {
        if (i > 0) oss << "\n";
        oss << (items[i].checked ? "[x] " : "[ ] ") << items[i].text;
    }
    return oss.str();
}

std::string normalized_drop_mode(const std::string &raw) {
    std::string m = to_lower_copy(trim_copy(raw));
    if (m == "png" || m == "jpg" || m == "jpeg" || m == "zip" || m == "sha256" || m == "webp") {
        return (m == "jpeg") ? "jpg" : m;
    }
    return "webp";
}

const char *drop_mode_prompt(const std::string &mode) {
    if (mode == "png") return "⬇ 拖入 JPG / WebP / BMP\n自动就地转存为无损 .png";
    if (mode == "jpg") return "⬇ 拖入 PNG / WebP / BMP\n自动就地转存为高质量 .jpg";
    if (mode == "zip") return "⬇ 拖入文件或文件夹\n一键就地打包生成 .zip 归档";
    if (mode == "sha256") return "⬇ 拖入任意本地文件\n实时计算 SHA256 并自动复制";
    return "⬇ 拖入 PNG / JPG / BMP\n自动就地转存为高质量 .webp";
}

void finish_card_drag(WidgetCardRuntime *cr) {
    if (!cr || !cr->dragging) return;
    cr->dragging = false;
    auto &rt = widgets_rt();
    if (rt.dragging_count > 0) --rt.dragging_count;
    if (cr->card) {
        gtk_widget_remove_css_class(cr->card, "is-dragging");
        gtk_widget_set_cursor(cr->card, nullptr);
    }
    if (cr->drag_moved) {
        rt.ignore_monitor_until_ms = now_mono_ms() + 600;
        spinel::widgets::upsert_desktop_widget(cr->spec);
    }
    if (rt.dragging_count == 0 && rt.reload_deferred && cr->ns) {
        rt.reload_deferred = false;
        NativeShellState *ns = cr->ns;
        auto alive = rt.alive;
        g_idle_add(+[](gpointer d) -> gboolean {
            auto *p = static_cast<std::pair<std::shared_ptr<std::atomic<bool>>, NativeShellState *> *>(d);
            std::unique_ptr<std::pair<std::shared_ptr<std::atomic<bool>>, NativeShellState *>> own(p);
            if (own->first && own->first->load() && own->second) {
                reload_desktop_widgets(own->second);
            }
            return G_SOURCE_REMOVE;
        }, new std::pair<std::shared_ptr<std::atomic<bool>>, NativeShellState *>(alive, ns));
    }
}

void draw_hud_bars_cb(GtkDrawingArea *, cairo_t *cr, int w, int h, gpointer d) {
    auto *card_rt = static_cast<WidgetCardRuntime *>(d);
    if (!card_rt || w <= 10 || h <= 6) return;
    double ar = 0.22, ag = 0.74, ab = 0.97;
    parse_hex_rgb(card_rt->spec.accent, ar, ag, ab);

    auto draw_bar = [&](double y, double pct, double r, double g, double b) {
        double radius = 3.0;
        double bw = static_cast<double>(w);
        double bh = 6.0;
        cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, 0.14);
        cairo_new_sub_path(cr);
        cairo_arc(cr, bw - radius, y + radius, radius, -G_PI_2, 0);
        cairo_arc(cr, bw - radius, y + bh - radius, radius, 0, G_PI_2);
        cairo_arc(cr, radius, y + bh - radius, radius, G_PI_2, G_PI);
        cairo_arc(cr, radius, y + radius, radius, G_PI, 3 * G_PI_2);
        cairo_close_path(cr);
        cairo_fill(cr);

        double fill_w = std::max(bh, bw * std::clamp(pct / 100.0, 0.0, 1.0));
        cairo_set_source_rgba(cr, r, g, b, 0.92);
        cairo_new_sub_path(cr);
        cairo_arc(cr, fill_w - radius, y + radius, radius, -G_PI_2, 0);
        cairo_arc(cr, fill_w - radius, y + bh - radius, radius, 0, G_PI_2);
        cairo_arc(cr, radius, y + bh - radius, radius, G_PI_2, G_PI);
        cairo_arc(cr, radius, y + radius, radius, G_PI, 3 * G_PI_2);
        cairo_close_path(cr);
        cairo_fill(cr);
    };
    draw_bar(2.0, card_rt->cpu_pct, ar, ag, ab);
    draw_bar(14.0, card_rt->ram_pct, 0.56, 0.85, 0.45);
}

std::vector<std::string> parse_dropped_file_paths(const GValue *val) {
    std::vector<std::string> paths;
    if (G_VALUE_HOLDS(val, GDK_TYPE_FILE_LIST)) {
        auto *list = static_cast<GSList *>(g_value_get_boxed(val));
        for (GSList *it = list; it; it = it->next) {
            if (GFile *gf = G_FILE(it->data)) {
                g_autofree gchar *p = g_file_get_path(gf);
                if (p && *p) paths.emplace_back(p);
            }
        }
        return paths;
    }
    if (G_VALUE_HOLDS_STRING(val)) {
        const char *raw = g_value_get_string(val);
        if (!raw) return paths;
        std::istringstream iss(raw);
        std::string line;
        while (std::getline(iss, line)) {
            line = trim_copy(line);
            if (line.empty()) continue;
            if (line.rfind("file://", 0) == 0) {
                g_autoptr(GFile) gf = g_file_new_for_uri(line.c_str());
                g_autofree gchar *p = gf ? g_file_get_path(gf) : nullptr;
                if (p && *p) paths.emplace_back(p);
            } else if (line[0] == '/') {
                paths.push_back(line);
            }
        }
    }
    return paths;
}

void refresh_widget_cards_data(NativeShellState *ns) {
    auto &rt = widgets_rt();
    if (!ns || rt.cards.empty() || !rt.alive || !rt.alive->load()) return;

    bool need_hud = false;
    bool need_radar = false;
    bool need_net = false;
    for (const auto &c : rt.cards) {
        if (!c->card) continue;
        if (c->spec.kind == "system_hud") need_hud = true;
        else if (c->spec.kind == "agent_radar") need_radar = true;
        else if (c->spec.kind == "net_speed") need_net = true;
    }

    const int64_t now_ms = now_mono_ms();
    TelemetrySample hud;
    if (need_hud) hud = sample_host_hud();

    NetSpeedSample net_spd;
    if (need_net) net_spd = sample_host_net_speed(now_ms);

    std::vector<spinel::ai::WindowBindingRef> wins;
    std::vector<spinel::ai::AgentSessionInfo> sessions;
    std::vector<spinel::ai::ApprovalRequestInfo> approvals;
    if (need_radar) {
        for (const auto &w : list_tracked_windows()) {
            wins.push_back({w.id, w.app_id, w.title, w.activated});
        }
        sessions = spinel::ai::reconcile_agent_sessions(0, 300, true, wins);
        approvals = spinel::ai::list_pending_approvals();
    }

    auto alive_tok = rt.alive;

    for (auto &c : rt.cards) {
        if (!c->card) continue;
        const std::string &kind = c->spec.kind;
        if (kind == "system_hud") {
            c->cpu_pct = hud.cpu_pct;
            c->ram_pct = hud.ram_pct;
            char pbuf[128]{};
            std::snprintf(pbuf, sizeof(pbuf), "CPU %.0f%%   RAM %.1f / %.1f GiB",
                          hud.cpu_pct, hud.ram_used_gb, hud.ram_total_gb);
            if (c->primary_lbl) gtk_label_set_text(GTK_LABEL(c->primary_lbl), pbuf);
            if (c->secondary_lbl) {
                std::string gtxt = hud.gpu_temp_c >= 0
                    ? ("GPU 核心温度 " + std::to_string(hud.gpu_temp_c) + "°C")
                    : "实时系统负载监测中";
                gtk_label_set_text(GTK_LABEL(c->secondary_lbl), gtxt.c_str());
            }
            if (c->meter_da) gtk_widget_queue_draw(c->meter_da);
        } else if (kind == "live_clock") {
            std::time_t now = std::time(nullptr);
            std::tm lt{};
            localtime_r(&now, &lt);
            char tbuf[32]{};
            char dbuf[64]{};
            std::strftime(tbuf, sizeof(tbuf), "%H:%M:%S", &lt);
            static const char *const kWeekdays[] = {"星期日", "星期一", "星期二", "星期三", "星期四", "星期五", "星期六"};
            std::snprintf(dbuf, sizeof(dbuf), "%04d年%02d月%02d日 · %s",
                          lt.tm_year + 1900, lt.tm_mon + 1, lt.tm_mday,
                          kWeekdays[std::clamp(lt.tm_wday, 0, 6)]);
            if (c->primary_lbl) gtk_label_set_text(GTK_LABEL(c->primary_lbl), tbuf);
            if (c->secondary_lbl) gtk_label_set_text(GTK_LABEL(c->secondary_lbl), dbuf);
        } else if (kind == "net_speed") {
            auto scale_net_pct = [](double bps) {
                if (bps <= 0.0) return 2.0;
                double mbps = (bps * 8.0) / (1000.0 * 1000.0);
                double norm = std::log10(1.0 + mbps * 10.0) / std::log10(1.0 + 1000.0 * 10.0);
                return std::clamp(norm * 100.0, 4.0, 100.0);
            };
            c->cpu_pct = scale_net_pct(net_spd.rx_bps);
            c->ram_pct = scale_net_pct(net_spd.tx_bps);
            std::string ptxt = "↓ " + format_rate_bps(net_spd.rx_bps) + "   ↑ " + format_rate_bps(net_spd.tx_bps);
            if (c->primary_lbl) gtk_label_set_text(GTK_LABEL(c->primary_lbl), ptxt.c_str());
            if (c->secondary_lbl) {
                std::string stxt = net_spd.iface.empty()
                    ? "未检测到活跃网卡"
                    : ("活跃接口: " + net_spd.iface);
                gtk_label_set_text(GTK_LABEL(c->secondary_lbl), stxt.c_str());
            }
            if (c->meter_da) gtk_widget_queue_draw(c->meter_da);
        } else if (kind == "clock_countdown") {
            std::time_t now = std::time(nullptr);
            std::tm lt{};
            localtime_r(&now, &lt);
            char cbuf[32]{};
            std::strftime(cbuf, sizeof(cbuf), "%H:%M:%S", &lt);
            if (c->timer_running && c->remaining_sec > 0) --c->remaining_sec;
            if (c->remaining_sec == 0) c->timer_running = false;
            if (c->primary_lbl) {
                std::string txt = format_mm_ss(c->remaining_sec) + "  ·  " + cbuf;
                gtk_label_set_text(GTK_LABEL(c->primary_lbl), txt.c_str());
            }
            if (c->action_btn) {
                gtk_button_set_label(GTK_BUTTON(c->action_btn), c->timer_running ? "暂停" : "开始");
            }
        } else if (kind == "agent_radar") {
            int active_cnt = 0;
            std::string top_line;
            for (const auto &s : sessions) {
                if (s.status == spinel::ai::AgentSessionStatus::Running ||
                    s.status == spinel::ai::AgentSessionStatus::WaitingUser) {
                    ++active_cnt;
                    if (top_line.empty()) top_line = s.agent + " · " + (s.summary.empty() ? s.title : s.summary);
                }
            }
            std::string ptxt = "活跃会话 " + std::to_string(active_cnt) + "  ·  待审批 " + std::to_string(approvals.size());
            if (c->primary_lbl) gtk_label_set_text(GTK_LABEL(c->primary_lbl), ptxt.c_str());
            if (c->secondary_lbl) {
                gtk_label_set_text(GTK_LABEL(c->secondary_lbl),
                                   top_line.empty() ? "所有 Agent 当前空闲" : top_line.c_str());
            }
        } else if (kind == "command_watch") {
            std::vector<std::string> argv;
            if (spinel::widgets::is_safe_widget_watch_command(c->spec.command, argv) &&
                !c->watch_in_flight->load() &&
                (c->last_watch_ms == 0 || now_ms - c->last_watch_ms >= 5000)) {
                c->last_watch_ms = now_ms;
                c->watch_in_flight->store(true);
                std::string wid = c->spec.id;
                auto in_flight = c->watch_in_flight;
                launch_async_task("widget:watch:" + wid, [ns, wid, argv, alive_tok, in_flight]() {
                    std::string out;
                    int rc = 1;
                    run_argv_capture_timeout(argv, out, rc, 4000);
                    std::string cleaned;
                    int line_cnt = 0;
                    for (const auto &ln : split_lines(out)) {
                        if (trim_copy(ln).empty()) continue;
                        if (!cleaned.empty()) cleaned.push_back('\n');
                        cleaned += ln;
                        if (++line_cnt >= 6) break;
                    }
                    if (cleaned.empty()) cleaned = "(无输出)";
                    in_flight->store(false);
                    struct Update {
                        std::shared_ptr<std::atomic<bool>> alive;
                        NativeShellState *ns;
                        std::string wid;
                        std::string text;
                    };
                    auto *u = new Update{alive_tok, ns, wid, cleaned};
                    g_idle_add(+[](gpointer ptr) -> gboolean {
                        std::unique_ptr<Update> up(static_cast<Update *>(ptr));
                        if (!up->alive || !up->alive->load() || !up->ns) return G_SOURCE_REMOVE;
                        for (auto &card : widgets_rt().cards) {
                            if (card->spec.id == up->wid && card->primary_lbl) {
                                card->last_watch_text = up->text;
                                gtk_label_set_text(GTK_LABEL(card->primary_lbl), up->text.c_str());
                                break;
                            }
                        }
                        return G_SOURCE_REMOVE;
                    }, u);
                });
            }
        } else if (kind == "drop_tool" && c->secondary_lbl && !c->drop_status.empty()) {
            gtk_label_set_text(GTK_LABEL(c->secondary_lbl), c->drop_status.c_str());
        }
    }
}

void remove_card_with_melt(NativeShellState *ns, const std::string &wid, GtkWidget *card) {
    if (card) gtk_widget_add_css_class(card, "is-melting");
    struct MeltCtx {
        std::shared_ptr<std::atomic<bool>> alive;
        NativeShellState *ns;
        std::string id;
    };
    g_timeout_add(180, +[](gpointer ptr) -> gboolean {
        std::unique_ptr<MeltCtx> mc(static_cast<MeltCtx *>(ptr));
        if (!mc->alive || !mc->alive->load() || !mc->ns) return G_SOURCE_REMOVE;
        widgets_rt().ignore_monitor_until_ms = now_mono_ms() + 600;
        spinel::widgets::remove_desktop_widget(mc->id);
        reload_desktop_widgets(mc->ns);
        return G_SOURCE_REMOVE;
    }, new MeltCtx{widgets_rt().alive, ns, wid});
}

}  // namespace

void reload_desktop_widgets(NativeShellState *ns) {
    if (!ns || !ns->desktop_overlay) return;
    auto &rt = widgets_rt();

    std::map<std::string, WidgetTransientState> preserved;
    for (auto &c : rt.cards) {
        WidgetTransientState ts;
        ts.kind = c->spec.kind;
        ts.timer_running = c->timer_running;
        ts.remaining_sec = c->remaining_sec;
        ts.drop_status = c->drop_status;
        ts.last_watch_text = c->last_watch_text;
        ts.last_watch_ms = c->last_watch_ms;
        preserved[c->spec.id] = std::move(ts);
        if (c->card) {
            gtk_overlay_remove_overlay(GTK_OVERLAY(ns->desktop_overlay), c->card);
        }
    }
    rt.cards.clear();
    rt.dragging_count = 0;
    rt.reload_deferred = false;

    auto specs = spinel::widgets::load_desktop_widgets();
    int area_w = std::max(800, ns->desktop_grid_width + 32);
    int next_y = 54;
    auto alive_tok = rt.alive;

    for (const auto &spec : specs) {
        auto card_rt = std::make_unique<WidgetCardRuntime>();
        card_rt->spec = spec;
        card_rt->ns = ns;
        card_rt->remaining_sec = spec.duration_sec;
        auto pit = preserved.find(spec.id);
        if (pit != preserved.end() && pit->second.kind == spec.kind) {
            card_rt->timer_running = pit->second.timer_running;
            card_rt->remaining_sec = pit->second.remaining_sec;
            card_rt->drop_status = pit->second.drop_status;
            card_rt->last_watch_text = pit->second.last_watch_text;
            card_rt->last_watch_ms = pit->second.last_watch_ms;
        }

        GtkWidget *card = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
        gtk_widget_add_css_class(card, "spinel-desk-widget");
        gtk_widget_set_size_request(card, std::clamp(spec.width, 220, 400), -1);
        gtk_widget_set_halign(card, GTK_ALIGN_START);
        gtk_widget_set_valign(card, GTK_ALIGN_START);

        // Header bar (drag handle + title + melt close button)
        GtkWidget *hdr = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
        gtk_widget_add_css_class(hdr, "spinel-desk-widget-hdr");
        gtk_widget_set_cursor_from_name(hdr, "grab");

        GtkWidget *dot = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
        gtk_widget_add_css_class(dot, "spinel-desk-widget-dot");
        gtk_widget_set_size_request(dot, 8, 8);
        gtk_widget_set_valign(dot, GTK_ALIGN_CENTER);

        GtkWidget *title = gtk_label_new(spec.title.empty() ? "桌面微件" : spec.title.c_str());
        gtk_widget_add_css_class(title, "spinel-desk-widget-title");
        gtk_widget_set_hexpand(title, TRUE);
        gtk_widget_set_halign(title, GTK_ALIGN_START);
        gtk_label_set_ellipsize(GTK_LABEL(title), PANGO_ELLIPSIZE_END);

        GtkWidget *close_btn = gtk_button_new_with_label("×");
        gtk_button_set_has_frame(GTK_BUTTON(close_btn), FALSE);
        gtk_widget_add_css_class(close_btn, "spinel-desk-widget-close");
        gtk_widget_set_tooltip_text(close_btn, "移除此桌面微件");
        g_object_set_data_full(G_OBJECT(close_btn), "widget-id", g_strdup(spec.id.c_str()), g_free);
        g_object_set_data(G_OBJECT(close_btn), "widget-card", card);
        g_signal_connect(close_btn, "clicked", G_CALLBACK(+[](GtkButton *btn, gpointer d) {
            auto *n = static_cast<NativeShellState *>(d);
            const char *wid = static_cast<const char *>(g_object_get_data(G_OBJECT(btn), "widget-id"));
            GtkWidget *cw = GTK_WIDGET(g_object_get_data(G_OBJECT(btn), "widget-card"));
            if (wid && *wid) remove_card_with_melt(n, wid, cw);
        }), ns);

        gtk_box_append(GTK_BOX(hdr), dot);
        gtk_box_append(GTK_BOX(hdr), title);
        gtk_box_append(GTK_BOX(hdr), close_btn);
        gtk_box_append(GTK_BOX(card), hdr);

        if (!spec.subtitle.empty()) {
            GtkWidget *sub = gtk_label_new(spec.subtitle.c_str());
            gtk_widget_add_css_class(sub, "spinel-desk-widget-sub");
            gtk_widget_set_halign(sub, GTK_ALIGN_START);
            gtk_label_set_ellipsize(GTK_LABEL(sub), PANGO_ELLIPSIZE_END);
            gtk_box_append(GTK_BOX(card), sub);
        }

        if (spec.kind == "system_hud") {
            GtkWidget *p = gtk_label_new("CPU --%   RAM -- / -- GiB");
            gtk_widget_add_css_class(p, "spinel-desk-widget-mono");
            gtk_widget_set_halign(p, GTK_ALIGN_START);
            GtkWidget *da = gtk_drawing_area_new();
            gtk_widget_set_size_request(da, 220, 24);
            gtk_widget_set_hexpand(da, TRUE);
            gtk_drawing_area_set_draw_func(GTK_DRAWING_AREA(da), draw_hud_bars_cb, card_rt.get(), nullptr);
            GtkWidget *s = gtk_label_new("正在采集硬件读数...");
            gtk_widget_add_css_class(s, "spinel-desk-widget-sub");
            gtk_widget_set_halign(s, GTK_ALIGN_START);
            gtk_box_append(GTK_BOX(card), p);
            gtk_box_append(GTK_BOX(card), da);
            gtk_box_append(GTK_BOX(card), s);
            card_rt->primary_lbl = p;
            card_rt->secondary_lbl = s;
            card_rt->meter_da = da;
        } else if (spec.kind == "live_clock") {
            GtkWidget *p = gtk_label_new("--:--:--");
            gtk_widget_add_css_class(p, "spinel-desk-widget-big");
            gtk_widget_set_halign(p, GTK_ALIGN_START);
            GtkWidget *s = gtk_label_new("同步系统时间中...");
            gtk_widget_add_css_class(s, "spinel-desk-widget-sub");
            gtk_widget_set_halign(s, GTK_ALIGN_START);
            gtk_box_append(GTK_BOX(card), p);
            gtk_box_append(GTK_BOX(card), s);
            card_rt->primary_lbl = p;
            card_rt->secondary_lbl = s;
        } else if (spec.kind == "net_speed") {
            GtkWidget *p = gtk_label_new("↓ 0 B/s   ↑ 0 B/s");
            gtk_widget_add_css_class(p, "spinel-desk-widget-mono");
            gtk_widget_set_halign(p, GTK_ALIGN_START);
            GtkWidget *da = gtk_drawing_area_new();
            gtk_widget_set_size_request(da, 220, 24);
            gtk_widget_set_hexpand(da, TRUE);
            gtk_drawing_area_set_draw_func(GTK_DRAWING_AREA(da), draw_hud_bars_cb, card_rt.get(), nullptr);
            GtkWidget *s = gtk_label_new("正在采样网络速率...");
            gtk_widget_add_css_class(s, "spinel-desk-widget-sub");
            gtk_widget_set_halign(s, GTK_ALIGN_START);
            gtk_box_append(GTK_BOX(card), p);
            gtk_box_append(GTK_BOX(card), da);
            gtk_box_append(GTK_BOX(card), s);
            card_rt->primary_lbl = p;
            card_rt->secondary_lbl = s;
            card_rt->meter_da = da;
        } else if (spec.kind == "checklist") {
            auto entries = parse_checklist_entries(spec.content);
            if (entries.empty()) {
                entries = {{false, "点击勾选实时保存进度"}};
            }
            GtkWidget *list_box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 4);
            for (size_t idx = 0; idx < entries.size(); ++idx) {
                GtkWidget *chk = gtk_check_button_new_with_label(entries[idx].text.c_str());
                gtk_widget_add_css_class(chk, "spinel-desk-widget-check");
                gtk_check_button_set_active(GTK_CHECK_BUTTON(chk), entries[idx].checked ? TRUE : FALSE);
                if (GtkWidget *lbl = gtk_check_button_get_child(GTK_CHECK_BUTTON(chk))) {
                    gtk_label_set_wrap(GTK_LABEL(lbl), TRUE);
                    gtk_label_set_wrap_mode(GTK_LABEL(lbl), PANGO_WRAP_WORD_CHAR);
                }
                g_object_set_data(G_OBJECT(chk), "chk-idx", GINT_TO_POINTER(static_cast<int>(idx)));
                g_signal_connect(chk, "toggled", G_CALLBACK(+[](GtkCheckButton *btn, gpointer d) {
                    auto *cr = static_cast<WidgetCardRuntime *>(d);
                    if (!cr) return;
                    int item_idx = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(btn), "chk-idx"));
                    auto cur_items = parse_checklist_entries(cr->spec.content);
                    if (item_idx >= 0 && static_cast<size_t>(item_idx) < cur_items.size()) {
                        cur_items[static_cast<size_t>(item_idx)].checked =
                            (gtk_check_button_get_active(btn) == TRUE);
                        cr->spec.content = serialize_checklist_entries(cur_items);
                        widgets_rt().ignore_monitor_until_ms = now_mono_ms() + 600;
                        spinel::widgets::upsert_desktop_widget(cr->spec);
                    }
                }), card_rt.get());
                gtk_box_append(GTK_BOX(list_box), chk);
            }
            gtk_box_append(GTK_BOX(card), list_box);
        } else if (spec.kind == "clock_countdown") {
            GtkWidget *p = gtk_label_new(format_mm_ss(card_rt->remaining_sec).c_str());
            gtk_widget_add_css_class(p, "spinel-desk-widget-big");
            gtk_widget_set_halign(p, GTK_ALIGN_START);
            GtkWidget *btns = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
            GtkWidget *start_btn = gtk_button_new_with_label(card_rt->timer_running ? "暂停" : "开始");
            gtk_widget_add_css_class(start_btn, "spinel-ai-mini-btn");
            gtk_widget_add_css_class(start_btn, "is-primary");
            GtkWidget *rst_btn = gtk_button_new_with_label("重置");
            gtk_widget_add_css_class(rst_btn, "spinel-ai-mini-btn");
            g_signal_connect(start_btn, "clicked", G_CALLBACK(+[](GtkButton *, gpointer d) {
                auto *cr = static_cast<WidgetCardRuntime *>(d);
                if (!cr) return;
                if (cr->remaining_sec <= 0) cr->remaining_sec = cr->spec.duration_sec;
                cr->timer_running = !cr->timer_running;
                if (cr->action_btn) gtk_button_set_label(GTK_BUTTON(cr->action_btn), cr->timer_running ? "暂停" : "开始");
            }), card_rt.get());
            g_signal_connect(rst_btn, "clicked", G_CALLBACK(+[](GtkButton *, gpointer d) {
                auto *cr = static_cast<WidgetCardRuntime *>(d);
                if (!cr) return;
                cr->timer_running = false;
                cr->remaining_sec = cr->spec.duration_sec;
                if (cr->primary_lbl) gtk_label_set_text(GTK_LABEL(cr->primary_lbl), format_mm_ss(cr->remaining_sec).c_str());
                if (cr->action_btn) gtk_button_set_label(GTK_BUTTON(cr->action_btn), "开始");
            }), card_rt.get());
            gtk_box_append(GTK_BOX(btns), start_btn);
            gtk_box_append(GTK_BOX(btns), rst_btn);
            gtk_box_append(GTK_BOX(card), p);
            gtk_box_append(GTK_BOX(card), btns);
            card_rt->primary_lbl = p;
            card_rt->action_btn = start_btn;
        } else if (spec.kind == "agent_radar") {
            GtkWidget *p = gtk_label_new("活跃会话 0  ·  待审批 0");
            gtk_widget_add_css_class(p, "spinel-desk-widget-mono");
            gtk_widget_set_halign(p, GTK_ALIGN_START);
            GtkWidget *s = gtk_label_new("所有 Agent 当前空闲");
            gtk_widget_add_css_class(s, "spinel-desk-widget-sub");
            gtk_widget_set_halign(s, GTK_ALIGN_START);
            gtk_label_set_ellipsize(GTK_LABEL(s), PANGO_ELLIPSIZE_END);
            gtk_box_append(GTK_BOX(card), p);
            gtk_box_append(GTK_BOX(card), s);
            card_rt->primary_lbl = p;
            card_rt->secondary_lbl = s;
        } else if (spec.kind == "command_watch") {
            GtkWidget *p = gtk_label_new(
                card_rt->last_watch_text.empty() ? "正在运行观测命令..." : card_rt->last_watch_text.c_str());
            gtk_widget_add_css_class(p, "spinel-desk-widget-mono");
            gtk_widget_set_halign(p, GTK_ALIGN_START);
            gtk_label_set_wrap(GTK_LABEL(p), TRUE);
            gtk_label_set_wrap_mode(GTK_LABEL(p), PANGO_WRAP_WORD_CHAR);
            gtk_box_append(GTK_BOX(card), p);
            card_rt->primary_lbl = p;
        } else if (spec.kind == "drop_tool") {
            const std::string mode = normalized_drop_mode(spec.content);
            GtkWidget *zone = gtk_box_new(GTK_ORIENTATION_VERTICAL, 4);
            gtk_widget_add_css_class(zone, "spinel-desk-widget-drop");
            GtkWidget *p = gtk_label_new(drop_mode_prompt(mode));
            gtk_label_set_justify(GTK_LABEL(p), GTK_JUSTIFY_CENTER);
            gtk_widget_add_css_class(p, "spinel-desk-widget-body");
            GtkWidget *s = gtk_label_new(
                card_rt->drop_status.empty() ? "等待文件拖入..." : card_rt->drop_status.c_str());
            gtk_widget_add_css_class(s, "spinel-desk-widget-sub");
            gtk_widget_set_halign(s, GTK_ALIGN_CENTER);
            gtk_box_append(GTK_BOX(zone), p);
            gtk_box_append(GTK_BOX(zone), s);
            gtk_box_append(GTK_BOX(card), zone);
            card_rt->primary_lbl = p;
            card_rt->secondary_lbl = s;

            GType drop_types[2] = {GDK_TYPE_FILE_LIST, G_TYPE_STRING};
            GtkDropTarget *dt = gtk_drop_target_new(G_TYPE_INVALID, GDK_ACTION_COPY);
            gtk_drop_target_set_gtypes(dt, drop_types, 2);
            g_signal_connect(dt, "drop", G_CALLBACK(+[](GtkDropTarget *, const GValue *val, double, double, gpointer d) -> gboolean {
                auto *cr = static_cast<WidgetCardRuntime *>(d);
                if (!cr) return FALSE;
                auto paths = parse_dropped_file_paths(val);
                if (paths.empty()) return FALSE;
                const std::string mode = normalized_drop_mode(cr->spec.content);
                if (cr->secondary_lbl) gtk_label_set_text(GTK_LABEL(cr->secondary_lbl), "正在处理拖入文件...");
                std::string wid = cr->spec.id;
                auto alive = widgets_rt().alive;
                launch_async_task("widget:drop:" + wid, [wid, mode, paths, alive]() {
                    int ok_count = 0;
                    std::string status_text;
                    std::string clip_text;

                    if (mode == "sha256") {
                        for (const auto &p : paths) {
                            std::error_code ec;
                            if (!fs::is_regular_file(p, ec)) continue;
                            std::string out;
                            int rc = 1;
                            if (run_argv_capture({"sha256sum", p}, out, rc) && rc == 0) {
                                std::istringstream iss(out);
                                std::string digest;
                                if (iss >> digest && digest.size() >= 16) {
                                    clip_text = digest;
                                    status_text = "✓ " + digest.substr(0, 12) + "…" +
                                                  digest.substr(digest.size() - 8) + " (已复制)";
                                    ok_count = 1;
                                    break;
                                }
                            }
                        }
                        if (ok_count == 0) status_text = "请拖入普通文件以计算 SHA256";
                    } else if (mode == "zip") {
                        std::error_code ec;
                        fs::path first_p(paths[0]);
                        fs::path parent = first_p.parent_path();
                        std::string stem = first_p.filename().string();
                        if (stem.empty()) stem = "archive";
                        fs::path dst = parent / (stem + ".zip");
                        for (int idx = 2; fs::exists(dst, ec) && idx < 50; ++idx) {
                            dst = parent / (stem + "-" + std::to_string(idx) + ".zip");
                        }
                        std::vector<std::string> argv;
                        if (has_executable("bsdtar")) {
                            argv = {"bsdtar", "-a", "-cf", dst.string(), "-C", parent.string()};
                            for (const auto &p : paths) {
                                fs::path pp(p);
                                if (pp.parent_path() == parent) argv.push_back(pp.filename().string());
                                else argv.push_back(p);
                            }
                        } else if (has_executable("zip")) {
                            argv = {"zip", "-rq", dst.string()};
                            for (const auto &p : paths) argv.push_back(p);
                        }
                        std::string out;
                        int rc = 1;
                        if (!argv.empty() && run_argv_capture(argv, out, rc) && rc == 0 && fs::exists(dst, ec)) {
                            ok_count = static_cast<int>(paths.size());
                            status_text = "✓ 已打包 " + dst.filename().string();
                        } else {
                            status_text = "打包失败或缺少 bsdtar/zip";
                        }
                    } else {
                        for (const auto &p : paths) {
                            std::error_code ec;
                            if (!fs::is_regular_file(p, ec)) continue;
                            fs::path src(p);
                            std::string ext = to_lower_copy(src.extension().string());
                            bool valid_src = false;
                            if (mode == "png") {
                                valid_src = (ext == ".jpg" || ext == ".jpeg" || ext == ".webp" || ext == ".bmp");
                            } else if (mode == "jpg") {
                                valid_src = (ext == ".png" || ext == ".webp" || ext == ".bmp");
                            } else {
                                valid_src = (ext == ".png" || ext == ".jpg" || ext == ".jpeg" || ext == ".bmp");
                            }
                            if (!valid_src) continue;
                            fs::path dst = src;
                            dst.replace_extension("." + mode);
                            std::string out;
                            int rc = 1;
                            if (mode == "webp" && has_executable("cwebp")) {
                                run_argv_capture({"cwebp", "-quiet", "-q", "85", src.string(), "-o", dst.string()}, out, rc);
                            } else if (has_executable("ffmpeg")) {
                                if (mode == "webp") {
                                    run_argv_capture({"ffmpeg", "-y", "-v", "error", "-i", src.string(), "-quality", "85", dst.string()}, out, rc);
                                } else {
                                    run_argv_capture({"ffmpeg", "-y", "-v", "error", "-i", src.string(), dst.string()}, out, rc);
                                }
                            }
                            if (rc == 0 && fs::exists(dst, ec)) ++ok_count;
                        }
                        std::string upper_mode = (mode == "png") ? "PNG" : (mode == "jpg" ? "JPG" : "WebP");
                        status_text = ok_count > 0
                            ? ("✓ 已转换 " + std::to_string(ok_count) + " 个 " + upper_mode + "（保存于原目录）")
                            : "未发现支持的图片或缺少 cwebp/ffmpeg";
                    }

                    struct DoneMsg {
                        std::shared_ptr<std::atomic<bool>> alive;
                        std::string wid;
                        std::string status;
                        std::string clip;
                    };
                    auto *msg = new DoneMsg{alive, wid, std::move(status_text), std::move(clip_text)};
                    g_idle_add(+[](gpointer ptr) -> gboolean {
                        std::unique_ptr<DoneMsg> dm(static_cast<DoneMsg *>(ptr));
                        if (!dm->alive || !dm->alive->load()) return G_SOURCE_REMOVE;
                        if (!dm->clip.empty()) copy_text_to_clipboard(dm->clip);
                        for (auto &c : widgets_rt().cards) {
                            if (c->spec.id == dm->wid) {
                                c->drop_status = dm->status;
                                if (c->secondary_lbl) gtk_label_set_text(GTK_LABEL(c->secondary_lbl), c->drop_status.c_str());
                                break;
                            }
                        }
                        return G_SOURCE_REMOVE;
                    }, msg);
                });
                return TRUE;
            }), card_rt.get());
            gtk_widget_add_controller(zone, GTK_EVENT_CONTROLLER(dt));
        } else {
            GtkWidget *body = gtk_label_new(spec.content.empty() ? spec.subtitle.c_str() : spec.content.c_str());
            gtk_widget_add_css_class(body, "spinel-desk-widget-body");
            gtk_widget_set_halign(body, GTK_ALIGN_START);
            gtk_label_set_wrap(GTK_LABEL(body), TRUE);
            gtk_label_set_wrap_mode(GTK_LABEL(body), PANGO_WRAP_WORD_CHAR);
            gtk_box_append(GTK_BOX(card), body);
            card_rt->primary_lbl = body;
        }

        int px = (spec.x >= 0) ? spec.x : std::max(24, area_w - std::clamp(spec.width, 220, 400) - 24);
        int py = (spec.y >= 0) ? spec.y : next_y;
        if (spec.y < 0) next_y += 148;

        // Drag anywhere on the card (except interactive buttons/checks) using stationary surface coordinates
        // to avoid local-coordinate oscillation when mutating margins during drag-update.
        GtkGesture *drag = gtk_gesture_drag_new();
        gtk_gesture_single_set_button(GTK_GESTURE_SINGLE(drag), GDK_BUTTON_PRIMARY);
        auto on_drag_begin = +[](GtkGestureDrag *g, double start_x, double start_y, gpointer d) {
            auto *cr = static_cast<WidgetCardRuntime *>(d);
            if (!cr || !cr->card) return;
            GtkWidget *hit = gtk_widget_pick(cr->card, start_x, start_y, GTK_PICK_DEFAULT);
            for (GtkWidget *w = hit; w && w != cr->card; w = gtk_widget_get_parent(w)) {
                if (GTK_IS_BUTTON(w) || GTK_IS_CHECK_BUTTON(w) || GTK_IS_EDITABLE(w)) {
                    gtk_gesture_set_state(GTK_GESTURE(g), GTK_EVENT_SEQUENCE_DENIED);
                    return;
                }
            }
            GdkEvent *ev = gtk_event_controller_get_current_event(GTK_EVENT_CONTROLLER(g));
            double sx = 0.0, sy = 0.0;
            if (!ev || !gdk_event_get_position(ev, &sx, &sy)) {
                gtk_gesture_set_state(GTK_GESTURE(g), GTK_EVENT_SEQUENCE_DENIED);
                return;
            }
            cr->drag_start_x = gtk_widget_get_margin_start(cr->card);
            cr->drag_start_y = gtk_widget_get_margin_top(cr->card);
            cr->drag_ptr_start_x = sx;
            cr->drag_ptr_start_y = sy;
            cr->dragging = true;
            cr->drag_moved = false;
            ++widgets_rt().dragging_count;
            gtk_widget_add_css_class(cr->card, "is-dragging");
            gtk_widget_set_cursor_from_name(cr->card, "grabbing");
        };
        auto on_drag_update = +[](GtkGestureDrag *g, double, double, gpointer d) {
            auto *cr = static_cast<WidgetCardRuntime *>(d);
            if (!cr || !cr->card || !cr->dragging) return;
            GdkEvent *ev = gtk_event_controller_get_current_event(GTK_EVENT_CONTROLLER(g));
            double sx = 0.0, sy = 0.0;
            if (!ev || !gdk_event_get_position(ev, &sx, &sy)) return;
            int dx = static_cast<int>(std::lround(sx - cr->drag_ptr_start_x));
            int dy = static_cast<int>(std::lround(sy - cr->drag_ptr_start_y));
            int ov_w = cr->ns && cr->ns->desktop_overlay ? gtk_widget_get_width(cr->ns->desktop_overlay) : 0;
            int ov_h = cr->ns && cr->ns->desktop_overlay ? gtk_widget_get_height(cr->ns->desktop_overlay) : 0;
            int card_w = std::max(gtk_widget_get_width(cr->card), std::clamp(cr->spec.width, 220, 400));
            int card_h = std::max(gtk_widget_get_height(cr->card), 80);
            int max_x = (ov_w > card_w + 16) ? (ov_w - card_w - 8) : 4096;
            int max_y = (ov_h > card_h + 96) ? (ov_h - card_h - 84) : 4096;
            int nx = std::clamp(cr->drag_start_x + dx, 8, std::max(8, max_x));
            int ny = std::clamp(cr->drag_start_y + dy, 40, std::max(40, max_y));
            if (nx != cr->spec.x || ny != cr->spec.y) {
                cr->drag_moved = true;
                gtk_widget_set_margin_start(cr->card, nx);
                gtk_widget_set_margin_top(cr->card, ny);
                cr->spec.x = nx;
                cr->spec.y = ny;
            }
        };
        g_signal_connect(drag, "drag-begin", G_CALLBACK(on_drag_begin), card_rt.get());
        g_signal_connect(drag, "drag-update", G_CALLBACK(on_drag_update), card_rt.get());
        g_signal_connect(drag, "drag-end", G_CALLBACK(+[](GtkGestureDrag *, double, double, gpointer d) {
            finish_card_drag(static_cast<WidgetCardRuntime *>(d));
        }), card_rt.get());
        g_signal_connect(drag, "cancel", G_CALLBACK(+[](GtkGesture *, GdkEventSequence *, gpointer d) {
            finish_card_drag(static_cast<WidgetCardRuntime *>(d));
        }), card_rt.get());
        gtk_widget_add_controller(card, GTK_EVENT_CONTROLLER(drag));

        card_rt->card = card;
        gtk_widget_set_margin_start(card, px);
        gtk_widget_set_margin_top(card, py);
        gtk_overlay_add_overlay(GTK_OVERLAY(ns->desktop_overlay), card);
        rt.cards.push_back(std::move(card_rt));
    }

    refresh_widget_cards_data(ns);
}

void init_desktop_widgets(NativeShellState *ns) {
    if (!ns || !ns->desktop_overlay) return;
    if (ns->app_state && ns->app_state->sandbox_shell_mode) return;

    auto &rt = widgets_rt();
    rt.alive = std::make_shared<std::atomic<bool>>(true);

    std::string wpath = spinel::widgets::desktop_widgets_config_path();
    std::error_code ec;
    fs::create_directories(fs::path(wpath).parent_path(), ec);
    GFile *gf = g_file_new_for_path(wpath.c_str());
    ns->widgets_file_monitor = g_file_monitor_file(gf, G_FILE_MONITOR_NONE, nullptr, nullptr);
    g_object_unref(gf);
    if (ns->widgets_file_monitor) {
        g_signal_connect(ns->widgets_file_monitor, "changed",
                         G_CALLBACK(+[](GFileMonitor *, GFile *, GFile *, GFileMonitorEvent ev, gpointer d) {
                             auto *n = static_cast<NativeShellState *>(d);
                             if (!n) return;
                             if (now_mono_ms() < widgets_rt().ignore_monitor_until_ms) return;
                             if (widgets_rt().dragging_count > 0) {
                                 widgets_rt().reload_deferred = true;
                                 return;
                             }
                             if (ev != G_FILE_MONITOR_EVENT_CHANGES_DONE_HINT &&
                                 ev != G_FILE_MONITOR_EVENT_CREATED &&
                                 ev != G_FILE_MONITOR_EVENT_DELETED) {
                                 return;
                             }
                             if (n->widgets_reload_timer) g_source_remove(n->widgets_reload_timer);
                             n->widgets_reload_timer = g_timeout_add(140, +[](gpointer ptr) -> gboolean {
                                 auto *st = static_cast<NativeShellState *>(ptr);
                                 if (!st) return G_SOURCE_REMOVE;
                                 st->widgets_reload_timer = 0;
                                 reload_desktop_widgets(st);
                                 return G_SOURCE_REMOVE;
                             }, n);
                         }), ns);
    }

    reload_desktop_widgets(ns);
    if (ns->widgets_refresh_timer == 0) {
        ns->widgets_refresh_timer = g_timeout_add(1000, +[](gpointer d) -> gboolean {
            auto *n = static_cast<NativeShellState *>(d);
            if (!n || !n->desktop_overlay) return G_SOURCE_REMOVE;
            refresh_widget_cards_data(n);
            return G_SOURCE_CONTINUE;
        }, ns);
    }
}

void shutdown_desktop_widgets(NativeShellState *ns) {
    auto &rt = widgets_rt();
    if (rt.alive) rt.alive->store(false);
    if (ns && ns->desktop_overlay) {
        for (auto &c : rt.cards) {
            if (c->card) {
                gtk_overlay_remove_overlay(GTK_OVERLAY(ns->desktop_overlay), c->card);
            }
        }
    }
    rt.cards.clear();
    if (!ns) return;
    if (ns->widgets_refresh_timer) {
        g_source_remove(ns->widgets_refresh_timer);
        ns->widgets_refresh_timer = 0;
    }
    if (ns->widgets_reload_timer) {
        g_source_remove(ns->widgets_reload_timer);
        ns->widgets_reload_timer = 0;
    }
    if (ns->widgets_file_monitor) {
        g_file_monitor_cancel(ns->widgets_file_monitor);
        g_object_unref(ns->widgets_file_monitor);
        ns->widgets_file_monitor = nullptr;
    }
}

std::string desktop_widgets_css(const NativeShellState *ns) {
    ThemeSpec t = ns ? ns->theme : get_active_theme();
    bool is_light = t.is_light;
    const char *bg = is_light ? "rgba(255, 255, 255, 0.80)" : "rgba(18, 22, 34, 0.78)";
    const char *bd = is_light ? "rgba(15, 23, 42, 0.12)" : "rgba(255, 255, 255, 0.14)";
    const char *sub = is_light ? "rgba(15, 23, 42, 0.62)" : "rgba(255, 255, 255, 0.66)";
    const char *drop_bg = is_light ? "rgba(15, 23, 42, 0.04)" : "rgba(255, 255, 255, 0.06)";
    return
        ".spinel-desk-widget {\n"
        "  background-color: " + std::string(bg) + ";\n"
        "  border: 1px solid " + std::string(bd) + ";\n"
        "  border-radius: 16px;\n"
        "  padding: 11px 13px;\n"
        "  box-shadow: 0 10px 28px rgba(0, 0, 0, 0.24);\n"
        "  transition: opacity 180ms ease, transform 180ms ease;\n"
        "}\n"
        ".spinel-desk-widget.is-dragging {\n"
        "  border-color: " + t.cc_accent + ";\n"
        "  box-shadow: 0 16px 38px rgba(0, 0, 0, 0.36);\n"
        "  transition: none;\n"
        "}\n"
        ".spinel-desk-widget-check { font-size: 12px; color: " + t.bar_fg + "; }\n"
        ".spinel-desk-widget.is-melting {\n"
        "  opacity: 0;\n"
        "  transform: scale(0.92);\n"
        "}\n"
        ".spinel-desk-widget-hdr { margin-bottom: 1px; }\n"
        ".spinel-desk-widget-dot { background-color: " + t.cc_accent + "; border-radius: 999px; }\n"
        ".spinel-desk-widget-title { font-size: 12.5px; font-weight: 700; color: " + t.bar_fg + "; }\n"
        ".spinel-desk-widget-sub { font-size: 11px; color: " + std::string(sub) + "; }\n"
        ".spinel-desk-widget-body { font-size: 12px; color: " + t.bar_fg + "; }\n"
        ".spinel-desk-widget-mono { font-family: monospace; font-size: 11.5px; color: " + t.bar_fg + "; }\n"
        ".spinel-desk-widget-big { font-size: 20px; font-weight: 700; font-variant-numeric: tabular-nums; color: " + t.bar_fg + "; }\n"
        ".spinel-desk-widget-close {\n"
        "  background: transparent; border: none; box-shadow: none;\n"
        "  font-size: 15px; padding: 0 5px; min-height: 20px; min-width: 20px;\n"
        "  border-radius: 6px; color: " + std::string(sub) + ";\n"
        "}\n"
        ".spinel-desk-widget-close:hover { background-color: rgba(239, 68, 68, 0.18); color: #ef4444; }\n"
        ".spinel-desk-widget-drop {\n"
        "  background-color: " + std::string(drop_bg) + ";\n"
        "  border: 1px dashed " + std::string(bd) + ";\n"
        "  border-radius: 10px; padding: 10px 8px;\n"
        "}\n";
}

}  // namespace shell_internal
