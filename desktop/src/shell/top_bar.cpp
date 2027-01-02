#include "shell_internal.hpp"
#include "shell/agent_island.hpp"
#include "shell/dual_boot.hpp"
#include "shell/sni_tray.hpp"
#include "shell/xembed_tray.hpp"
#include "common.hpp"
#include "system_control.hpp"

#include <gtk4-layer-shell.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <ctime>
#include <string>
#include <vector>

namespace shell_internal {

namespace {

ClockFormatConfig &cached_clock_cfg(bool reload = false) {
    static ClockFormatConfig cfg = load_clock_format_config();
    static bool initialized = false;
    if (!initialized || reload) {
        cfg = load_clock_format_config();
        initialized = true;
    }
    return cfg;
}

gboolean on_clock_tick(gpointer user_data) {
    auto *ns = static_cast<NativeShellState *>(user_data);
    if (!ns || !ns->bar_clock_lbl) return G_SOURCE_REMOVE;
    tzset();
    const ClockFormatConfig &cfg = cached_clock_cfg(false);
    std::time_t now = std::time(nullptr);
    std::tm tm_now{};
    localtime_r(&now, &tm_now);
    static const char *kDays[] = {"周日", "周一", "周二", "周三", "周四", "周五", "周六"};
    char buf[80];
    if (cfg.use_24h) {
        if (cfg.show_seconds) {
            std::snprintf(buf, sizeof(buf), "%d月%d日 %s %02d:%02d:%02d",
                          tm_now.tm_mon + 1, tm_now.tm_mday,
                          kDays[tm_now.tm_wday % 7], tm_now.tm_hour, tm_now.tm_min, tm_now.tm_sec);
        } else {
            std::snprintf(buf, sizeof(buf), "%d月%d日 %s %02d:%02d",
                          tm_now.tm_mon + 1, tm_now.tm_mday,
                          kDays[tm_now.tm_wday % 7], tm_now.tm_hour, tm_now.tm_min);
        }
    } else {
        const char *mer = tm_now.tm_hour < 12 ? "上午" : "下午";
        int h12 = tm_now.tm_hour % 12;
        if (h12 == 0) h12 = 12;
        if (cfg.show_seconds) {
            std::snprintf(buf, sizeof(buf), "%d月%d日 %s %s%d:%02d:%02d",
                          tm_now.tm_mon + 1, tm_now.tm_mday,
                          kDays[tm_now.tm_wday % 7], mer, h12, tm_now.tm_min, tm_now.tm_sec);
        } else {
            std::snprintf(buf, sizeof(buf), "%d月%d日 %s %s%d:%02d",
                          tm_now.tm_mon + 1, tm_now.tm_mday,
                          kDays[tm_now.tm_wday % 7], mer, h12, tm_now.tm_min);
        }
    }
    gtk_label_set_text(GTK_LABEL(ns->bar_clock_lbl), buf);
    return G_SOURCE_CONTINUE;
}

std::string net_iface_kind_label(const spinel::net_traffic::NetInterfaceSnapshot &it) {
    if (it.is_tunnel) return it.counted_in_total ? "隧道" : "隧道 · 不重复计入";
    if (it.kind == "wifi") return "物理 Wi-Fi";
    if (it.kind == "ethernet") return "物理有线";
    return it.counted_in_total ? "虚拟接口" : "虚拟 · 未计入";
}

void draw_net_sparkline(GtkDrawingArea *, cairo_t *cr, int w, int h, gpointer d) {
    auto *ns = static_cast<NativeShellState *>(d);
    if (!ns || w <= 4 || h <= 4) return;
    const ThemeSpec &t = ns->theme;

    cairo_set_source_rgba(cr, t.is_light ? 0.06 : 1.0, t.is_light ? 0.09 : 1.0, t.is_light ? 0.16 : 1.0, 0.06);
    cairo_rectangle(cr, 0, 0, w, h);
    cairo_fill(cr);

    cairo_set_line_width(cr, 1.0);
    cairo_set_source_rgba(cr, t.is_light ? 0.06 : 1.0, t.is_light ? 0.09 : 1.0, t.is_light ? 0.16 : 1.0, 0.10);
    for (int i = 1; i <= 2; ++i) {
        double y = (static_cast<double>(h) * i) / 3.0;
        cairo_move_to(cr, 0, y);
        cairo_line_to(cr, w, y);
    }
    cairo_stroke(cr);

    const auto &rx_hist = ns->last_net_snap.rx_history;
    const auto &tx_hist = ns->last_net_snap.tx_history;
    if (rx_hist.empty() && tx_hist.empty()) return;

    double peak = 10240.0;
    for (double v : rx_hist) peak = std::max(peak, v);
    for (double v : tx_hist) peak = std::max(peak, v);

    auto draw_series = [&](const std::vector<double> &vals, double r, double g, double b, bool fill_area) {
        if (vals.empty()) return;
        const size_t cap = spinel::net_traffic::NetTrafficSampler::kHistoryCapacity;
        const size_t n = vals.size();
        const double pad_top = 5.0;
        const double pad_bot = 4.0;
        const double plot_h = std::max(4.0, static_cast<double>(h) - pad_top - pad_bot);
        auto x_at = [&](size_t idx) -> double {
            size_t slot = (cap > n) ? (cap - n + idx) : idx;
            return (cap > 1) ? (static_cast<double>(slot) / static_cast<double>(cap - 1)) * (w - 2.0) + 1.0 : w - 1.0;
        };
        auto y_at = [&](double val) -> double {
            double norm = std::clamp(val / peak, 0.0, 1.0);
            return pad_top + plot_h * (1.0 - norm);
        };

        if (n == 1) {
            double x0 = x_at(0);
            double y0 = y_at(vals[0]);
            cairo_set_source_rgba(cr, r, g, b, 0.85);
            cairo_arc(cr, x0, y0, 2.2, 0.0, 2.0 * M_PI);
            cairo_fill(cr);
            return;
        }

        if (fill_area) {
            cairo_move_to(cr, x_at(0), h - 1.0);
            for (size_t i = 0; i < n; ++i) cairo_line_to(cr, x_at(i), y_at(vals[i]));
            cairo_line_to(cr, x_at(n - 1), h - 1.0);
            cairo_close_path(cr);
            cairo_set_source_rgba(cr, r, g, b, 0.16);
            cairo_fill(cr);
        }

        cairo_move_to(cr, x_at(0), y_at(vals[0]));
        for (size_t i = 1; i < n; ++i) cairo_line_to(cr, x_at(i), y_at(vals[i]));
        cairo_set_source_rgba(cr, r, g, b, 0.92);
        cairo_set_line_width(cr, 1.6);
        cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
        cairo_stroke(cr);
    };

    if (t.is_light) {
        draw_series(rx_hist, 0.05, 0.45, 0.92, true);
        draw_series(tx_hist, 0.02, 0.59, 0.41, false);
    } else {
        draw_series(rx_hist, 0.22, 0.74, 0.97, true);
        draw_series(tx_hist, 0.20, 0.83, 0.60, false);
    }
}

void refresh_net_popover(NativeShellState *ns) {
    if (!ns) return;
    const auto &snap = ns->last_net_snap;
    if (ns->net_pop_iface_lbl) {
        std::string txt = snap.primary_iface.empty() ? "未连接" : snap.primary_iface;
        if (snap.has_tunnel_active) txt += " · 隧道分流";
        gtk_label_set_text(GTK_LABEL(ns->net_pop_iface_lbl), txt.c_str());
    }
    if (ns->net_pop_rx_rate_lbl) {
        gtk_label_set_text(GTK_LABEL(ns->net_pop_rx_rate_lbl),
                           spinel::net_traffic::format_full_rate(snap.rx_bps).c_str());
    }
    if (ns->net_pop_tx_rate_lbl) {
        gtk_label_set_text(GTK_LABEL(ns->net_pop_tx_rate_lbl),
                           spinel::net_traffic::format_full_rate(snap.tx_bps).c_str());
    }
    if (ns->net_pop_rx_sess_lbl) {
        std::string s = "本次 " + spinel::net_traffic::format_byte_volume(snap.session_rx_bytes);
        gtk_label_set_text(GTK_LABEL(ns->net_pop_rx_sess_lbl), s.c_str());
    }
    if (ns->net_pop_tx_sess_lbl) {
        std::string s = "本次 " + spinel::net_traffic::format_byte_volume(snap.session_tx_bytes);
        gtk_label_set_text(GTK_LABEL(ns->net_pop_tx_sess_lbl), s.c_str());
    }
    if (ns->net_pop_peak_lbl) {
        std::string p = "峰值 ↓ " + spinel::net_traffic::format_compact_rate(snap.peak_rx_bps) +
                        "  ↑ " + spinel::net_traffic::format_compact_rate(snap.peak_tx_bps);
        gtk_label_set_text(GTK_LABEL(ns->net_pop_peak_lbl), p.c_str());
    }
    if (ns->net_pop_chart_da) {
        gtk_widget_queue_draw(ns->net_pop_chart_da);
    }
    if (ns->net_pop_ifaces_box) {
        while (GtkWidget *c = gtk_widget_get_first_child(ns->net_pop_ifaces_box)) {
            gtk_box_remove(GTK_BOX(ns->net_pop_ifaces_box), c);
        }
        if (snap.interfaces.empty()) {
            GtkWidget *empty = gtk_label_new("未检测到活跃网络接口");
            gtk_widget_add_css_class(empty, "spinel-clip-empty");
            gtk_box_append(GTK_BOX(ns->net_pop_ifaces_box), empty);
        } else {
            size_t shown = 0;
            for (const auto &it : snap.interfaces) {
                if (++shown > 5) break;
                GtkWidget *row = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
                gtk_widget_add_css_class(row, "spinel-net-iface-row");

                GtkWidget *top = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
                GtkWidget *name_lbl = gtk_label_new(it.name.c_str());
                gtk_widget_add_css_class(name_lbl, "spinel-clip-txt");
                gtk_widget_set_halign(name_lbl, GTK_ALIGN_START);
                GtkWidget *tag_lbl = gtk_label_new(net_iface_kind_label(it).c_str());
                gtk_widget_add_css_class(tag_lbl, "spinel-net-iface-tag");
                GtkWidget *rate_lbl = gtk_label_new(
                    ("↓" + spinel::net_traffic::format_compact_rate(it.rx_bps) +
                     " ↑" + spinel::net_traffic::format_compact_rate(it.tx_bps)).c_str());
                gtk_widget_add_css_class(rate_lbl, "spinel-net-stat-sub");
                gtk_widget_set_hexpand(rate_lbl, TRUE);
                gtk_widget_set_halign(rate_lbl, GTK_ALIGN_END);
                gtk_box_append(GTK_BOX(top), name_lbl);
                gtk_box_append(GTK_BOX(top), tag_lbl);
                gtk_box_append(GTK_BOX(top), rate_lbl);

                std::string vol = "开机累计 下行 " + spinel::net_traffic::format_byte_volume(it.total_rx_bytes) +
                                  " · 上行 " + spinel::net_traffic::format_byte_volume(it.total_tx_bytes);
                GtkWidget *bot = gtk_label_new(vol.c_str());
                gtk_widget_add_css_class(bot, "spinel-net-stat-sub");
                gtk_widget_set_halign(bot, GTK_ALIGN_START);
                gtk_box_append(GTK_BOX(row), top);
                gtk_box_append(GTK_BOX(row), bot);
                gtk_box_append(GTK_BOX(ns->net_pop_ifaces_box), row);
            }
        }
    }
}

void sync_recording_pill(NativeShellState *ns) {
    if (!ns || !ns->bar_rec_btn || !ns->bar_rec_lbl) return;
    const char *rt = std::getenv("XDG_RUNTIME_DIR");
    std::string state_path = (rt && *rt) ? (std::string(rt) + "/spinel-record.state") : "/tmp/spinel-record.state";
    std::string content;
    if (!read_file_noexcept(state_path, content, 2048) || content.empty()) {
        gtk_widget_set_visible(ns->bar_rec_btn, FALSE);
        return;
    }
    pid_t pid = 0;
    long long started = 0;
    std::string fmt = "mp4";
    for (const auto &line : split_lines(content)) {
        auto eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string k = trim_copy(line.substr(0, eq));
        std::string v = trim_copy(line.substr(eq + 1));
        if (k == "pid") pid = static_cast<pid_t>(std::strtol(v.c_str(), nullptr, 10));
        else if (k == "started") started = std::strtoll(v.c_str(), nullptr, 10);
        else if (k == "format") fmt = v;
    }
    if (pid <= 1 || ::kill(pid, 0) != 0) {
        gtk_widget_set_visible(ns->bar_rec_btn, FALSE);
        return;
    }
    long long now_s = static_cast<long long>(std::time(nullptr));
    long long elapsed = std::max<long long>(0, now_s - started);
    char buf[32]{};
    std::snprintf(buf, sizeof(buf), "%s%02lld:%02lld",
                  fmt == "gif" ? "GIF " : "", elapsed / 60, elapsed % 60);
    gtk_label_set_text(GTK_LABEL(ns->bar_rec_lbl), buf);
    gtk_widget_set_visible(ns->bar_rec_btn, TRUE);
}

gboolean on_net_speed_tick(gpointer user_data) {
    auto *ns = static_cast<NativeShellState *>(user_data);
    if (!ns || !ns->bar_net_rx_lbl || !ns->bar_net_tx_lbl) return G_SOURCE_REMOVE;
    sync_recording_pill(ns);

    const int64_t now_ms = g_get_monotonic_time() / 1000;
    ns->last_net_snap = ns->net_sampler.sample_host(now_ms);
    const auto &snap = ns->last_net_snap;

    std::string rx_txt = "↓" + spinel::net_traffic::format_compact_rate(snap.rx_bps);
    std::string tx_txt = "↑" + spinel::net_traffic::format_compact_rate(snap.tx_bps);
    gtk_label_set_text(GTK_LABEL(ns->bar_net_rx_lbl), rx_txt.c_str());
    gtk_label_set_text(GTK_LABEL(ns->bar_net_tx_lbl), tx_txt.c_str());

    if (snap.rx_bps >= 10240.0) gtk_widget_add_css_class(ns->bar_net_rx_lbl, "active-rx");
    else gtk_widget_remove_css_class(ns->bar_net_rx_lbl, "active-rx");
    if (snap.tx_bps >= 10240.0) gtk_widget_add_css_class(ns->bar_net_tx_lbl, "active-tx");
    else gtk_widget_remove_css_class(ns->bar_net_tx_lbl, "active-tx");

    if (ns->bar_net_speed_btn) {
        std::string tip = "实时网速  下载 " + spinel::net_traffic::format_full_rate(snap.rx_bps) +
                          " · 上传 " + spinel::net_traffic::format_full_rate(snap.tx_bps);
        if (!snap.primary_iface.empty()) {
            tip += "\n活跃网卡: " + snap.primary_iface;
            if (snap.has_tunnel_active) tip += "（已自动过滤隧道重复流量）";
        }
        tip += "\n点击查看 60 秒吞吐趋势与分接口流量";
        gtk_widget_set_tooltip_text(ns->bar_net_speed_btn, tip.c_str());
    }

    if (ns->net_speed_popover && gtk_widget_get_visible(ns->net_speed_popover)) {
        refresh_net_popover(ns);
    }
    return G_SOURCE_CONTINUE;
}

struct TopBarMenuEntry {
    const char *label;
    std::string cmd;
};

GtkWidget *make_topbar_popover_menu(AppState *state,
                                    const std::vector<TopBarMenuEntry> &entries) {
    GtkWidget *pop = gtk_popover_new();
    gtk_widget_add_css_class(pop, "spinel-ctx-popover");
    gtk_popover_set_has_arrow(GTK_POPOVER(pop), FALSE);
    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);

    for (const auto &e : entries) {
        if (!e.label) {
            gtk_box_append(GTK_BOX(box), gtk_separator_new(GTK_ORIENTATION_HORIZONTAL));
            continue;
        }
        GtkWidget *b = gtk_button_new_with_label(e.label);
        if (e.cmd == "power:windows") dual_boot::probe_windows(b);
        gtk_widget_add_css_class(b, "spinel-ctx-item");
        GtkWidget *c = gtk_button_get_child(GTK_BUTTON(b));
        if (GTK_IS_LABEL(c)) gtk_widget_set_halign(c, GTK_ALIGN_START);
        g_object_set_data_full(G_OBJECT(b), "spinel-cmd", g_strdup(e.cmd.c_str()), g_free);
        g_object_set_data(G_OBJECT(b), "spinel-pop", pop);
        g_signal_connect(b, "clicked", G_CALLBACK(+[](GtkButton *btn, gpointer u) {
            GtkWidget *p = static_cast<GtkWidget *>(g_object_get_data(G_OBJECT(btn), "spinel-pop"));
            if (p) gtk_popover_popdown(GTK_POPOVER(p));
            on_cmd_button_clicked(btn, u);
        }), state);
        gtk_box_append(GTK_BOX(box), b);
    }

    g_signal_connect(pop, "show", G_CALLBACK(+[](GtkWidget *, gpointer u) {
        native_shell_set_cc_visible(static_cast<AppState *>(u), false);
    }), state);

    gtk_popover_set_child(GTK_POPOVER(pop), box);
    return pop;
}

void add_topbar_menu(NativeShellState *ns,
                     const char *title,
                     const std::vector<TopBarMenuEntry> &entries) {
    if (!ns || !ns->bar_app_menus) return;
    GtkWidget *mb = gtk_menu_button_new();
    gtk_menu_button_set_has_frame(GTK_MENU_BUTTON(mb), FALSE);
    gtk_menu_button_set_child(GTK_MENU_BUTTON(mb), gtk_label_new(title));
    gtk_widget_add_css_class(mb, "spinel-bar-menubtn");
    gtk_menu_button_set_popover(GTK_MENU_BUTTON(mb), make_topbar_popover_menu(ns->app_state, entries));
    gtk_box_append(GTK_BOX(ns->bar_app_menus), mb);
}

}  // namespace

void sync_top_bar_app_menus(NativeShellState *ns,
                            const TrackedWindowInfo *active_win,
                            std::string &out_display_name) {
    if (!ns || !ns->bar_app_menus) return;

    std::string profile = "finder";
    uint64_t wid = 0;
    out_display_name = "桌面";

    if (active_win) {
        wid = active_win->id;
        std::string hay = to_lower_copy(active_win->app_id + " " + active_win->title);
        if (hay.find("系统设置") != std::string::npos || hay.find("settings") != std::string::npos) {
            profile = "settings";
            out_display_name = "系统设置";
        } else if (hay.find("系统监视器") != std::string::npos || hay.find("spinel monitor") != std::string::npos) {
            profile = "monitor";
            out_display_name = "系统监视器";
        } else if (hay.find("手机快传") != std::string::npos || hay.find("spinel drop") != std::string::npos) {
            profile = "drop";
            out_display_name = "手机快传";
        } else if (hay.find("spinel doctor") != std::string::npos) {
            profile = "doctor";
            out_display_name = "Spinel Doctor";
        } else if (hay.find("游戏中心") != std::string::npos || hay.find("游戏与启动中心") != std::string::npos ||
                   hay.find("游戏与应用中心") != std::string::npos || hay.find("app-games") != std::string::npos) {
            profile = "games";
            out_display_name = "游戏中心";
        } else if (hay.find("应用中心") != std::string::npos || hay.find("应用商店") != std::string::npos ||
                   hay.find("app-store") != std::string::npos) {
            profile = "store";
            out_display_name = "应用中心";
        } else if (hay.find("安装") != std::string::npos || hay.find("installer") != std::string::npos) {
            profile = "installer";
            out_display_name = "系统安装";
        } else if (hay.find("chromium") != std::string::npos || hay.find("chrome") != std::string::npos ||
                   hay.find("firefox") != std::string::npos) {
            profile = "browser";
            out_display_name = hay.find("firefox") != std::string::npos ? "Firefox" :
                               (hay.find("chrome") != std::string::npos ? "Chrome" : "Chromium");
        } else if (hay.find("spinel-terminal") != std::string::npos || hay.find("org.spinelos.terminal") != std::string::npos ||
                   hay.find("ptyxis") != std::string::npos || hay.find("foot") != std::string::npos ||
                   hay.find("terminal") != std::string::npos || hay.find("终端") != std::string::npos) {
            profile = "terminal";
            out_display_name = "终端";
        } else if (hay.find("spinel-files") != std::string::npos || hay.find("org.spinelos.files") != std::string::npos ||
                   hay.find("thunar") != std::string::npos || hay.find("文件管理") != std::string::npos) {
            profile = "files";
            out_display_name = "Spinel Files";
        } else if (hay.find("steam") != std::string::npos || hay.find("gamescope") != std::string::npos) {
            profile = "steam";
            out_display_name = hay.find("gamescope") != std::string::npos ? "主机大屏" : "Steam";
        } else {
            profile = "generic";
            std::string short_name;
            std::string laid = to_lower_copy(trim_copy(active_win->app_id));
            if (!laid.empty()) {
                for (const auto &a : ns->desktop_apps) {
                    if (to_lower_copy(a.id) == laid && !a.name.empty()) {
                        short_name = a.name;
                        break;
                    }
                }
                if (short_name.empty()) {
                    std::string s = trim_copy(active_win->app_id);
                    if (s.size() > 8 && to_lower_copy(s.substr(s.size() - 8)) == ".desktop") {
                        s = s.substr(0, s.size() - 8);
                    }
                    auto dot = s.rfind('.');
                    if (dot != std::string::npos && dot + 1 < s.size()) s = s.substr(dot + 1);
                    if (!s.empty()) {
                        s[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(s[0])));
                        short_name = s;
                    }
                }
            }
            out_display_name = !short_name.empty() ? short_name :
                               (!active_win->title.empty() ? active_win->title : "应用");
        }
    }

    std::string key = profile + ":" + std::to_string(wid);
    if (key == ns->bar_menu_key) return;
    ns->bar_menu_key = key;

    while (GtkWidget *child = gtk_widget_get_first_child(ns->bar_app_menus)) {
        gtk_box_remove(GTK_BOX(ns->bar_app_menus), child);
    }

    std::string close_cmd = "window:close:" + std::to_string(wid);
    std::string toggle_cmd = "window:toggle:" + std::to_string(wid);
    std::string max_cmd = "window:maximize:" + std::to_string(wid);
    std::string min_cmd = "window:minimize:" + std::to_string(wid);

    if (profile == "finder") {
        add_topbar_menu(ns, "桌面", {
            {"新建文件夹", "desktop:new-folder"},
            {"在文件管理中打开桌面", "desktop:open-folder"},
            {nullptr, ""},
            {"打开文件管理", "launch:files"},
            {"打开终端", "launch:terminal"}
        });
        add_topbar_menu(ns, "显示", {
            {"更换壁纸与主题...", "settings:open:appearance"},
            {"显示器与缩放设置...", "settings:open:display"},
            {"刷新桌面", "telemetry:refresh"}
        });
        add_topbar_menu(ns, "前往", {
            {"应用中心", "store:open"},
            {"游戏中心", "games:open"},
            {"浏览器", "launch:browser"},
            {"Steam", "launch:steam"}
        });
    } else if (profile == "games") {
        add_topbar_menu(ns, "游戏库", {
            {"扫描本地 Steam 游戏", "steam:scan"},
            {"启动 Steam 客户端", "launch:steam"},
            {"启动主机大屏 (Gamescope)", "launch:steam-gamepadui"}
        });
        add_topbar_menu(ns, "性能", {
            {"游戏性能与 MangoHud 设置...", "settings:open:perf"},
            {"蓝牙设置...", "settings:open:bt"}
        });
        add_topbar_menu(ns, "窗口", {
            {"应用中心", "store:open"},
            {nullptr, ""},
            {"最大化 / 还原", max_cmd},
            {"最小化", min_cmd},
            {"关闭游戏中心", close_cmd}
        });
    } else if (profile == "store") {
        add_topbar_menu(ns, "应用中心", {
            {"刷新应用目录", "store:refresh"},
            {"游戏中心", "games:open"}
        });
        add_topbar_menu(ns, "网络", {
            {"网络与代理设置...", "settings:open:wifi"}
        });
        add_topbar_menu(ns, "窗口", {
            {"最大化 / 还原", max_cmd},
            {"最小化", min_cmd},
            {"关闭应用中心", close_cmd}
        });
    } else if (profile == "settings") {
        add_topbar_menu(ns, "设置", {
            {"系统与硬件信息", "settings:open:system"},
            {"Wi-Fi 与网络代理", "settings:open:wifi"},
            {"蓝牙", "settings:open:bt"},
            {"显示器分辨率", "settings:open:display"},
            {"设备管理器与外置存储", "settings:open:devices"},
            {"声音", "settings:open:audio"},
            {"键盘与快捷键", "settings:open:shortcuts"},
            {"游戏性能优化", "settings:open:perf"},
            {"外观主题与输入法", "settings:open:appearance"},
            {"应用权限与安全", "settings:open:perms"}
        });
        add_topbar_menu(ns, "工具", {
            {"系统监视器 (进程与日志)", "monitor:open:procs"},
            {"Spinel Doctor 健康体检", "doctor:open"}
        });
        add_topbar_menu(ns, "窗口", {
            {"关闭系统设置", close_cmd}
        });
    } else if (profile == "monitor") {
        add_topbar_menu(ns, "监视器", {
            {"进程与资源监控", "monitor:open:procs"},
            {"刷新进程列表", "monitor:procs-get"},
            {"系统日志与诊断", "monitor:open:logs"},
            {nullptr, ""},
            {"Spinel Doctor 健康体检", "doctor:open"}
        });
        add_topbar_menu(ns, "窗口", {
            {"关闭系统监视器", close_cmd}
        });
    } else if (profile == "doctor") {
        add_topbar_menu(ns, "体检", {
            {"重新体检", "settings:doctor-scan"},
            {"导出脱敏诊断报告", "settings:doctor-export"},
            {nullptr, ""},
            {"打开系统监视器", "monitor:open:procs"}
        });
        add_topbar_menu(ns, "窗口", {
            {"关闭 Spinel Doctor", close_cmd}
        });
    } else if (profile == "browser") {
        add_topbar_menu(ns, "文件", {
            {"新建浏览器窗口", "launch:browser"},
            {"打开文件管理", "launch:files"},
            {nullptr, ""},
            {"关闭当前窗口", close_cmd}
        });
        add_topbar_menu(ns, "网络与输入", {
            {"网络代理设置...", "settings:open:wifi"},
            {"中文输入法设置...", "settings:open:appearance"}
        });
    } else if (profile == "terminal") {
        add_topbar_menu(ns, "Shell", {
            {"新建终端窗口", "launch:terminal"},
            {"打开文件管理", "launch:files"},
            {nullptr, ""},
            {"关闭当前终端", close_cmd}
        });
        add_topbar_menu(ns, "工具", {
            {"网络代理设置...", "settings:open:wifi"},
            {"系统监视器与日志...", "monitor:open:logs"}
        });
    } else if (profile == "files") {
        add_topbar_menu(ns, "文件", {
            {"新建文件管理窗口", "launch:files"},
            {"打开桌面文件夹", "desktop:open-folder"},
            {"打开终端", "launch:terminal"},
            {nullptr, ""},
            {"关闭当前窗口", close_cmd}
        });
        add_topbar_menu(ns, "前往", {
            {"应用中心", "store:open"},
            {"游戏中心", "games:open"}
        });
    } else if (profile == "steam") {
        add_topbar_menu(ns, "Steam", {
            {"打开游戏中心", "games:open"},
            {"启动主机大屏 (Gamescope)", "launch:steam-gamepadui"},
            {nullptr, ""},
            {"关闭当前窗口", close_cmd}
        });
        add_topbar_menu(ns, "性能", {
            {"MangoHud 与锁帧设置...", "settings:open:perf"},
            {"蓝牙设置...", "settings:open:bt"}
        });
    } else {
        add_topbar_menu(ns, "应用", {
            {"最大化 / 还原", max_cmd},
            {"最小化 / 切换", toggle_cmd},
            {"关闭当前窗口", close_cmd}
        });
        add_topbar_menu(ns, "前往", {
            {"应用中心", "store:open"},
            {"游戏中心", "games:open"},
            {"系统设置...", "settings:open:system"}
        });
    }
}

void sync_top_bar_workspaces(NativeShellState *ns) {
    if (!ns || !ns->bar_ws_box) return;
    while (GtkWidget *c = gtk_widget_get_first_child(ns->bar_ws_box)) {
        gtk_box_remove(GTK_BOX(ns->bar_ws_box), c);
    }

    auto list = list_tracked_workspaces();
    bool show = list.size() > 1;
    gtk_widget_set_visible(ns->bar_ws_box, show);
    if (ns->bar_ws_sep) gtk_widget_set_visible(ns->bar_ws_sep, show);
    if (!show) return;

    for (const auto &ws : list) {
        std::string badge = format_workspace_badge_label(ws.index, ws.name);
        std::string cmd = "workspace:switch:" + std::to_string(ws.index + 1);
        GtkWidget *btn = make_cmd_button(ns->app_state, badge.c_str(), "spinel-ws-btn", cmd.c_str());
        if (ws.active) gtk_widget_add_css_class(btn, "active");
        if (ws.urgent) gtk_widget_add_css_class(btn, "urgent");
        std::string tip = (ws.name.empty() ? ("工作区 " + std::to_string(ws.index + 1)) : ws.name) +
                          "（点击切换 · 滚轮上下切换 · Super+1~4 直达）";
        gtk_widget_set_tooltip_text(btn, tip.c_str());
        gtk_box_append(GTK_BOX(ns->bar_ws_box), btn);
    }
}

void sync_top_bar_tray(NativeShellState *ns) {
    if (!ns || !ns->bar_tray_box) return;
    rebuild_sni_tray_box(ns->bar_tray_box, 16);
    append_xembed_tray_box(ns->bar_tray_box, 16);
    if (ns->bar_tray_sep) {
        gtk_widget_set_visible(ns->bar_tray_sep, gtk_widget_get_visible(ns->bar_tray_box));
    }
}

void build_native_top_bar(GtkApplication *app, NativeShellState *ns) {
    AppState *state = ns->app_state;
    GtkWindow *win = GTK_WINDOW(gtk_application_window_new(app));
    gtk_window_set_title(win, "SpinelTopBar");
    gtk_widget_add_css_class(GTK_WIDGET(win), "spinel-transparent");
    gtk_window_set_default_size(win, -1, 30);

    gtk_layer_init_for_window(win);
    gtk_layer_set_namespace(win, "spinel-bar");
    gtk_layer_set_layer(win, GTK_LAYER_SHELL_LAYER_TOP);
    gtk_layer_set_anchor(win, GTK_LAYER_SHELL_EDGE_TOP, TRUE);
    gtk_layer_set_anchor(win, GTK_LAYER_SHELL_EDGE_LEFT, TRUE);
    gtk_layer_set_anchor(win, GTK_LAYER_SHELL_EDGE_RIGHT, TRUE);
    gtk_layer_auto_exclusive_zone_enable(win);
    gtk_layer_set_keyboard_mode(win, GTK_LAYER_SHELL_KEYBOARD_MODE_NONE);

    GtkWidget *root = gtk_center_box_new();
    gtk_widget_add_css_class(root, "spinel-topbar");
    gtk_widget_set_size_request(root, -1, 30);

    GtkWidget *left = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 2);
    gtk_widget_set_halign(left, GTK_ALIGN_START);
    gtk_widget_set_valign(left, GTK_ALIGN_CENTER);

    GtkWidget *brand_btn = gtk_menu_button_new();
    gtk_menu_button_set_has_frame(GTK_MENU_BUTTON(brand_btn), FALSE);
    gtk_widget_add_css_class(brand_btn, "spinel-bar-brandbtn");
    gtk_widget_set_tooltip_text(brand_btn, "Spinel OS 系统菜单");
    GtkWidget *gem_da = gtk_drawing_area_new();
    gtk_widget_set_size_request(gem_da, 17, 17);
    gtk_drawing_area_set_draw_func(GTK_DRAWING_AREA(gem_da), draw_gem_glyph, ns, nullptr);
    gtk_menu_button_set_child(GTK_MENU_BUTTON(brand_btn), gem_da);
    const bool sb = state && state->sandbox_shell_mode;
    gtk_menu_button_set_popover(GTK_MENU_BUTTON(brand_btn), make_topbar_popover_menu(state, sb ? std::vector<TopBarMenuEntry>{
        {"Spinel 平行沙箱桌面", "launcher:toggle"},
        {nullptr, ""},
        {"文件管理", "launch:files"},
        {"终端", "launch:terminal"},
        {"浏览器", "launch:browser"},
        {"搜索应用 (Alt+Space)", "launcher:toggle"}
    } : std::vector<TopBarMenuEntry>{
        {"关于 Spinel OS", "settings:open:system"},
        {nullptr, ""},
        {"系统设置...", "settings:open:system"},
        {"应用中心", "store:open"},
        {"游戏中心", "games:open"},
        {"系统监视器", "monitor:open:procs"},
        {"手机快传 (扫码传图/文件)", "drop:open"},
        {"Spinel Doctor 体检", "doctor:open"},
        {nullptr, ""},
        {"锁定屏幕", "system:lock"},
        {"睡眠", "system:suspend"},
        {"重新启动...", "power:reboot"},
        {"切换到 Windows...", "power:windows"},
        {"关机...", "power:shutdown"}
    }));

    ns->bar_active_lbl = gtk_label_new("桌面");
    gtk_widget_add_css_class(ns->bar_active_lbl, "spinel-bar-active");
    gtk_label_set_ellipsize(GTK_LABEL(ns->bar_active_lbl), PANGO_ELLIPSIZE_END);
    gtk_label_set_max_width_chars(GTK_LABEL(ns->bar_active_lbl), 16);

    auto make_bar_sep = +[]() -> GtkWidget * {
        GtkWidget *s = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
        gtk_widget_add_css_class(s, "spinel-bar-sep");
        gtk_widget_set_size_request(s, 1, 14);
        gtk_widget_set_valign(s, GTK_ALIGN_CENTER);
        return s;
    };

    ns->bar_app_menus = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 1);

    ns->bar_ws_sep = make_bar_sep();
    gtk_widget_set_visible(ns->bar_ws_sep, FALSE);

    ns->bar_ws_box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 2);
    gtk_widget_add_css_class(ns->bar_ws_box, "spinel-ws-strip");
    gtk_widget_set_valign(ns->bar_ws_box, GTK_ALIGN_CENTER);
    gtk_widget_set_visible(ns->bar_ws_box, FALSE);
    GtkEventController *ws_scroll = gtk_event_controller_scroll_new(GTK_EVENT_CONTROLLER_SCROLL_VERTICAL);
    g_signal_connect(ws_scroll, "scroll", G_CALLBACK(+[](GtkEventControllerScroll *, double, double dy, gpointer d) -> gboolean {
        auto *n = static_cast<NativeShellState *>(d);
        if (!n || std::abs(dy) < 0.05) return GDK_EVENT_PROPAGATE;
        trigger_cmd(n->app_state, dy > 0.0 ? "workspace:next" : "workspace:prev");
        return GDK_EVENT_STOP;
    }), ns);
    gtk_widget_add_controller(ns->bar_ws_box, ws_scroll);

    gtk_box_append(GTK_BOX(left), brand_btn);
    gtk_box_append(GTK_BOX(left), ns->bar_active_lbl);
    gtk_box_append(GTK_BOX(left), ns->bar_app_menus);
    gtk_box_append(GTK_BOX(left), ns->bar_ws_sep);
    gtk_box_append(GTK_BOX(left), ns->bar_ws_box);

    std::string init_name;
    sync_top_bar_app_menus(ns, nullptr, init_name);

    GtkWidget *right = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
    gtk_widget_set_halign(right, GTK_ALIGN_END);
    gtk_widget_set_valign(right, GTK_ALIGN_CENTER);

    GtkWidget *net_spd_btn = gtk_menu_button_new();
    gtk_menu_button_set_has_frame(GTK_MENU_BUTTON(net_spd_btn), FALSE);
    gtk_widget_add_css_class(net_spd_btn, "spinel-bar-menubtn");
    gtk_widget_add_css_class(net_spd_btn, "spinel-bar-netspeed-btn");
    ns->bar_net_speed_btn = net_spd_btn;

    GtkWidget *net_spd_row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 5);
    gtk_widget_set_valign(net_spd_row, GTK_ALIGN_CENTER);
    ns->bar_net_rx_lbl = gtk_label_new("↓0B");
    gtk_widget_add_css_class(ns->bar_net_rx_lbl, "spinel-bar-netspeed-rx");
    gtk_label_set_width_chars(GTK_LABEL(ns->bar_net_rx_lbl), 7);
    gtk_label_set_xalign(GTK_LABEL(ns->bar_net_rx_lbl), 1.0f);
    ns->bar_net_tx_lbl = gtk_label_new("↑0B");
    gtk_widget_add_css_class(ns->bar_net_tx_lbl, "spinel-bar-netspeed-tx");
    gtk_label_set_width_chars(GTK_LABEL(ns->bar_net_tx_lbl), 7);
    gtk_label_set_xalign(GTK_LABEL(ns->bar_net_tx_lbl), 1.0f);
    gtk_box_append(GTK_BOX(net_spd_row), ns->bar_net_rx_lbl);
    gtk_box_append(GTK_BOX(net_spd_row), ns->bar_net_tx_lbl);
    gtk_menu_button_set_child(GTK_MENU_BUTTON(net_spd_btn), net_spd_row);
    gtk_widget_set_tooltip_text(net_spd_btn, "实时网速（点击查看流量统计与接口详情）");

    GtkWidget *net_pop = gtk_popover_new();
    gtk_popover_set_has_arrow(GTK_POPOVER(net_pop), FALSE);
    gtk_widget_add_css_class(net_pop, "spinel-ctx-popover");
    GtkWidget *net_pop_box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
    gtk_widget_set_size_request(net_pop_box, 320, -1);

    GtkWidget *np_head = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    GtkWidget *np_title = gtk_label_new("实时网络流量");
    gtk_widget_add_css_class(np_title, "spinel-clip-head");
    gtk_widget_set_halign(np_title, GTK_ALIGN_START);
    ns->net_pop_iface_lbl = gtk_label_new("采样中");
    gtk_widget_add_css_class(ns->net_pop_iface_lbl, "spinel-net-iface-tag");
    gtk_widget_set_hexpand(ns->net_pop_iface_lbl, TRUE);
    gtk_widget_set_halign(ns->net_pop_iface_lbl, GTK_ALIGN_START);

    GtkWidget *np_reset_btn = gtk_button_new_with_label("重置");
    gtk_widget_add_css_class(np_reset_btn, "spinel-clip-clr");
    gtk_widget_set_tooltip_text(np_reset_btn, "重置本次会话累计流量与峰值统计");
    g_signal_connect(np_reset_btn, "clicked", G_CALLBACK(+[](GtkButton *, gpointer d) {
        auto *n = static_cast<NativeShellState *>(d);
        if (!n) return;
        n->net_sampler.reset_session();
        on_net_speed_tick(n);
        refresh_net_popover(n);
    }), ns);

    GtkWidget *np_mon_btn = gtk_button_new_with_label("监视器");
    gtk_widget_add_css_class(np_mon_btn, "spinel-clip-clr");
    gtk_widget_set_tooltip_text(np_mon_btn, "在系统监视器中查看详尽进程与网络面板");
    g_signal_connect(np_mon_btn, "clicked", G_CALLBACK(+[](GtkButton *, gpointer d) {
        auto *n = static_cast<NativeShellState *>(d);
        if (!n) return;
        trigger_cmd(n->app_state, "monitor:open:procs");
        if (n->net_speed_popover) gtk_popover_popdown(GTK_POPOVER(n->net_speed_popover));
    }), ns);

    GtkWidget *np_set_btn = gtk_button_new_with_label("设置");
    gtk_widget_add_css_class(np_set_btn, "spinel-clip-clr");
    gtk_widget_set_tooltip_text(np_set_btn, "打开 Wi-Fi 与网络设置");
    g_signal_connect(np_set_btn, "clicked", G_CALLBACK(+[](GtkButton *, gpointer d) {
        auto *n = static_cast<NativeShellState *>(d);
        if (!n) return;
        trigger_cmd(n->app_state, "settings:open:wifi");
        if (n->net_speed_popover) gtk_popover_popdown(GTK_POPOVER(n->net_speed_popover));
    }), ns);

    gtk_box_append(GTK_BOX(np_head), np_title);
    gtk_box_append(GTK_BOX(np_head), ns->net_pop_iface_lbl);
    gtk_box_append(GTK_BOX(np_head), np_reset_btn);
    gtk_box_append(GTK_BOX(np_head), np_mon_btn);
    gtk_box_append(GTK_BOX(np_head), np_set_btn);
    gtk_box_append(GTK_BOX(net_pop_box), np_head);

    GtkWidget *np_cards = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    auto make_stat_card = [&](const char *title, bool is_rx, GtkWidget *&out_val, GtkWidget *&out_sub) {
        GtkWidget *card = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
        gtk_widget_add_css_class(card, "spinel-net-stat-card");
        gtk_widget_set_hexpand(card, TRUE);
        GtkWidget *t_lbl = gtk_label_new(title);
        gtk_widget_add_css_class(t_lbl, "spinel-net-stat-title");
        gtk_widget_set_halign(t_lbl, GTK_ALIGN_START);
        out_val = gtk_label_new("0 B/s");
        gtk_widget_add_css_class(out_val, "spinel-net-stat-val");
        gtk_widget_add_css_class(out_val, is_rx ? "rx" : "tx");
        gtk_widget_set_halign(out_val, GTK_ALIGN_START);
        out_sub = gtk_label_new("本次 0 B");
        gtk_widget_add_css_class(out_sub, "spinel-net-stat-sub");
        gtk_widget_set_halign(out_sub, GTK_ALIGN_START);
        gtk_box_append(GTK_BOX(card), t_lbl);
        gtk_box_append(GTK_BOX(card), out_val);
        gtk_box_append(GTK_BOX(card), out_sub);
        gtk_box_append(GTK_BOX(np_cards), card);
    };
    make_stat_card("↓ 实时下载", true, ns->net_pop_rx_rate_lbl, ns->net_pop_rx_sess_lbl);
    make_stat_card("↑ 实时上传", false, ns->net_pop_tx_rate_lbl, ns->net_pop_tx_sess_lbl);
    gtk_box_append(GTK_BOX(net_pop_box), np_cards);

    GtkWidget *np_trend_head = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    GtkWidget *np_trend_lbl = gtk_label_new("近 60 秒吞吐趋势");
    gtk_widget_add_css_class(np_trend_lbl, "spinel-net-stat-sub");
    gtk_widget_set_halign(np_trend_lbl, GTK_ALIGN_START);
    ns->net_pop_peak_lbl = gtk_label_new("峰值 ↓ 0B  ↑ 0B");
    gtk_widget_add_css_class(ns->net_pop_peak_lbl, "spinel-net-stat-sub");
    gtk_widget_set_hexpand(ns->net_pop_peak_lbl, TRUE);
    gtk_widget_set_halign(ns->net_pop_peak_lbl, GTK_ALIGN_END);
    gtk_box_append(GTK_BOX(np_trend_head), np_trend_lbl);
    gtk_box_append(GTK_BOX(np_trend_head), ns->net_pop_peak_lbl);
    gtk_box_append(GTK_BOX(net_pop_box), np_trend_head);

    ns->net_pop_chart_da = gtk_drawing_area_new();
    gtk_widget_set_size_request(ns->net_pop_chart_da, -1, 64);
    gtk_drawing_area_set_draw_func(GTK_DRAWING_AREA(ns->net_pop_chart_da), draw_net_sparkline, ns, nullptr);
    gtk_box_append(GTK_BOX(net_pop_box), ns->net_pop_chart_da);

    gtk_box_append(GTK_BOX(net_pop_box), gtk_separator_new(GTK_ORIENTATION_HORIZONTAL));
    GtkWidget *np_if_title = gtk_label_new("网络接口");
    gtk_widget_add_css_class(np_if_title, "spinel-clip-head");
    gtk_widget_set_halign(np_if_title, GTK_ALIGN_START);
    gtk_box_append(GTK_BOX(net_pop_box), np_if_title);

    ns->net_pop_ifaces_box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 4);
    gtk_box_append(GTK_BOX(net_pop_box), ns->net_pop_ifaces_box);

    gtk_popover_set_child(GTK_POPOVER(net_pop), net_pop_box);
    ns->net_speed_popover = net_pop;
    g_signal_connect(net_pop, "show", G_CALLBACK(+[](GtkWidget *, gpointer d) {
        auto *n = static_cast<NativeShellState *>(d);
        if (!n) return;
        native_shell_set_cc_visible(n->app_state, false);
        refresh_net_popover(n);
    }), ns);
    gtk_menu_button_set_popover(GTK_MENU_BUTTON(net_spd_btn), net_pop);

    GtkWidget *mem_btn = make_cmd_button(state, nullptr, "spinel-bar-pill-btn", "monitor:open:procs");
    ns->bar_mem_lbl = gtk_label_new("--");
    gtk_widget_add_css_class(ns->bar_mem_lbl, "spinel-bar-mem");
    gtk_button_set_child(GTK_BUTTON(mem_btn), ns->bar_mem_lbl);
    gtk_widget_set_tooltip_text(mem_btn, "当前内存占用（点击打开系统监视器）");

    auto rebuild_ime_popover = +[](NativeShellState *n) {
        if (!n || !n->ime_menu_box) return;
        while (GtkWidget *c = gtk_widget_get_first_child(n->ime_menu_box)) {
            gtk_box_remove(GTK_BOX(n->ime_menu_box), c);
        }

        ImeStatusSnapshot st = query_ime_status();

        auto append_mode_row = [&](const char *title, const char *sub, bool active, const char *cmd) {
            GtkWidget *btn = make_cmd_button(n->app_state, nullptr, "spinel-ctx-item", cmd);
            if (active) gtk_widget_add_css_class(btn, "active");
            GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
            GtkWidget *chk = gtk_label_new(active ? "✓" : "");
            gtk_widget_set_size_request(chk, 14, -1);
            gtk_widget_set_halign(chk, GTK_ALIGN_CENTER);
            gtk_widget_add_css_class(chk, "spinel-ime-check");

            GtkWidget *txt = gtk_label_new(title);
            gtk_widget_set_hexpand(txt, TRUE);
            gtk_widget_set_halign(txt, GTK_ALIGN_START);

            GtkWidget *tag = gtk_label_new(sub);
            gtk_widget_add_css_class(tag, "spinel-clip-meta");

            gtk_box_append(GTK_BOX(row), chk);
            gtk_box_append(GTK_BOX(row), txt);
            gtk_box_append(GTK_BOX(row), tag);
            gtk_button_set_child(GTK_BUTTON(btn), row);
            g_signal_connect(btn, "clicked", G_CALLBACK(+[](GtkButton *, gpointer d) {
                auto *st_ns = static_cast<NativeShellState *>(d);
                if (st_ns && st_ns->ime_popover) gtk_popover_popdown(GTK_POPOVER(st_ns->ime_popover));
            }), n);
            gtk_box_append(GTK_BOX(n->ime_menu_box), btn);
        };

        append_mode_row("英文输入", "EN", !st.active_zh, "ime:mode:en");
        append_mode_row("中文输入", st.traditional ? "繁" : "中", st.active_zh, "ime:mode:zh");

        gtk_box_append(GTK_BOX(n->ime_menu_box), gtk_separator_new(GTK_ORIENTATION_HORIZONTAL));

        GtkWidget *hint_row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
        gtk_widget_add_css_class(hint_row, "spinel-ime-hint-row");
        GtkWidget *hint_lbl = gtk_label_new("切换快捷键");
        gtk_widget_set_hexpand(hint_lbl, TRUE);
        gtk_widget_set_halign(hint_lbl, GTK_ALIGN_START);
        gtk_widget_add_css_class(hint_lbl, "spinel-clip-meta");
        GtkWidget *hint_key = gtk_label_new("Shift · Ctrl+Space");
        gtk_widget_add_css_class(hint_key, "spinel-ime-kbd");
        gtk_box_append(GTK_BOX(hint_row), hint_lbl);
        gtk_box_append(GTK_BOX(hint_row), hint_key);
        gtk_box_append(GTK_BOX(n->ime_menu_box), hint_row);

        gtk_box_append(GTK_BOX(n->ime_menu_box), gtk_separator_new(GTK_ORIENTATION_HORIZONTAL));

        GtkWidget *cfg_btn = make_cmd_button(n->app_state, "输入法设置…", "spinel-ctx-item", "settings:open:appearance");
        g_signal_connect(cfg_btn, "clicked", G_CALLBACK(+[](GtkButton *, gpointer d) {
            auto *st_ns = static_cast<NativeShellState *>(d);
            if (st_ns && st_ns->ime_popover) gtk_popover_popdown(GTK_POPOVER(st_ns->ime_popover));
        }), n);
        gtk_box_append(GTK_BOX(n->ime_menu_box), cfg_btn);
    };

    GtkWidget *ime_btn = gtk_menu_button_new();
    gtk_menu_button_set_has_frame(GTK_MENU_BUTTON(ime_btn), FALSE);
    gtk_widget_add_css_class(ime_btn, "spinel-bar-menubtn");
    gtk_widget_add_css_class(ime_btn, "spinel-bar-ime-btn");
    ns->bar_ime_btn = ime_btn;
    ns->bar_ime_lbl = gtk_label_new("EN");
    gtk_widget_add_css_class(ns->bar_ime_lbl, "spinel-bar-ime");
    gtk_menu_button_set_child(GTK_MENU_BUTTON(ime_btn), ns->bar_ime_lbl);
    gtk_widget_set_tooltip_text(ime_btn, "输入法（点击打开菜单 · Shift / Ctrl+Space 切换中英文）");

    GtkGesture *ime_rclick = gtk_gesture_click_new();
    gtk_gesture_single_set_button(GTK_GESTURE_SINGLE(ime_rclick), GDK_BUTTON_SECONDARY);
    g_signal_connect(ime_rclick, "pressed", G_CALLBACK(+[](GtkGestureClick *g, int, double, double, gpointer d) {
        gtk_gesture_set_state(GTK_GESTURE(g), GTK_EVENT_SEQUENCE_CLAIMED);
        auto *st_ns = static_cast<NativeShellState *>(d);
        if (st_ns) trigger_cmd(st_ns->app_state, "ime:toggle");
    }), ns);
    gtk_widget_add_controller(ime_btn, GTK_EVENT_CONTROLLER(ime_rclick));

    GtkWidget *ipop = gtk_popover_new();
    gtk_popover_set_has_arrow(GTK_POPOVER(ipop), FALSE);
    gtk_widget_add_css_class(ipop, "spinel-ctx-popover");
    GtkWidget *ibox = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
    gtk_widget_set_size_request(ibox, 224, -1);
    gtk_popover_set_child(GTK_POPOVER(ipop), ibox);
    ns->ime_popover = ipop;
    ns->ime_menu_box = ibox;
    g_object_set_data(G_OBJECT(ipop), "rebuild_fn", reinterpret_cast<gpointer>(rebuild_ime_popover));
    g_signal_connect(ipop, "notify::visible", G_CALLBACK(+[](GObject *obj, GParamSpec *, gpointer d) {
        if (gtk_widget_get_visible(GTK_WIDGET(obj))) {
            auto fn = reinterpret_cast<void (*)(NativeShellState *)>(g_object_get_data(obj, "rebuild_fn"));
            if (fn) fn(static_cast<NativeShellState *>(d));
        }
    }), ns);
    gtk_menu_button_set_popover(GTK_MENU_BUTTON(ime_btn), ipop);

    auto rebuild_clip_popover = +[](NativeShellState *n) {
        if (!n || !n->clip_list_box) return;
        while (GtkWidget *c = gtk_widget_get_first_child(n->clip_list_box)) {
            gtk_box_remove(GTK_BOX(n->clip_list_box), c);
        }

        GtkWidget *head = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
        GtkWidget *title = gtk_label_new("剪贴板历史 (Super+V)");
        gtk_widget_add_css_class(title, "spinel-clip-head");
        gtk_widget_set_hexpand(title, TRUE);
        gtk_widget_set_halign(title, GTK_ALIGN_START);
        gtk_box_append(GTK_BOX(head), title);

        GtkWidget *expand = gtk_button_new_with_label("搜索/管理");
        gtk_widget_add_css_class(expand, "spinel-clip-clr");
        g_signal_connect(expand, "clicked", G_CALLBACK(+[](GtkButton *, gpointer d) {
            auto *st_ns = static_cast<NativeShellState *>(d);
            if (st_ns->clip_popover) gtk_popover_popdown(GTK_POPOVER(st_ns->clip_popover));
            trigger_cmd(st_ns->app_state, "clip:toggle");
        }), n);
        gtk_box_append(GTK_BOX(head), expand);

        GtkWidget *clr = gtk_button_new_with_label("清空");
        gtk_widget_add_css_class(clr, "spinel-clip-clr");
        g_signal_connect(clr, "clicked", G_CALLBACK(+[](GtkButton *, gpointer d) {
            auto *st_ns = static_cast<NativeShellState *>(d);
            trigger_cmd(st_ns->app_state, "clip:clear");
            if (st_ns->clip_popover) gtk_popover_popdown(GTK_POPOVER(st_ns->clip_popover));
        }), n);
        gtk_box_append(GTK_BOX(head), clr);
        gtk_box_append(GTK_BOX(n->clip_list_box), head);
        gtk_box_append(GTK_BOX(n->clip_list_box), gtk_separator_new(GTK_ORIENTATION_HORIZONTAL));

        auto items = load_clipboard_history();
        if (items.empty()) {
            GtkWidget *empty = gtk_label_new("暂无记录 · 复制文字或截图后自动收录于此\n按 Super+V 打开搜索、置顶与图片预览面板");
            gtk_widget_add_css_class(empty, "spinel-clip-empty");
            gtk_label_set_justify(GTK_LABEL(empty), GTK_JUSTIFY_CENTER);
            gtk_box_append(GTK_BOX(n->clip_list_box), empty);
            return;
        }

        const size_t max_pop = std::min<size_t>(items.size(), 10);
        for (size_t i = 0; i < max_pop; ++i) {
            std::string preview;
            if (items[i].kind == "image") {
                preview = "[图片] " + items[i].text;
            } else {
                preview.reserve(items[i].text.size());
                for (char ch : items[i].text) {
                    if (ch == '\n' || ch == '\r' || ch == '\t') {
                        if (preview.empty() || preview.back() != ' ') preview += ' ';
                    } else {
                        preview += ch;
                    }
                }
                preview = trim_copy(preview);
                if (preview.empty()) preview = "(空白文本)";
            }
            if (items[i].pinned) preview = "📌 " + preview;

            char tbuf[16]{};
            if (items[i].ts > 0) {
                std::time_t tt = static_cast<std::time_t>(items[i].ts);
                std::tm tmv{};
                localtime_r(&tt, &tmv);
                std::strftime(tbuf, sizeof(tbuf), "%H:%M", &tmv);
            }

            std::string cmd = !items[i].id.empty()
                ? ("clip:copy-id:" + items[i].id)
                : ("clip:copy:" + std::to_string(i));
            GtkWidget *btn = make_cmd_button(n->app_state, nullptr, "spinel-clip-row", cmd.c_str());
            GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
            GtkWidget *idx_lbl = gtk_label_new(std::to_string(i + 1).c_str());
            gtk_widget_add_css_class(idx_lbl, "spinel-clip-idx");

            GtkWidget *txt_lbl = gtk_label_new(preview.c_str());
            gtk_widget_add_css_class(txt_lbl, "spinel-clip-txt");
            gtk_widget_set_hexpand(txt_lbl, TRUE);
            gtk_widget_set_halign(txt_lbl, GTK_ALIGN_START);
            gtk_label_set_ellipsize(GTK_LABEL(txt_lbl), PANGO_ELLIPSIZE_END);
            gtk_label_set_max_width_chars(GTK_LABEL(txt_lbl), 34);

            GtkWidget *meta_lbl = gtk_label_new(tbuf);
            gtk_widget_add_css_class(meta_lbl, "spinel-clip-meta");

            gtk_box_append(GTK_BOX(row), idx_lbl);
            gtk_box_append(GTK_BOX(row), txt_lbl);
            gtk_box_append(GTK_BOX(row), meta_lbl);
            gtk_button_set_child(GTK_BUTTON(btn), row);
            g_signal_connect(btn, "clicked", G_CALLBACK(+[](GtkButton *, gpointer d) {
                auto *st_ns = static_cast<NativeShellState *>(d);
                if (st_ns && st_ns->clip_popover) gtk_popover_popdown(GTK_POPOVER(st_ns->clip_popover));
            }), n);
            gtk_box_append(GTK_BOX(n->clip_list_box), btn);
        }
    };

    GtkWidget *clip_btn = gtk_menu_button_new();
    gtk_menu_button_set_has_frame(GTK_MENU_BUTTON(clip_btn), FALSE);
    gtk_widget_add_css_class(clip_btn, "spinel-bar-icon-menubtn");
    gtk_widget_set_tooltip_text(clip_btn, "剪贴板历史（按 Super+V 打开搜索、置顶与图片历史）");
    GtkWidget *clip_da = gtk_drawing_area_new();
    gtk_widget_set_size_request(clip_da, 17, 17);
    gtk_widget_set_halign(clip_da, GTK_ALIGN_CENTER);
    gtk_widget_set_valign(clip_da, GTK_ALIGN_CENTER);
    gtk_drawing_area_set_draw_func(GTK_DRAWING_AREA(clip_da), draw_glyph_cb,
                                   reinterpret_cast<gpointer>(static_cast<intptr_t>(BarGlyph::Clipboard)), nullptr);
    gtk_menu_button_set_child(GTK_MENU_BUTTON(clip_btn), clip_da);

    GtkWidget *cpop = gtk_popover_new();
    gtk_popover_set_has_arrow(GTK_POPOVER(cpop), FALSE);
    gtk_widget_add_css_class(cpop, "spinel-ctx-popover");
    GtkWidget *cbox = gtk_box_new(GTK_ORIENTATION_VERTICAL, 3);
    gtk_widget_set_size_request(cbox, 310, -1);
    gtk_popover_set_child(GTK_POPOVER(cpop), cbox);
    ns->clip_popover = cpop;
    ns->clip_list_box = cbox;
    g_object_set_data(G_OBJECT(cpop), "rebuild_fn", reinterpret_cast<gpointer>(rebuild_clip_popover));
    g_signal_connect(cpop, "notify::visible", G_CALLBACK(+[](GObject *obj, GParamSpec *, gpointer d) {
        if (gtk_widget_get_visible(GTK_WIDGET(obj))) {
            auto fn = reinterpret_cast<void (*)(NativeShellState *)>(g_object_get_data(obj, "rebuild_fn"));
            if (fn) fn(static_cast<NativeShellState *>(d));
        }
    }), ns);
    gtk_menu_button_set_popover(GTK_MENU_BUTTON(clip_btn), cpop);

    auto rebuild_notif_popover = +[](NativeShellState *n) {
        if (!n || !n->notif_list_box) return;
        while (GtkWidget *c = gtk_widget_get_first_child(n->notif_list_box)) {
            gtk_box_remove(GTK_BOX(n->notif_list_box), c);
        }

        GtkWidget *date_row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
        g_autoptr(GDateTime) now = g_date_time_new_now_local();
        g_autofree char *date = g_date_time_format(now, "%Y年%-m月%-d日");
        GtkWidget *date_label = gtk_label_new(date);
        gtk_widget_add_css_class(date_label, "spinel-clip-head");
        gtk_widget_set_hexpand(date_label, TRUE);
        gtk_widget_set_halign(date_label, GTK_ALIGN_START);
        gtk_box_append(GTK_BOX(date_row), date_label);
        GtkWidget *calendar = gtk_calendar_new();
        gtk_calendar_set_show_week_numbers(GTK_CALENDAR(calendar), TRUE);
        GtkWidget *today = gtk_button_new_from_icon_name("x-office-calendar-symbolic");
        gtk_widget_set_tooltip_text(today, "回到今天");
        gtk_accessible_update_property(GTK_ACCESSIBLE(today), GTK_ACCESSIBLE_PROPERTY_LABEL, "回到今天", -1);
        g_signal_connect(today, "clicked", G_CALLBACK(+[](GtkButton *, gpointer data) {
            g_autoptr(GDateTime) current = g_date_time_new_now_local();
#if GTK_CHECK_VERSION(4, 20, 0)
            gtk_calendar_set_date(GTK_CALENDAR(data), current);
#else
            gtk_calendar_select_day(GTK_CALENDAR(data), current);
#endif
        }), calendar);
        gtk_box_append(GTK_BOX(date_row), today);
        GtkWidget *clock_cfg_btn = gtk_button_new_from_icon_name("preferences-system-time-symbolic");
        gtk_widget_set_tooltip_text(clock_cfg_btn, "日期、时间与语言设置");
        gtk_accessible_update_property(GTK_ACCESSIBLE(clock_cfg_btn), GTK_ACCESSIBLE_PROPERTY_LABEL, "日期、时间与语言设置", -1);
        g_signal_connect(clock_cfg_btn, "clicked", G_CALLBACK(+[](GtkButton *, gpointer d) {
            auto *st_ns = static_cast<NativeShellState *>(d);
            if (!st_ns) return;
            trigger_cmd(st_ns->app_state, "settings:open:locale");
            if (st_ns->notif_popover) gtk_popover_popdown(GTK_POPOVER(st_ns->notif_popover));
        }), n);
        gtk_box_append(GTK_BOX(date_row), clock_cfg_btn);
        gtk_box_append(GTK_BOX(n->notif_list_box), date_row);
        gtk_box_append(GTK_BOX(n->notif_list_box), calendar);
        gtk_box_append(GTK_BOX(n->notif_list_box), gtk_separator_new(GTK_ORIENTATION_HORIZONTAL));

        bool dnd = get_dnd_enabled();
        GtkWidget *head = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
        std::string title_txt = dnd ? "通知历史（勿扰已开启）" : "系统通知历史";
        GtkWidget *title = gtk_label_new(title_txt.c_str());
        gtk_widget_add_css_class(title, "spinel-clip-head");
        gtk_widget_set_hexpand(title, TRUE);
        gtk_widget_set_halign(title, GTK_ALIGN_START);
        gtk_box_append(GTK_BOX(head), title);

        GtkWidget *dnd_btn = gtk_button_new_with_label(dnd ? "关闭勿扰" : "勿扰");
        gtk_widget_add_css_class(dnd_btn, "spinel-clip-clr");
        g_signal_connect(dnd_btn, "clicked", G_CALLBACK(+[](GtkButton *, gpointer d) {
            auto *st_ns = static_cast<NativeShellState *>(d);
            trigger_cmd(st_ns->app_state, "dnd:toggle");
            if (st_ns->notif_popover) gtk_popover_popdown(GTK_POPOVER(st_ns->notif_popover));
        }), n);
        gtk_box_append(GTK_BOX(head), dnd_btn);

        GtkWidget *clr = gtk_button_new_with_label("清空");
        gtk_widget_add_css_class(clr, "spinel-clip-clr");
        g_signal_connect(clr, "clicked", G_CALLBACK(+[](GtkButton *, gpointer d) {
            auto *st_ns = static_cast<NativeShellState *>(d);
            auto all = fetch_notification_history();
            for (const auto &it : all) {
                if (it.id > st_ns->notif_cleared_max_id) st_ns->notif_cleared_max_id = it.id;
            }
            dismiss_all_notifications();
            if (st_ns->notif_popover) gtk_popover_popdown(GTK_POPOVER(st_ns->notif_popover));
        }), n);
        gtk_box_append(GTK_BOX(head), clr);
        gtk_box_append(GTK_BOX(n->notif_list_box), head);
        gtk_box_append(GTK_BOX(n->notif_list_box), gtk_separator_new(GTK_ORIENTATION_HORIZONTAL));

        GtkWidget *notifications = gtk_box_new(GTK_ORIENTATION_VERTICAL, 3);
        GtkWidget *notification_scroll = gtk_scrolled_window_new();
        gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(notification_scroll), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
        gtk_scrolled_window_set_max_content_height(GTK_SCROLLED_WINDOW(notification_scroll), 240);
        gtk_scrolled_window_set_propagate_natural_height(GTK_SCROLLED_WINDOW(notification_scroll), TRUE);
        gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(notification_scroll), notifications);
        gtk_box_append(GTK_BOX(n->notif_list_box), notification_scroll);

        auto raw_items = fetch_notification_history();
        std::vector<NotificationHistoryItem> items;
        for (auto &it : raw_items) {
            if (it.id == 0 || it.id > n->notif_cleared_max_id) {
                items.push_back(std::move(it));
            }
        }
        if (items.empty()) {
            GtkWidget *empty = gtk_label_new("暂无历史通知\n（系统通知与截图/安装提示会保留在此）");
            gtk_widget_add_css_class(empty, "spinel-clip-empty");
            gtk_label_set_justify(GTK_LABEL(empty), GTK_JUSTIFY_CENTER);
            gtk_box_append(GTK_BOX(notifications), empty);
            return;
        }

        for (const auto &it : items) {
            GtkWidget *row = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
            gtk_widget_add_css_class(row, "spinel-clip-row");
            std::string top_s = (it.app_name.empty() ? "系统" : it.app_name) + " · " +
                                (it.summary.empty() ? "通知" : it.summary);
            GtkWidget *t_lbl = gtk_label_new(top_s.c_str());
            gtk_widget_add_css_class(t_lbl, "spinel-clip-txt");
            gtk_widget_set_halign(t_lbl, GTK_ALIGN_START);
            gtk_label_set_ellipsize(GTK_LABEL(t_lbl), PANGO_ELLIPSIZE_END);
            gtk_label_set_max_width_chars(GTK_LABEL(t_lbl), 38);
            gtk_box_append(GTK_BOX(row), t_lbl);

            if (!it.body.empty()) {
                GtkWidget *b_lbl = gtk_label_new(it.body.c_str());
                gtk_widget_add_css_class(b_lbl, "spinel-clip-meta");
                gtk_widget_set_halign(b_lbl, GTK_ALIGN_START);
                gtk_label_set_ellipsize(GTK_LABEL(b_lbl), PANGO_ELLIPSIZE_END);
                gtk_label_set_max_width_chars(GTK_LABEL(b_lbl), 42);
                gtk_box_append(GTK_BOX(row), b_lbl);
            }
            gtk_box_append(GTK_BOX(notifications), row);
        }
    };

    GtkWidget *search_btn = make_glyph_icon_btn(state, BarGlyph::Search, "全局搜索 / 启动器 (Alt+Space)", "launcher:toggle");

    ns->bar_vol_btn = make_cmd_button(state, nullptr, "spinel-bar-icon-btn", "system:audio-mute-toggle");
    gtk_widget_set_tooltip_text(ns->bar_vol_btn, "声音状态（点击静音切换）");
    GtkWidget *vol_da = gtk_drawing_area_new();
    gtk_widget_set_size_request(vol_da, 17, 17);
    gtk_widget_set_halign(vol_da, GTK_ALIGN_CENTER);
    gtk_widget_set_valign(vol_da, GTK_ALIGN_CENTER);
    gtk_drawing_area_set_draw_func(GTK_DRAWING_AREA(vol_da),
        +[](GtkDrawingArea *da, cairo_t *cr, int w, int h, gpointer d) {
            auto *n = static_cast<NativeShellState *>(d);
            GdkRGBA fg{1.0f, 1.0f, 1.0f, 0.94f};
            gtk_widget_get_color(GTK_WIDGET(da), &fg);
            draw_monochrome_glyph(cr, w, h, (n && n->bar_vol_muted) ? BarGlyph::Mute : BarGlyph::Volume, fg);
        }, ns, nullptr);
    gtk_button_set_child(GTK_BUTTON(ns->bar_vol_btn), vol_da);
    ns->bar_vol_da = vol_da;

    ns->bar_net_btn = make_cmd_button(state, nullptr, "spinel-bar-icon-btn", "settings:open:wifi");
    gtk_widget_set_tooltip_text(ns->bar_net_btn, "网络状态（点击打开网络设置）");
    GtkWidget *net_da = gtk_drawing_area_new();
    gtk_widget_set_size_request(net_da, 17, 17);
    gtk_widget_set_halign(net_da, GTK_ALIGN_CENTER);
    gtk_widget_set_valign(net_da, GTK_ALIGN_CENTER);
    gtk_drawing_area_set_draw_func(GTK_DRAWING_AREA(net_da),
        +[](GtkDrawingArea *da, cairo_t *cr, int w, int h, gpointer d) {
            auto *n = static_cast<NativeShellState *>(d);
            GdkRGBA fg{1.0f, 1.0f, 1.0f, 0.94f};
            gtk_widget_get_color(GTK_WIDGET(da), &fg);
            BarGlyph g = BarGlyph::Wifi;
            if (n && n->bar_net_kind == "ethernet") g = BarGlyph::Ethernet;
            else if (n && n->bar_net_kind == "offline") g = BarGlyph::Offline;
            draw_monochrome_glyph(cr, w, h, g, fg);
        }, ns, nullptr);
    gtk_button_set_child(GTK_BUTTON(ns->bar_net_btn), net_da);
    ns->bar_net_da = net_da;

    ns->bar_cc_btn = make_glyph_icon_btn(state, BarGlyph::ControlCenter, "控制中心", "cc:toggle");

    ns->bar_bat_box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 4);
    gtk_widget_add_css_class(ns->bar_bat_box, "spinel-bar-bat");
    gtk_widget_set_valign(ns->bar_bat_box, GTK_ALIGN_CENTER);
    GtkWidget *bat_da = gtk_drawing_area_new();
    gtk_widget_set_size_request(bat_da, 17, 17);
    gtk_widget_set_valign(bat_da, GTK_ALIGN_CENTER);
    gtk_drawing_area_set_draw_func(GTK_DRAWING_AREA(bat_da), draw_glyph_cb,
                                   reinterpret_cast<gpointer>(static_cast<intptr_t>(BarGlyph::Battery)), nullptr);
    ns->bar_bat_lbl = gtk_label_new("");
    gtk_widget_add_css_class(ns->bar_bat_lbl, "spinel-bar-mem");
    gtk_box_append(GTK_BOX(ns->bar_bat_box), bat_da);
    gtk_box_append(GTK_BOX(ns->bar_bat_box), ns->bar_bat_lbl);
    gtk_widget_set_visible(ns->bar_bat_box, FALSE);

    GtkWidget *notif_clock_btn = gtk_menu_button_new();
    gtk_menu_button_set_has_frame(GTK_MENU_BUTTON(notif_clock_btn), FALSE);
    gtk_widget_add_css_class(notif_clock_btn, "spinel-bar-menubtn");
    gtk_widget_add_css_class(notif_clock_btn, "spinel-bar-clock-btn");
    gtk_widget_set_tooltip_text(notif_clock_btn, "通知历史、勿扰模式与日期时间");

    GtkWidget *nc_row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 5);
    gtk_widget_set_valign(nc_row, GTK_ALIGN_CENTER);
    GtkWidget *notif_da = gtk_drawing_area_new();
    gtk_widget_set_size_request(notif_da, 16, 16);
    gtk_widget_set_valign(notif_da, GTK_ALIGN_CENTER);
    gtk_drawing_area_set_draw_func(GTK_DRAWING_AREA(notif_da),
        +[](GtkDrawingArea *da, cairo_t *cr, int w, int h, gpointer d) {
            auto *n = static_cast<NativeShellState *>(d);
            GdkRGBA fg{1.0f, 1.0f, 1.0f, 0.94f};
            gtk_widget_get_color(GTK_WIDGET(da), &fg);
            draw_monochrome_glyph(cr, w, h, (n && n->bar_notif_dnd) ? BarGlyph::Dnd : BarGlyph::Bell, fg);
        }, ns, nullptr);
    ns->bar_notif_da = notif_da;

    ns->bar_clock_lbl = gtk_label_new("--:--");
    gtk_widget_add_css_class(ns->bar_clock_lbl, "spinel-bar-clock");
    gtk_box_append(GTK_BOX(nc_row), notif_da);
    gtk_box_append(GTK_BOX(nc_row), ns->bar_clock_lbl);
    gtk_menu_button_set_child(GTK_MENU_BUTTON(notif_clock_btn), nc_row);

    GtkWidget *npop = gtk_popover_new();
    gtk_popover_set_has_arrow(GTK_POPOVER(npop), FALSE);
    gtk_widget_add_css_class(npop, "spinel-ctx-popover");
    GtkWidget *nbox = gtk_box_new(GTK_ORIENTATION_VERTICAL, 3);
    gtk_widget_set_size_request(nbox, 320, -1);
    gtk_popover_set_child(GTK_POPOVER(npop), nbox);
    ns->notif_popover = npop;
    ns->notif_list_box = nbox;
    g_object_set_data(G_OBJECT(npop), "rebuild_fn", reinterpret_cast<gpointer>(rebuild_notif_popover));
    g_signal_connect(npop, "notify::visible", G_CALLBACK(+[](GObject *obj, GParamSpec *, gpointer d) {
        if (gtk_widget_get_visible(GTK_WIDGET(obj))) {
            auto fn = reinterpret_cast<void (*)(NativeShellState *)>(g_object_get_data(obj, "rebuild_fn"));
            if (fn) fn(static_cast<NativeShellState *>(d));
        }
    }), ns);
    gtk_menu_button_set_popover(GTK_MENU_BUTTON(notif_clock_btn), npop);

    ns->bar_tray_box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 2);
    gtk_widget_add_css_class(ns->bar_tray_box, "spinel-tray-box");
    gtk_widget_set_valign(ns->bar_tray_box, GTK_ALIGN_CENTER);
    gtk_widget_set_visible(ns->bar_tray_box, FALSE);
    ns->bar_tray_sep = make_bar_sep();
    gtk_widget_set_visible(ns->bar_tray_sep, FALSE);

    GtkWidget *sandbox_btn = gtk_button_new();
    gtk_button_set_has_frame(GTK_BUTTON(sandbox_btn), FALSE);
    gtk_widget_add_css_class(sandbox_btn, "spinel-bar-icon-btn");
    gtk_widget_add_css_class(sandbox_btn, "spinel-bar-sandbox-pill");
    gtk_widget_set_tooltip_text(sandbox_btn, "平行沙箱桌面（点击显示 / 收起画中画）");
    GtkWidget *sb_row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 4);
    GtkWidget *sb_dot = gtk_label_new("●");
    gtk_widget_add_css_class(sb_dot, "spinel-sandbox-dot");
    ns->bar_sandbox_lbl = gtk_label_new("沙箱");
    gtk_widget_add_css_class(ns->bar_sandbox_lbl, "spinel-bar-ime");
    gtk_box_append(GTK_BOX(sb_row), sb_dot);
    gtk_box_append(GTK_BOX(sb_row), ns->bar_sandbox_lbl);
    gtk_button_set_child(GTK_BUTTON(sandbox_btn), sb_row);
    g_object_set_data_full(G_OBJECT(sandbox_btn), "spinel-cmd", g_strdup("sandbox:toggle-pip"), g_free);
    g_signal_connect(sandbox_btn, "clicked", G_CALLBACK(on_cmd_button_clicked), ns->app_state);
    gtk_widget_set_visible(sandbox_btn, FALSE);
    ns->bar_sandbox_btn = sandbox_btn;

    GtkWidget *rec_btn = gtk_button_new();
    gtk_button_set_has_frame(GTK_BUTTON(rec_btn), FALSE);
    gtk_widget_add_css_class(rec_btn, "spinel-bar-icon-btn");
    gtk_widget_add_css_class(rec_btn, "spinel-bar-rec-pill");
    gtk_widget_set_tooltip_text(rec_btn, "正在录屏（点击立即停止并保存）");
    GtkWidget *rec_row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 4);
    GtkWidget *rec_dot = gtk_label_new("●");
    gtk_widget_add_css_class(rec_dot, "spinel-rec-dot");
    ns->bar_rec_lbl = gtk_label_new("00:00");
    gtk_widget_add_css_class(ns->bar_rec_lbl, "spinel-bar-ime");
    gtk_box_append(GTK_BOX(rec_row), rec_dot);
    gtk_box_append(GTK_BOX(rec_row), ns->bar_rec_lbl);
    gtk_button_set_child(GTK_BUTTON(rec_btn), rec_row);
    g_signal_connect(rec_btn, "clicked", G_CALLBACK(+[](GtkButton *, gpointer) {
        spawn_argv_detached({"spinel-record", "stop"});
    }), nullptr);
    gtk_widget_set_visible(rec_btn, FALSE);
    ns->bar_rec_btn = rec_btn;

    GtkWidget *ai_pill = sb ? nullptr : build_agent_island_widget(ns);

    GtkWidget *pills_box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 4);
    gtk_widget_set_valign(pills_box, GTK_ALIGN_CENTER);
    gtk_box_append(GTK_BOX(pills_box), ns->bar_rec_btn);
    gtk_box_append(GTK_BOX(pills_box), ns->bar_sandbox_btn);
    gtk_box_append(GTK_BOX(pills_box), ns->bar_net_speed_btn);
    gtk_box_append(GTK_BOX(pills_box), mem_btn);
    gtk_box_append(GTK_BOX(pills_box), ime_btn);

    GtkWidget *tools_box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 2);
    gtk_widget_set_valign(tools_box, GTK_ALIGN_CENTER);
    gtk_box_append(GTK_BOX(tools_box), clip_btn);
    gtk_box_append(GTK_BOX(tools_box), search_btn);

    GtkWidget *ctrl_box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 2);
    gtk_widget_add_css_class(ctrl_box, "spinel-bar-group");
    gtk_widget_set_valign(ctrl_box, GTK_ALIGN_CENTER);
    gtk_box_append(GTK_BOX(ctrl_box), ns->bar_vol_btn);
    gtk_box_append(GTK_BOX(ctrl_box), ns->bar_net_btn);
    gtk_box_append(GTK_BOX(ctrl_box), ns->bar_cc_btn);
    gtk_box_append(GTK_BOX(ctrl_box), ns->bar_bat_box);

    GtkWidget *sep_pills = make_bar_sep();
    GtkWidget *sep1 = make_bar_sep();

    gtk_box_append(GTK_BOX(right), ns->bar_tray_box);
    gtk_box_append(GTK_BOX(right), ns->bar_tray_sep);
    gtk_box_append(GTK_BOX(right), pills_box);
    gtk_box_append(GTK_BOX(right), sep_pills);
    gtk_box_append(GTK_BOX(right), tools_box);
    gtk_box_append(GTK_BOX(right), sep1);
    gtk_box_append(GTK_BOX(right), ctrl_box);
    gtk_box_append(GTK_BOX(right), make_bar_sep());
    gtk_box_append(GTK_BOX(right), notif_clock_btn);

    if (sb) {
        gtk_label_set_text(GTK_LABEL(ns->bar_sandbox_lbl), "平行沙箱");
        g_object_set_data_full(G_OBJECT(ns->bar_sandbox_btn), "spinel-cmd", g_strdup("launcher:toggle"), g_free);
        gtk_widget_set_tooltip_text(ns->bar_sandbox_btn, "当前处于隔离平行沙箱桌面（点击搜索应用）");
        gtk_widget_set_visible(ns->bar_sandbox_btn, TRUE);
        gtk_widget_set_visible(ns->bar_net_speed_btn, FALSE);
        gtk_widget_set_visible(mem_btn, FALSE);
        gtk_widget_set_visible(clip_btn, FALSE);
        gtk_widget_set_visible(sep1, FALSE);
        gtk_widget_set_visible(ctrl_box, FALSE);
        gtk_widget_set_visible(ns->bar_vol_btn, FALSE);
        gtk_widget_set_visible(ns->bar_net_btn, FALSE);
        gtk_widget_set_visible(ns->bar_cc_btn, FALSE);
        gtk_widget_set_visible(ns->bar_bat_box, FALSE);
    }

    gtk_center_box_set_start_widget(GTK_CENTER_BOX(root), left);
    if (ai_pill) {
        gtk_widget_set_valign(ai_pill, GTK_ALIGN_CENTER);
        gtk_center_box_set_center_widget(GTK_CENTER_BOX(root), ai_pill);
    }
    gtk_center_box_set_end_widget(GTK_CENTER_BOX(root), right);
    gtk_window_set_child(win, root);

    ns->bar_win = win;
    if (!sb) {
        on_net_speed_tick(ns);
        ns->net_speed_timer_id = g_timeout_add_seconds(1, on_net_speed_tick, ns);
    }
    const ClockFormatConfig &init_cfg = cached_clock_cfg(true);
    on_clock_tick(ns);
    ns->clock_timer_id = g_timeout_add_seconds(init_cfg.show_seconds ? 1 : 5, on_clock_tick, ns);
    gtk_window_present(win);
}

void sync_clock_state(NativeShellState *ns) {
    if (!ns || !ns->bar_clock_lbl) return;
    const ClockFormatConfig &cfg = cached_clock_cfg(true);
    on_clock_tick(ns);
    if (ns->clock_timer_id) {
        g_source_remove(ns->clock_timer_id);
        ns->clock_timer_id = 0;
    }
    ns->clock_timer_id = g_timeout_add_seconds(cfg.show_seconds ? 1 : 5, on_clock_tick, ns);
}

}  // namespace shell_internal

void native_shell_sync_clock(AppState *state) {
    if (!state || !state->native) return;
    NativeShellState *ns = state->native;
    if (g_main_context_is_owner(g_main_context_default())) {
        shell_internal::sync_clock_state(ns);
        return;
    }
    struct ClockSyncIdle {
        std::shared_ptr<std::atomic<bool>> alive;
        NativeShellState *ns = nullptr;
    };
    auto *ctx = new ClockSyncIdle{ns->alive, ns};
    g_idle_add(+[](gpointer d) -> gboolean {
        std::unique_ptr<ClockSyncIdle> c(static_cast<ClockSyncIdle *>(d));
        if (c->alive && c->alive->load() && c->ns) {
            shell_internal::sync_clock_state(c->ns);
        }
        return G_SOURCE_REMOVE;
    }, ctx);
}
