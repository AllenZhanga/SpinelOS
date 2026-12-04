#include "shell/desktop_widgets.hpp"
#include "shell_internal.hpp"

#include "ai/agent_tracker.hpp"
#include "ai/os_atomics.hpp"
#include "ai/task_inbox.hpp"
#include "common.hpp"
#include "desktop_widgets_model.hpp"
#include "process_task.hpp"

#include <unistd.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <memory>
#include <sstream>
#include <string>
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

struct WidgetCardRuntime {
    spinel::widgets::DesktopWidgetSpec spec;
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
    int drag_start_x = 0;
    int drag_start_y = 0;
};

struct WidgetsRuntime {
    std::vector<std::unique_ptr<WidgetCardRuntime>> cards;
    unsigned long long prev_cpu_total = 0;
    unsigned long long prev_cpu_idle = 0;
};

WidgetsRuntime &widgets_rt() {
    static WidgetsRuntime rt;
    return rt;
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
    TelemetrySample hud = sample_host_hud();

    std::vector<spinel::ai::WindowBindingRef> wins;
    for (const auto &w : list_tracked_windows()) {
        wins.push_back({w.id, w.app_id, w.title, w.activated});
    }
    std::vector<spinel::ai::AgentSessionInfo> sessions;
    std::vector<spinel::ai::ApprovalRequestInfo> approvals;
    bool queried_ai = false;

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
            if (!queried_ai) {
                sessions = spinel::ai::reconcile_agent_sessions(0, 300, true, wins);
                approvals = spinel::ai::list_pending_approvals();
                queried_ai = true;
            }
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
            if (spinel::widgets::is_safe_widget_watch_command(c->spec.command, argv)) {
                std::string wid = c->spec.id;
                launch_async_task("widget:watch:" + wid, [ns, wid, argv]() {
                    std::string out;
                    int rc = 1;
                    run_argv_capture(argv, out, rc);
                    std::string cleaned;
                    int line_cnt = 0;
                    for (const auto &ln : split_lines(out)) {
                        if (trim_copy(ln).empty()) continue;
                        if (!cleaned.empty()) cleaned.push_back('\n');
                        cleaned += ln;
                        if (++line_cnt >= 6) break;
                    }
                    if (cleaned.empty()) cleaned = "(无输出)";
                    struct Update { NativeShellState *ns; std::string wid; std::string text; };
                    auto *u = new Update{ns, wid, cleaned};
                    g_idle_add(+[](gpointer ptr) -> gboolean {
                        std::unique_ptr<Update> up(static_cast<Update *>(ptr));
                        if (!up->ns) return G_SOURCE_REMOVE;
                        for (auto &card : widgets_rt().cards) {
                            if (card->spec.id == up->wid && card->primary_lbl) {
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
    struct MeltCtx { NativeShellState *ns; std::string id; };
    g_timeout_add(180, +[](gpointer ptr) -> gboolean {
        std::unique_ptr<MeltCtx> mc(static_cast<MeltCtx *>(ptr));
        spinel::widgets::remove_desktop_widget(mc->id);
        reload_desktop_widgets(mc->ns);
        return G_SOURCE_REMOVE;
    }, new MeltCtx{ns, wid});
}

}  // namespace

void reload_desktop_widgets(NativeShellState *ns) {
    if (!ns || !ns->desktop_widgets_fixed) return;
    auto &rt = widgets_rt();

    while (GtkWidget *child = gtk_widget_get_first_child(ns->desktop_widgets_fixed)) {
        gtk_fixed_remove(GTK_FIXED(ns->desktop_widgets_fixed), child);
    }
    rt.cards.clear();

    auto specs = spinel::widgets::load_desktop_widgets();
    int area_w = std::max(800, ns->desktop_grid_width + 32);
    int next_y = 54;

    for (const auto &spec : specs) {
        auto card_rt = std::make_unique<WidgetCardRuntime>();
        card_rt->spec = spec;
        card_rt->remaining_sec = spec.duration_sec;

        GtkWidget *card = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
        gtk_widget_add_css_class(card, "spinel-desk-widget");
        gtk_widget_set_size_request(card, std::clamp(spec.width, 220, 400), -1);

        // Header bar (drag handle + title + melt close button)
        GtkWidget *hdr = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
        gtk_widget_add_css_class(hdr, "spinel-desk-widget-hdr");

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
        } else if (spec.kind == "clock_countdown") {
            GtkWidget *p = gtk_label_new(format_mm_ss(spec.duration_sec).c_str());
            gtk_widget_add_css_class(p, "spinel-desk-widget-big");
            gtk_widget_set_halign(p, GTK_ALIGN_START);
            GtkWidget *btns = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
            GtkWidget *start_btn = gtk_button_new_with_label("开始");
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
            GtkWidget *p = gtk_label_new("正在运行观测命令...");
            gtk_widget_add_css_class(p, "spinel-desk-widget-mono");
            gtk_widget_set_halign(p, GTK_ALIGN_START);
            gtk_label_set_wrap(GTK_LABEL(p), TRUE);
            gtk_label_set_wrap_mode(GTK_LABEL(p), PANGO_WRAP_WORD_CHAR);
            gtk_box_append(GTK_BOX(card), p);
            card_rt->primary_lbl = p;
        } else if (spec.kind == "drop_tool") {
            GtkWidget *zone = gtk_box_new(GTK_ORIENTATION_VERTICAL, 4);
            gtk_widget_add_css_class(zone, "spinel-desk-widget-drop");
            GtkWidget *p = gtk_label_new("⬇ 拖入 PNG / JPG / BMP\n自动就地转存为高质量 .webp");
            gtk_label_set_justify(GTK_LABEL(p), GTK_JUSTIFY_CENTER);
            gtk_widget_add_css_class(p, "spinel-desk-widget-body");
            GtkWidget *s = gtk_label_new("等待文件拖入...");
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
                if (cr->secondary_lbl) gtk_label_set_text(GTK_LABEL(cr->secondary_lbl), "正在批处理转换...");
                std::string wid = cr->spec.id;
                launch_async_task("widget:drop:" + wid, [wid, paths]() {
                    int converted = 0;
                    for (const auto &p : paths) {
                        std::error_code ec;
                        if (!fs::is_regular_file(p, ec)) continue;
                        fs::path src(p);
                        std::string ext = to_lower_copy(src.extension().string());
                        if (ext != ".png" && ext != ".jpg" && ext != ".jpeg" && ext != ".bmp") continue;
                        fs::path dst = src;
                        dst.replace_extension(".webp");
                        std::string out;
                        int rc = 1;
                        if (has_executable("cwebp")) {
                            run_argv_capture({"cwebp", "-quiet", "-q", "85", src.string(), "-o", dst.string()}, out, rc);
                        } else if (has_executable("ffmpeg")) {
                            run_argv_capture({"ffmpeg", "-y", "-v", "error", "-i", src.string(), "-quality", "85", dst.string()}, out, rc);
                        }
                        if (rc == 0 && fs::exists(dst, ec)) ++converted;
                    }
                    struct DoneMsg { std::string wid; int count; size_t total; };
                    auto *msg = new DoneMsg{wid, converted, paths.size()};
                    g_idle_add(+[](gpointer ptr) -> gboolean {
                        std::unique_ptr<DoneMsg> dm(static_cast<DoneMsg *>(ptr));
                        for (auto &c : widgets_rt().cards) {
                            if (c->spec.id == dm->wid) {
                                c->drop_status = dm->count > 0
                                    ? ("✓ 已转换 " + std::to_string(dm->count) + " 个 WebP（保存于原目录）")
                                    : "未发现支持的图片或缺少 cwebp/ffmpeg";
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

        // Drag widget header to reposition freely across the desktop layer
        GtkGesture *drag = gtk_gesture_drag_new();
        g_object_set_data(G_OBJECT(drag), "shell-ns", ns);
        g_signal_connect(drag, "drag-begin", G_CALLBACK(+[](GtkGestureDrag *, double, double, gpointer d) {
            auto *cr = static_cast<WidgetCardRuntime *>(d);
            if (!cr || !cr->card) return;
            GtkWidget *parent = gtk_widget_get_parent(cr->card);
            if (GTK_IS_FIXED(parent)) {
                double cx = 0.0;
                double cy = 0.0;
                gtk_fixed_get_child_position(GTK_FIXED(parent), cr->card, &cx, &cy);
                cr->drag_start_x = static_cast<int>(cx);
                cr->drag_start_y = static_cast<int>(cy);
            }
        }), card_rt.get());
        g_signal_connect(drag, "drag-update", G_CALLBACK(+[](GtkGestureDrag *, double ox, double oy, gpointer d) {
            auto *cr = static_cast<WidgetCardRuntime *>(d);
            if (!cr || !cr->card) return;
            GtkWidget *parent = gtk_widget_get_parent(cr->card);
            if (GTK_IS_FIXED(parent)) {
                int nx = std::max(8, cr->drag_start_x + static_cast<int>(ox));
                int ny = std::max(40, cr->drag_start_y + static_cast<int>(oy));
                gtk_fixed_move(GTK_FIXED(parent), cr->card, nx, ny);
                cr->spec.x = nx;
                cr->spec.y = ny;
            }
        }), card_rt.get());
        g_signal_connect(drag, "drag-end", G_CALLBACK(+[](GtkGestureDrag *, double, double, gpointer d) {
            auto *cr = static_cast<WidgetCardRuntime *>(d);
            if (!cr) return;
            spinel::widgets::upsert_desktop_widget(cr->spec);
        }), card_rt.get());
        gtk_widget_add_controller(hdr, GTK_EVENT_CONTROLLER(drag));

        card_rt->card = card;
        gtk_fixed_put(GTK_FIXED(ns->desktop_widgets_fixed), card, px, py);
        rt.cards.push_back(std::move(card_rt));
    }

    refresh_widget_cards_data(ns);
}

void init_desktop_widgets(NativeShellState *ns) {
    if (!ns || !ns->desktop_overlay) return;
    if (ns->app_state && ns->app_state->sandbox_shell_mode) return;

    if (!ns->desktop_widgets_fixed) {
        ns->desktop_widgets_fixed = gtk_fixed_new();
        gtk_widget_set_hexpand(ns->desktop_widgets_fixed, TRUE);
        gtk_widget_set_vexpand(ns->desktop_widgets_fixed, TRUE);
        // Empty widget layer passes pointer events down to desktop icons & wallpaper!
        gtk_widget_set_can_target(ns->desktop_widgets_fixed, FALSE);
        gtk_overlay_add_overlay(GTK_OVERLAY(ns->desktop_overlay), ns->desktop_widgets_fixed);
    }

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
            if (!n || !n->desktop_widgets_fixed) return G_SOURCE_REMOVE;
            refresh_widget_cards_data(n);
            return G_SOURCE_CONTINUE;
        }, ns);
    }
}

void shutdown_desktop_widgets(NativeShellState *ns) {
    widgets_rt().cards.clear();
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
