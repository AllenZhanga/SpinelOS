#include "shell/agent_island.hpp"
#include "shell/sandbox_pip.hpp"
#include "shell_internal.hpp"

#include "ai/agent_bus.hpp"
#include "ai/agent_perms.hpp"
#include "ai/agent_tracker.hpp"
#include "ai/os_atomics.hpp"
#include "ai/surface_spec.hpp"
#include "ai/task_inbox.hpp"
#include "common.hpp"
#include "sandbox_manager.hpp"
#include "system_control.hpp"
#include "window_tracker.hpp"

#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace fs = std::filesystem;

namespace shell_internal {

namespace {

std::atomic<NativeShellState *> g_island_ns{nullptr};

std::string island_conf_path() {
    const char *xdg = std::getenv("XDG_CONFIG_HOME");
    std::string base = (xdg && *xdg) ? std::string(xdg) : (home_dir() + "/.config");
    return base + "/spinelos/island.conf";
}

bool load_companion_always_visible() {
    std::ifstream in(island_conf_path());
    if (!in.is_open()) return true;
    std::ostringstream ss;
    ss << in.rdbuf();
    if (ss.str().find("companion_idle=false") != std::string::npos) return false;
    return true;
}

void save_companion_always_visible(bool on) {
    std::string p = island_conf_path();
    std::error_code ec;
    fs::create_directories(fs::path(p).parent_path(), ec);
    write_text_file(p, std::string("companion_idle=") + (on ? "true\n" : "false\n"));
}

int64_t monotonic_ms() {
    return g_get_monotonic_time() / 1000;
}

void draw_cairo_pill_eye(cairo_t *cr, double cx, double cy, double w, double h, double r) {
    double x = cx - w * 0.5;
    double y = cy - h * 0.5;
    double rad = std::min({r, w * 0.5, h * 0.5});
    cairo_new_sub_path(cr);
    cairo_arc(cr, x + w - rad, y + rad, rad, -M_PI_2, 0.0);
    cairo_arc(cr, x + w - rad, y + h - rad, rad, 0.0, M_PI_2);
    cairo_arc(cr, x + rad, y + h - rad, rad, M_PI_2, M_PI);
    cairo_arc(cr, x + rad, y + rad, rad, M_PI, 1.5 * M_PI);
    cairo_close_path(cr);
    cairo_fill(cr);
}

void ensure_island_anim_timer(NativeShellState *ns, bool visible);

void show_island_toast(NativeShellState *ns, const std::string &msg, guint duration_ms = 3800) {
    if (!ns || msg.empty()) return;
    ns->ai_toast_text = msg;
    if (ns->ai_toast_timer) {
        g_source_remove(ns->ai_toast_timer);
        ns->ai_toast_timer = 0;
    }
    ns->ai_toast_timer = g_timeout_add(duration_ms, +[](gpointer d) -> gboolean {
        auto *n = static_cast<NativeShellState *>(d);
        if (!n) return G_SOURCE_REMOVE;
        n->ai_toast_timer = 0;
        n->ai_toast_text.clear();
        agent_island_refresh(n);
        return G_SOURCE_REMOVE;
    }, ns);
    agent_island_refresh(ns);
}

enum class IslandTransitionPatch {
    None,
    CelebrateDone,
    MarkError,
    ClearError,
};

void schedule_island_refresh_from_any_thread(const std::string &toast_msg = "",
                                             IslandTransitionPatch patch = IslandTransitionPatch::None,
                                             const std::string &error_summary = "") {
    NativeShellState *ns = g_island_ns.load();
    if (!ns) return;
    struct WakeMsg {
        NativeShellState *ns;
        std::string toast;
        IslandTransitionPatch patch;
        std::string error_summary;
    };
    auto *pkt = new WakeMsg{ns, toast_msg, patch, error_summary};
    g_idle_add(+[](gpointer data) -> gboolean {
        auto *p = static_cast<WakeMsg *>(data);
        if (p->ns && g_island_ns.load() == p->ns) {
            if (p->patch == IslandTransitionPatch::CelebrateDone) {
                p->ns->ai_celebrate_until_ms = monotonic_ms() + 4500;
                p->ns->ai_has_recent_error = false;
            } else if (p->patch == IslandTransitionPatch::MarkError) {
                p->ns->ai_has_recent_error = true;
                p->ns->ai_recent_error_summary = p->error_summary;
            } else if (p->patch == IslandTransitionPatch::ClearError) {
                p->ns->ai_has_recent_error = false;
            }
            if (!p->toast.empty()) {
                show_island_toast(p->ns, p->toast);
            } else {
                agent_island_refresh(p->ns);
            }
        }
        delete p;
        return G_SOURCE_REMOVE;
    }, pkt);
}

void rebuild_ai_popover_contents(NativeShellState *ns,
                                 const std::vector<spinel::ai::AgentSessionInfo> &sessions,
                                 const std::vector<spinel::ai::ApprovalRequestInfo> &approvals,
                                 const std::vector<spinel::ai::PendingSurfaceInfo> &pending_surfaces) {
    if (!ns || !ns->bar_ai_list_box) return;
    while (GtkWidget *c = gtk_widget_get_first_child(ns->bar_ai_list_box)) {
        gtk_box_remove(GTK_BOX(ns->bar_ai_list_box), c);
    }

    bool has_finished = std::any_of(sessions.begin(), sessions.end(), [](const auto &s) {
        return s.status == spinel::ai::AgentSessionStatus::Done ||
               s.status == spinel::ai::AgentSessionStatus::Error;
    });

    // Compact Popover Header Bar: Title + top-right Copy & Settings icon buttons
    {
        GtkWidget *top_hdr = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 4);
        gtk_widget_add_css_class(top_hdr, "spinel-ai-pop-hdr");

        GtkWidget *hdr_lbl = gtk_label_new("AI 活动");
        gtk_widget_add_css_class(hdr_lbl, "spinel-ai-pop-title");
        gtk_widget_set_hexpand(hdr_lbl, TRUE);
        gtk_widget_set_halign(hdr_lbl, GTK_ALIGN_START);
        gtk_box_append(GTK_BOX(top_hdr), hdr_lbl);

        GtkWidget *copy_btn = gtk_button_new_from_icon_name("edit-copy-symbolic");
        gtk_button_set_has_frame(GTK_BUTTON(copy_btn), FALSE);
        gtk_widget_add_css_class(copy_btn, "spinel-ai-hdr-btn");
        gtk_widget_set_tooltip_text(copy_btn, "复制当前工作现场");
        g_signal_connect(copy_btn, "clicked", G_CALLBACK(+[](GtkButton *, gpointer d) {
            auto *n = static_cast<NativeShellState *>(d);
            std::string bundle = spinel::ai::build_work_context_bundle("");
            copy_text_to_clipboard(bundle);
            show_island_toast(n, "✓ 已复制工作现场");
        }), ns);
        gtk_box_append(GTK_BOX(top_hdr), copy_btn);

        GtkWidget *set_btn = gtk_button_new_from_icon_name("emblem-system-symbolic");
        gtk_button_set_has_frame(GTK_BUTTON(set_btn), FALSE);
        gtk_widget_add_css_class(set_btn, "spinel-ai-hdr-btn");
        gtk_widget_set_tooltip_text(set_btn, "权限与设置");
        g_signal_connect(set_btn, "clicked", G_CALLBACK(+[](GtkButton *, gpointer d) {
            auto *n = static_cast<NativeShellState *>(d);
            if (n->bar_ai_popover) gtk_popover_popdown(GTK_POPOVER(n->bar_ai_popover));
            trigger_cmd(n->app_state, "settings:open:perms");
        }), ns);
        gtk_box_append(GTK_BOX(top_hdr), set_btn);

        gtk_box_append(GTK_BOX(ns->bar_ai_list_box), top_hdr);
    }

    // Quick Cyber-Copilot strip: Forge Widget / Parallel Sandbox / Companion Pin
    {
        GtkWidget *strip = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 5);
        gtk_widget_set_margin_bottom(strip, 2);

        GtkWidget *w_btn = gtk_button_new_with_label("✦ 捏微件");
        gtk_widget_add_css_class(w_btn, "spinel-ai-mini-btn");
        g_signal_connect(w_btn, "clicked", G_CALLBACK(+[](GtkButton *, gpointer d) {
            auto *n = static_cast<NativeShellState *>(d);
            if (n->bar_ai_popover) gtk_popover_popdown(GTK_POPOVER(n->bar_ai_popover));
            trigger_cmd(n->app_state, "launcher:open-widget");
        }), ns);

        GtkWidget *sb_btn = gtk_button_new_with_label("🧪 沙箱");
        gtk_widget_add_css_class(sb_btn, "spinel-ai-mini-btn");
        g_signal_connect(sb_btn, "clicked", G_CALLBACK(+[](GtkButton *, gpointer d) {
            auto *n = static_cast<NativeShellState *>(d);
            if (n->bar_ai_popover) gtk_popover_popdown(GTK_POPOVER(n->bar_ai_popover));
            sandbox_pip_sync_action(n, "toggle");
        }), ns);

        GtkWidget *pin_btn = gtk_button_new_with_label(ns->ai_companion_always_visible ? "副驾:常驻" : "副驾:自动");
        gtk_widget_add_css_class(pin_btn, "spinel-ai-mini-btn");
        if (ns->ai_companion_always_visible) gtk_widget_add_css_class(pin_btn, "is-primary");
        gtk_widget_set_hexpand(pin_btn, TRUE);
        gtk_widget_set_halign(pin_btn, GTK_ALIGN_END);
        g_signal_connect(pin_btn, "clicked", G_CALLBACK(+[](GtkButton *, gpointer d) {
            auto *n = static_cast<NativeShellState *>(d);
            if (!n) return;
            n->ai_companion_always_visible = !n->ai_companion_always_visible;
            save_companion_always_visible(n->ai_companion_always_visible);
            agent_island_refresh(n);
        }), ns);

        gtk_box_append(GTK_BOX(strip), w_btn);
        gtk_box_append(GTK_BOX(strip), sb_btn);
        gtk_box_append(GTK_BOX(strip), pin_btn);
        gtk_box_append(GTK_BOX(ns->bar_ai_list_box), strip);
    }

    // Contextual error-rescue card when an agent/build fails
    if (ns->ai_has_recent_error) {
        GtkWidget *err_card = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
        gtk_widget_add_css_class(err_card, "spinel-ai-apr-card");

        std::string msg = ns->ai_recent_error_summary.empty()
            ? "检测到后台任务异常，是否进平行沙箱排查？"
            : ("异常排查建议: " + ns->ai_recent_error_summary);
        GtkWidget *elbl = gtk_label_new(msg.c_str());
        gtk_widget_add_css_class(elbl, "spinel-ai-item-title");
        gtk_widget_set_halign(elbl, GTK_ALIGN_START);
        gtk_label_set_wrap(GTK_LABEL(elbl), TRUE);
        gtk_label_set_max_width_chars(GTK_LABEL(elbl), 34);
        gtk_box_append(GTK_BOX(err_card), elbl);

        GtkWidget *erow = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
        GtkWidget *sb_fix = gtk_button_new_with_label("进平行沙箱排查");
        gtk_widget_add_css_class(sb_fix, "spinel-ai-mini-btn");
        gtk_widget_add_css_class(sb_fix, "is-primary");
        g_signal_connect(sb_fix, "clicked", G_CALLBACK(+[](GtkButton *, gpointer d) {
            auto *n = static_cast<NativeShellState *>(d);
            if (!n) return;
            n->ai_has_recent_error = false;
            if (n->bar_ai_popover) gtk_popover_popdown(GTK_POPOVER(n->bar_ai_popover));
            sandbox_pip_sync_action(n, "show");
        }), ns);

        GtkWidget *doc_btn = gtk_button_new_with_label("系统体检");
        gtk_widget_add_css_class(doc_btn, "spinel-ai-mini-btn");
        g_signal_connect(doc_btn, "clicked", G_CALLBACK(+[](GtkButton *, gpointer d) {
            auto *n = static_cast<NativeShellState *>(d);
            if (!n) return;
            n->ai_has_recent_error = false;
            if (n->bar_ai_popover) gtk_popover_popdown(GTK_POPOVER(n->bar_ai_popover));
            trigger_cmd(n->app_state, "doctor:open");
        }), ns);

        GtkWidget *ign_btn = gtk_button_new_with_label("忽略");
        gtk_widget_add_css_class(ign_btn, "spinel-ai-mini-btn");
        g_signal_connect(ign_btn, "clicked", G_CALLBACK(+[](GtkButton *, gpointer d) {
            auto *n = static_cast<NativeShellState *>(d);
            if (!n) return;
            n->ai_has_recent_error = false;
            agent_island_refresh(n);
        }), ns);

        gtk_box_append(GTK_BOX(erow), sb_fix);
        gtk_box_append(GTK_BOX(erow), doc_btn);
        gtk_box_append(GTK_BOX(erow), ign_btn);
        gtk_box_append(GTK_BOX(err_card), erow);
        gtk_box_append(GTK_BOX(ns->bar_ai_list_box), err_card);
    }

    // Section 1: Pending Approvals (concise plain-language cards)
    if (!approvals.empty()) {
        GtkWidget *ap_head = gtk_label_new("待确认");
        gtk_widget_add_css_class(ap_head, "spinel-ai-sec-title");
        gtk_widget_add_css_class(ap_head, "is-alert");
        gtk_widget_set_halign(ap_head, GTK_ALIGN_START);
        gtk_box_append(GTK_BOX(ns->bar_ai_list_box), ap_head);

        for (const auto &apr : approvals) {
            GtkWidget *card = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
            gtk_widget_add_css_class(card, "spinel-ai-apr-card");

            std::string title_txt = apr.client_id + " · " + (apr.summary.empty() ? apr.capability : apr.summary);
            GtkWidget *t_lbl = gtk_label_new(title_txt.c_str());
            gtk_widget_add_css_class(t_lbl, "spinel-ai-item-title");
            gtk_widget_set_halign(t_lbl, GTK_ALIGN_START);
            gtk_label_set_wrap(GTK_LABEL(t_lbl), TRUE);
            gtk_box_append(GTK_BOX(card), t_lbl);

            GtkWidget *btn_row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
            auto add_dec_btn = [&](const char *lbl, const char *cls, const char *dec) {
                GtkWidget *b = gtk_button_new_with_label(lbl);
                gtk_widget_add_css_class(b, "spinel-ai-mini-btn");
                if (cls) gtk_widget_add_css_class(b, cls);
                g_object_set_data_full(G_OBJECT(b), "apr-id", g_strdup(apr.id.c_str()), g_free);
                g_object_set_data_full(G_OBJECT(b), "apr-dec", g_strdup(dec), g_free);
                g_signal_connect(b, "clicked", G_CALLBACK(+[](GtkButton *btn, gpointer d) {
                    auto *n = static_cast<NativeShellState *>(d);
                    const char *id = static_cast<const char *>(g_object_get_data(G_OBJECT(btn), "apr-id"));
                    const char *decision = static_cast<const char *>(g_object_get_data(G_OBJECT(btn), "apr-dec"));
                    if (!id || !decision) return;
                    if (std::string(decision) == "snapshot_allow") {
                        std::string aid = id;
                        launch_async_task("", [aid]() {
                            std::string out_json, err;
                            if (spinel::ai::create_guarded_snapshot("AI 审批前保护点", out_json, err)) {
                                spinel::ai::resolve_pending_approval(aid, "allow");
                                schedule_island_refresh_from_any_thread("✓ 已建快照并放行");
                            } else {
                                schedule_island_refresh_from_any_thread("⚠ 快照失败，请重试");
                            }
                        });
                    } else {
                        spinel::ai::resolve_pending_approval(id, decision);
                        agent_island_refresh(n);
                    }
                }), ns);
                gtk_box_append(GTK_BOX(btn_row), b);
            };
            add_dec_btn("允许", "is-primary", "allow");
            add_dec_btn("快照放行", nullptr, "snapshot_allow");
            add_dec_btn("沙箱", nullptr, "sandbox");
            add_dec_btn("拒绝", "is-danger", "deny");
            gtk_box_append(GTK_BOX(card), btn_row);
            gtk_box_append(GTK_BOX(ns->bar_ai_list_box), card);
        }
    }

    // Section 1b: Async Ephemeral Surfaces Inbox (non-intrusive pending deliverables/reviews)
    if (!pending_surfaces.empty()) {
        GtkWidget *sf_head = gtk_label_new("待验收界面");
        gtk_widget_add_css_class(sf_head, "spinel-ai-sec-title");
        gtk_widget_add_css_class(sf_head, "is-alert");
        gtk_widget_set_halign(sf_head, GTK_ALIGN_START);
        gtk_box_append(GTK_BOX(ns->bar_ai_list_box), sf_head);

        for (const auto &ps : pending_surfaces) {
            GtkWidget *card = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
            gtk_widget_add_css_class(card, "spinel-ai-apr-card");

            std::string title_txt = (ps.client_id.empty() ? "SpinelOS" : ps.client_id) + " · " + ps.title;
            GtkWidget *t_lbl = gtk_label_new(title_txt.c_str());
            gtk_widget_add_css_class(t_lbl, "spinel-ai-item-title");
            gtk_widget_set_halign(t_lbl, GTK_ALIGN_START);
            gtk_label_set_wrap(GTK_LABEL(t_lbl), TRUE);
            gtk_box_append(GTK_BOX(card), t_lbl);

            if (!ps.subtitle.empty()) {
                GtkWidget *sub_lbl = gtk_label_new(ps.subtitle.c_str());
                gtk_widget_add_css_class(sub_lbl, "spinel-ai-item-sub");
                gtk_widget_set_halign(sub_lbl, GTK_ALIGN_START);
                gtk_label_set_ellipsize(GTK_LABEL(sub_lbl), PANGO_ELLIPSIZE_END);
                gtk_label_set_max_width_chars(GTK_LABEL(sub_lbl), 38);
                gtk_box_append(GTK_BOX(card), sub_lbl);
            }

            GtkWidget *btn_row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
            GtkWidget *open_btn = gtk_button_new_with_label("打开验收");
            gtk_widget_add_css_class(open_btn, "spinel-ai-mini-btn");
            gtk_widget_add_css_class(open_btn, "is-primary");
            g_object_set_data_full(G_OBJECT(open_btn), "surf-id", g_strdup(ps.id.c_str()), g_free);
            g_signal_connect(open_btn, "clicked", G_CALLBACK(+[](GtkButton *btn, gpointer d) {
                auto *n = static_cast<NativeShellState *>(d);
                const char *sid = static_cast<const char *>(g_object_get_data(G_OBJECT(btn), "surf-id"));
                if (!n || !sid) return;
                std::string sid_str(sid);
                if (n->bar_ai_popover) gtk_popover_popdown(GTK_POPOVER(n->bar_ai_popover));
                if (n->app_state) trigger_cmd(n->app_state, "surface:open:" + sid_str);
            }), ns);
            gtk_box_append(GTK_BOX(btn_row), open_btn);

            GtkWidget *dismiss_btn = gtk_button_new_with_label("忽略");
            gtk_widget_add_css_class(dismiss_btn, "spinel-ai-mini-btn");
            gtk_widget_add_css_class(dismiss_btn, "is-danger");
            g_object_set_data_full(G_OBJECT(dismiss_btn), "surf-id", g_strdup(ps.id.c_str()), g_free);
            g_signal_connect(dismiss_btn, "clicked", G_CALLBACK(+[](GtkButton *btn, gpointer d) {
                auto *n = static_cast<NativeShellState *>(d);
                const char *sid = static_cast<const char *>(g_object_get_data(G_OBJECT(btn), "surf-id"));
                if (!n || !sid) return;
                spinel::ai::resolve_pending_surface(sid, "dismiss", true, "{}");
                agent_island_refresh(n);
            }), ns);
            gtk_box_append(GTK_BOX(btn_row), dismiss_btn);

            gtk_box_append(GTK_BOX(card), btn_row);
            gtk_box_append(GTK_BOX(ns->bar_ai_list_box), card);
        }
    }

    // Optional subheader only when both approvals/surfaces & sessions are shown, or finished sessions can be cleared
    if (((!approvals.empty() || !pending_surfaces.empty()) && !sessions.empty()) || has_finished) {
        GtkWidget *sec_head = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
        GtkWidget *sec_lbl = gtk_label_new((!approvals.empty() || !pending_surfaces.empty()) ? "会话" : "最近会话");
        gtk_widget_add_css_class(sec_lbl, "spinel-ai-sec-title");
        gtk_widget_set_hexpand(sec_lbl, TRUE);
        gtk_widget_set_halign(sec_lbl, GTK_ALIGN_START);
        gtk_box_append(GTK_BOX(sec_head), sec_lbl);

        if (has_finished) {
            GtkWidget *clr_btn = gtk_button_new_with_label("清除已结束");
            gtk_widget_add_css_class(clr_btn, "spinel-clip-clr");
            g_signal_connect(clr_btn, "clicked", G_CALLBACK(+[](GtkButton *, gpointer d) {
                auto *n = static_cast<NativeShellState *>(d);
                spinel::ai::clear_agent_session("");
                agent_island_refresh(n);
            }), ns);
            gtk_box_append(GTK_BOX(sec_head), clr_btn);
        }
        gtk_box_append(GTK_BOX(ns->bar_ai_list_box), sec_head);
    }

    if (sessions.empty() && approvals.empty() && pending_surfaces.empty()) {
        GtkWidget *empty = gtk_label_new("暂无活动会话");
        gtk_widget_add_css_class(empty, "spinel-clip-empty");
        gtk_label_set_justify(GTK_LABEL(empty), GTK_JUSTIFY_CENTER);
        gtk_box_append(GTK_BOX(ns->bar_ai_list_box), empty);
    } else if (!sessions.empty()) {
        for (const auto &s : sessions) {
            GtkWidget *btn = gtk_button_new();
            gtk_button_set_has_frame(GTK_BUTTON(btn), FALSE);
            gtk_widget_add_css_class(btn, "spinel-clip-row");
            gtk_widget_add_css_class(btn, "spinel-ai-row");

            GtkWidget *v = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
            GtkWidget *top = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);

            const char *st_glyph = "●";
            const char *st_cls = "st-run";
            if (s.status == spinel::ai::AgentSessionStatus::WaitingUser) {
                st_glyph = "⚠";
                st_cls = "st-wait";
            } else if (s.status == spinel::ai::AgentSessionStatus::Done) {
                st_glyph = "✓";
                st_cls = "st-done";
            } else if (s.status == spinel::ai::AgentSessionStatus::Error) {
                st_glyph = "✕";
                st_cls = "st-err";
            }
            GtkWidget *dot = gtk_label_new(st_glyph);
            gtk_widget_add_css_class(dot, "spinel-ai-dot");
            gtk_widget_add_css_class(dot, st_cls);
            gtk_box_append(GTK_BOX(top), dot);

            std::string title = s.agent;
            if (!s.title.empty() && s.title != s.agent) title += " · " + s.title;
            else if (!s.repo_path.empty()) title += " · " + fs::path(s.repo_path).filename().string();
            GtkWidget *t_lbl = gtk_label_new(title.c_str());
            gtk_widget_add_css_class(t_lbl, "spinel-ai-item-title");
            gtk_widget_set_hexpand(t_lbl, TRUE);
            gtk_widget_set_halign(t_lbl, GTK_ALIGN_START);
            gtk_label_set_ellipsize(GTK_LABEL(t_lbl), PANGO_ELLIPSIZE_END);
            gtk_label_set_max_width_chars(GTK_LABEL(t_lbl), 28);
            gtk_box_append(GTK_BOX(top), t_lbl);

            if (s.in_sandbox) {
                GtkWidget *sb_tag = gtk_label_new("沙箱");
                gtk_widget_add_css_class(sb_tag, "spinel-ai-badge");
                gtk_box_append(GTK_BOX(top), sb_tag);
            } else if (s.win_id > 0) {
                GtkWidget *jmp = gtk_label_new("›");
                gtk_widget_add_css_class(jmp, "spinel-clip-meta");
                gtk_box_append(GTK_BOX(top), jmp);
            }
            gtk_box_append(GTK_BOX(v), top);

            if (!s.summary.empty()) {
                GtkWidget *sum = gtk_label_new(s.summary.c_str());
                gtk_widget_add_css_class(sum, "spinel-ai-item-sub");
                gtk_widget_set_halign(sum, GTK_ALIGN_START);
                gtk_label_set_ellipsize(GTK_LABEL(sum), PANGO_ELLIPSIZE_END);
                gtk_label_set_max_width_chars(GTK_LABEL(sum), 36);
                gtk_box_append(GTK_BOX(v), sum);
            }

            gtk_button_set_child(GTK_BUTTON(btn), v);
            g_object_set_data_full(G_OBJECT(btn), "win-id", g_strdup(std::to_string(s.win_id).c_str()), g_free);
            g_object_set_data(G_OBJECT(btn), "in-sb", GINT_TO_POINTER(s.in_sandbox ? 1 : 0));
            g_signal_connect(btn, "clicked", G_CALLBACK(+[](GtkButton *b, gpointer d) {
                auto *n = static_cast<NativeShellState *>(d);
                if (n->bar_ai_popover) gtk_popover_popdown(GTK_POPOVER(n->bar_ai_popover));
                bool is_sb = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(b), "in-sb")) != 0;
                const char *wid_s = static_cast<const char *>(g_object_get_data(G_OBJECT(b), "win-id"));
                uint64_t wid = wid_s ? static_cast<uint64_t>(std::strtoull(wid_s, nullptr, 10)) : 0;
                if (is_sb) {
                    sandbox_pip_sync_action(n, "show");
                } else if (wid > 0) {
                    activate_tracked_window(wid);
                }
            }), ns);
            gtk_box_append(GTK_BOX(ns->bar_ai_list_box), btn);
        }
    }
}

void draw_island_dot_cb(GtkDrawingArea *, cairo_t *cr, int w, int h, gpointer user_data) {
    auto *ns = static_cast<NativeShellState *>(user_data);
    std::string cls = ns ? ns->ai_state_cls : "idle";
    std::string mood = ns ? ns->ai_mood : "idle";
    double phase = ns ? ns->ai_anim_phase : 0.0;
    bool blinking = ns && (monotonic_ms() < ns->ai_blink_until_ms);
    double cx = w * 0.5;
    double cy = h * 0.5;

    if (cls == "toast") {
        double pulse = 0.22 + 0.16 * std::sin(phase * 2.2);
        cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, pulse);
        cairo_arc(cr, cx, cy, 6.2, 0, 2 * G_PI);
        cairo_fill(cr);
        cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, 0.96);
        cairo_arc(cr, cx, cy, 3.2, 0, 2 * G_PI);
        cairo_fill(cr);
        return;
    }
    if (mood == "gaming") {
        // Ultra-quiet stealth dot during fullscreen / GameMode sessions
        cairo_set_source_rgba(cr, 0.55, 0.90, 0.68, 0.70);
        cairo_arc(cr, cx, cy, 2.8, 0, 2 * G_PI);
        cairo_fill(cr);
        return;
    }
    if (mood == "celebrate") {
        // Happy ^ ^ emerald eyes
        cairo_set_source_rgba(cr, 0.29, 0.87, 0.50, 0.28);
        cairo_arc(cr, cx, cy, 8.5, 0, 2 * G_PI);
        cairo_fill(cr);
        cairo_set_source_rgba(cr, 0.29, 0.87, 0.50, 0.98);
        cairo_set_line_width(cr, 1.9);
        cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
        double bounce = std::sin(phase * 3.0) * 1.1;
        for (double dx : {-4.2, 4.2}) {
            cairo_move_to(cr, cx + dx - 2.3, cy + 1.2 - bounce);
            cairo_curve_to(cr, cx + dx - 0.8, cy - 2.2 - bounce, cx + dx + 0.8, cy - 2.2 - bounce, cx + dx + 2.3, cy + 1.2 - bounce);
            cairo_stroke(cr);
        }
        return;
    }
    if (cls == "alert" || mood == "alert") {
        double pulse = 0.18 + 0.16 * (0.5 + 0.5 * std::sin(phase * 2.8));
        cairo_set_source_rgba(cr, 0.96, 0.62, 0.04, pulse);
        cairo_arc(cr, cx, cy, 8.5, 0, 2 * G_PI);
        cairo_fill(cr);
        cairo_set_source_rgba(cr, 0.98, 0.78, 0.18, 0.98);
        draw_cairo_pill_eye(cr, cx - 4.0, cy + 0.5, 3.2, 5.2, 1.5);
        draw_cairo_pill_eye(cr, cx + 4.0, cy + 0.5, 3.2, 5.2, 1.5);
        return;
    }
    if (cls == "running" || mood == "working") {
        // Lively 3-bar fluid cyber-waveform while Agents work in background
        cairo_set_source_rgba(cr, 0.22, 0.74, 0.97, 0.22);
        cairo_arc(cr, cx, cy, 9.0, 0, 2 * G_PI);
        cairo_fill(cr);
        cairo_set_source_rgba(cr, 0.32, 0.82, 1.0, 0.98);
        for (int i = -1; i <= 1; ++i) {
            double h_bar = 4.2 + 3.8 * (0.5 + 0.5 * std::sin(phase * 3.1 + i * 1.25));
            draw_cairo_pill_eye(cr, cx + i * 4.5, cy, 2.5, h_bar, 1.2);
        }
        return;
    }
    // Companion "idle" or "coding": expressive animated pill eyes with gentle glance & natural blink
    double glance = (mood == "coding") ? (1.1 * std::sin(phase * 0.7)) : (0.65 * std::sin(phase * 0.45));
    double eye_h = blinking ? 1.4 : (mood == "coding" ? 4.8 : 5.6);
    double eye_w = (mood == "coding") ? 3.8 : 3.2;
    if (mood == "coding") {
        cairo_set_source_rgba(cr, 0.34, 0.85, 0.98, 0.96);
    } else {
        cairo_set_source_rgba(cr, 0.62, 0.82, 1.0, 0.94);
    }
    draw_cairo_pill_eye(cr, cx - 4.0 + glance, cy, eye_w, eye_h, 1.5);
    draw_cairo_pill_eye(cr, cx + 4.0 + glance, cy, eye_w, eye_h, 1.5);
}

void ensure_island_anim_timer(NativeShellState *ns, bool visible) {
    if (!ns) return;
    if (ns->ai_anim_timer) {
        g_source_remove(ns->ai_anim_timer);
        ns->ai_anim_timer = 0;
    }
    if (!visible || ns->ai_mood == "gaming") return;
    bool fast = (ns->ai_mood == "working" || ns->ai_mood == "alert" ||
                 ns->ai_mood == "celebrate" || ns->ai_state_cls == "toast");
    guint interval = fast ? 65 : 220;
    ns->ai_anim_timer = g_timeout_add(interval, +[](gpointer d) -> gboolean {
        auto *n = static_cast<NativeShellState *>(d);
        if (!n || !n->bar_ai_dot_da) return G_SOURCE_REMOVE;
        bool is_fast = (n->ai_mood == "working" || n->ai_mood == "alert" ||
                        n->ai_mood == "celebrate" || n->ai_state_cls == "toast");
        n->ai_anim_phase += is_fast ? 0.24 : 0.12;
        if (n->ai_anim_phase > 628.0) n->ai_anim_phase = 0.0;

        int64_t now = monotonic_ms();
        if (n->ai_next_blink_ms == 0) n->ai_next_blink_ms = now + 3400;
        if (now >= n->ai_next_blink_ms) {
            n->ai_blink_until_ms = now + 150;
            n->ai_next_blink_ms = now + 4200 + ((now % 2100));
        }
        if (n->ai_celebrate_until_ms > 0 && now >= n->ai_celebrate_until_ms) {
            n->ai_celebrate_until_ms = 0;
            agent_island_refresh(n);
            return G_SOURCE_CONTINUE;
        }
        if (n->bar_ai_btn && gtk_widget_get_visible(n->bar_ai_btn)) {
            gtk_widget_queue_draw(n->bar_ai_dot_da);
        }
        return G_SOURCE_CONTINUE;
    }, ns);
}

}  // namespace

std::string determine_island_companion_mood(const std::string &state_cls,
                                            const std::string &active_app_id,
                                            const std::string &active_title,
                                            bool gamemode_active,
                                            bool has_error,
                                            bool celebrating) {
    return spinel::ai::determine_island_companion_mood(
        state_cls, active_app_id, active_title, gamemode_active, has_error, celebrating);
}

std::string format_island_pill_summary(const std::vector<spinel::ai::AgentSessionInfo> &sessions,
                                       const std::vector<spinel::ai::ApprovalRequestInfo> &approvals,
                                       const std::string &toast_text,
                                       std::string &out_state_cls) {
    return spinel::ai::format_agent_island_pill_summary(sessions, approvals, toast_text, out_state_cls);
}

GtkWidget *build_agent_island_widget(NativeShellState *ns) {
    GtkWidget *btn = gtk_menu_button_new();
    gtk_menu_button_set_has_frame(GTK_MENU_BUTTON(btn), FALSE);
    gtk_widget_add_css_class(btn, "spinel-ai-pill");
    gtk_widget_set_valign(btn, GTK_ALIGN_CENTER);
    gtk_widget_set_visible(btn, FALSE);
    gtk_widget_set_tooltip_text(btn, "Spinel AI 灵动岛：查看活动 Agent 会话与 Tier 3 权限审批");

    GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    gtk_widget_set_valign(row, GTK_ALIGN_CENTER);

    GtkWidget *dot = gtk_drawing_area_new();
    gtk_widget_set_size_request(dot, 22, 14);
    gtk_widget_set_halign(dot, GTK_ALIGN_CENTER);
    gtk_widget_set_valign(dot, GTK_ALIGN_CENTER);
    gtk_drawing_area_set_draw_func(GTK_DRAWING_AREA(dot), draw_island_dot_cb, ns, nullptr);

    GtkWidget *lbl = gtk_label_new("AI");
    gtk_widget_add_css_class(lbl, "spinel-ai-pill-lbl");
    gtk_label_set_ellipsize(GTK_LABEL(lbl), PANGO_ELLIPSIZE_END);
    gtk_label_set_max_width_chars(GTK_LABEL(lbl), 38);

    gtk_box_append(GTK_BOX(row), dot);
    gtk_box_append(GTK_BOX(row), lbl);
    gtk_menu_button_set_child(GTK_MENU_BUTTON(btn), row);

    GtkWidget *pop = gtk_popover_new();
    gtk_popover_set_has_arrow(GTK_POPOVER(pop), FALSE);
    gtk_widget_add_css_class(pop, "spinel-ctx-popover");
    gtk_widget_add_css_class(pop, "spinel-ai-popover");

    GtkWidget *scroll = gtk_scrolled_window_new();
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroll), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
    gtk_scrolled_window_set_propagate_natural_height(GTK_SCROLLED_WINDOW(scroll), TRUE);
    gtk_scrolled_window_set_max_content_height(GTK_SCROLLED_WINDOW(scroll), 360);
    gtk_widget_set_size_request(scroll, 316, -1);

    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
    gtk_widget_set_margin_top(box, 6);
    gtk_widget_set_margin_bottom(box, 8);
    gtk_widget_set_margin_start(box, 8);
    gtk_widget_set_margin_end(box, 8);
    gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scroll), box);
    gtk_popover_set_child(GTK_POPOVER(pop), scroll);
    gtk_menu_button_set_popover(GTK_MENU_BUTTON(btn), pop);

    g_signal_connect(pop, "show", G_CALLBACK(+[](GtkWidget *, gpointer d) {
        auto *n = static_cast<NativeShellState *>(d);
        native_shell_set_cc_visible(n->app_state, false);
        agent_island_refresh(n);
    }), ns);
    g_signal_connect(pop, "closed", G_CALLBACK(+[](GtkWidget *, gpointer d) {
        agent_island_refresh(static_cast<NativeShellState *>(d));
    }), ns);

    ns->bar_ai_btn = btn;
    ns->bar_ai_dot_da = dot;
    ns->bar_ai_lbl = lbl;
    ns->bar_ai_popover = pop;
    ns->bar_ai_list_box = box;
    return btn;
}

void agent_island_refresh(NativeShellState *ns) {
    if (!ns || !ns->bar_ai_btn || !ns->bar_ai_lbl) return;

    std::vector<spinel::ai::WindowBindingRef> wins;
    for (const auto &w : list_tracked_windows()) {
        wins.push_back({w.id, w.app_id, w.title, w.activated});
    }
    auto sessions = spinel::ai::reconcile_agent_sessions(0, 300, true, wins);
    auto approvals = spinel::ai::list_pending_approvals();
    auto pending_surfaces = spinel::ai::list_pending_surfaces();

    std::string cls;
    std::string text = spinel::ai::format_agent_island_pill_summary(
        sessions, approvals, pending_surfaces, ns->ai_toast_text, cls);
    ns->ai_state_cls = cls;

    std::string active_app, active_title;
    for (const auto &w : wins) {
        if (w.activated) {
            active_app = w.app_id;
            active_title = w.title;
            break;
        }
    }
    bool gm_active = false;
    for (const auto &w : wins) {
        if (w.activated && (w.app_id == "gamescope" || w.app_id.rfind("steam_app_", 0) == 0)) {
            gm_active = true;
            break;
        }
    }
    bool celebrating = (ns->ai_celebrate_until_ms > 0 && monotonic_ms() < ns->ai_celebrate_until_ms);
    if (!celebrating) ns->ai_celebrate_until_ms = 0;

    std::string prev_mood = ns->ai_mood;
    ns->ai_mood = determine_island_companion_mood(
        cls, active_app, active_title, gm_active, ns->ai_has_recent_error, celebrating);

    bool pop_open = (ns->bar_ai_popover && gtk_widget_get_visible(ns->bar_ai_popover));
    bool companion_idle = (cls == "idle" && ns->ai_companion_always_visible);
    bool visible = pop_open || (cls != "idle") || companion_idle;

    bool show_label = !companion_idle || ns->ai_mood == "celebrate" || ns->ai_mood == "alert";
    if (ns->ai_mood == "celebrate" && cls == "idle") text = "已完成";
    else if (ns->ai_has_recent_error && cls == "idle") text = "需排查";
    gtk_widget_set_visible(ns->bar_ai_lbl, show_label);
    if (show_label) gtk_label_set_text(GTK_LABEL(ns->bar_ai_lbl), text.c_str());

    if (ns->ai_mood == "gaming" && cls == "idle") {
        gtk_widget_set_tooltip_text(ns->bar_ai_btn, "Spinel AI 副驾 · 游戏静默模式（点击展开控制）");
    } else {
        gtk_widget_set_tooltip_text(ns->bar_ai_btn, "Spinel AI 灵动岛：点击查看活动会话、捏桌面微件或进入平行沙箱");
    }

    for (const char *c : {"is-running", "is-alert", "is-toast", "is-companion", "is-gaming", "is-celebrate"}) {
        gtk_widget_remove_css_class(ns->bar_ai_btn, c);
    }
    if (cls == "running") gtk_widget_add_css_class(ns->bar_ai_btn, "is-running");
    else if (cls == "alert") gtk_widget_add_css_class(ns->bar_ai_btn, "is-alert");
    else if (cls == "toast") gtk_widget_add_css_class(ns->bar_ai_btn, "is-toast");
    else if (ns->ai_mood == "celebrate") gtk_widget_add_css_class(ns->bar_ai_btn, "is-celebrate");
    else if (ns->ai_mood == "gaming") gtk_widget_add_css_class(ns->bar_ai_btn, "is-gaming");
    else if (companion_idle) gtk_widget_add_css_class(ns->bar_ai_btn, "is-companion");

    gtk_widget_set_visible(ns->bar_ai_btn, visible);
    if (ns->ai_anim_timer == 0 || prev_mood != ns->ai_mood || !visible) {
        ensure_island_anim_timer(ns, visible);
    }
    if (ns->bar_ai_dot_da) gtk_widget_queue_draw(ns->bar_ai_dot_da);

    if (pop_open) {
        rebuild_ai_popover_contents(ns, sessions, approvals, pending_surfaces);
    }
}

void init_agent_island(NativeShellState *ns) {
    if (!ns || !ns->bar_ai_btn) return;
    g_island_ns.store(ns);
    ns->ai_companion_always_visible = load_companion_always_visible();

    std::error_code ec;
    std::string rt_dir = spinel::ai::agent_sessions_runtime_dir();
    fs::create_directories(rt_dir, ec);

    GFile *dir_gf = g_file_new_for_path(rt_dir.c_str());
    ns->ai_dir_monitor = g_file_monitor_directory(dir_gf, G_FILE_MONITOR_NONE, nullptr, nullptr);
    g_object_unref(dir_gf);
    if (ns->ai_dir_monitor) {
        g_signal_connect(ns->ai_dir_monitor, "changed",
                         G_CALLBACK(+[](GFileMonitor *, GFile *, GFile *, GFileMonitorEvent, gpointer) {
                             schedule_island_refresh_from_any_thread();
                         }),
                         nullptr);
    }

    spinel::ai::set_agent_transition_callback([](const spinel::ai::AgentTransitionEvent &ev) {
        spinel::ai::sync_task_with_agent_transition(ev);
        std::string toast;
        IslandTransitionPatch patch = IslandTransitionPatch::None;
        std::string err_summary;
        if (ev.new_status == spinel::ai::AgentSessionStatus::Done) {
            patch = IslandTransitionPatch::CelebrateDone;
            toast = "✓ " + ev.session.agent + " · " +
                    (ev.session.summary.empty() ? "任务已完成" : ev.session.summary);
        } else if (ev.new_status == spinel::ai::AgentSessionStatus::Error) {
            std::string sum = ev.session.summary.empty() ? "执行异常" : ev.session.summary;
            patch = IslandTransitionPatch::MarkError;
            err_summary = ev.session.agent + " · " + sum;
            toast = "✕ " + ev.session.agent + " · " + sum;
        } else if (ev.new_status == spinel::ai::AgentSessionStatus::WaitingUser) {
            toast = "⚠ " + ev.session.agent + " 等待确认";
        } else if (ev.new_status == spinel::ai::AgentSessionStatus::Running) {
            patch = IslandTransitionPatch::ClearError;
        }
        schedule_island_refresh_from_any_thread(toast, patch, err_summary);
    });

    spinel::ai::set_approval_changed_callback([]() {
        auto pend = spinel::ai::list_pending_approvals();
        std::string toast;
        if (!pend.empty()) {
            toast = "⚠ 审批请求: " + pend.front().client_id + " · " + pend.front().summary;
        }
        schedule_island_refresh_from_any_thread(toast);
    });

    spinel::ai::set_surfaces_changed_callback([]() {
        schedule_island_refresh_from_any_thread();
    });

    spinel::ai::set_surface_present_hook([](const std::string &surface_id,
                                             const std::string &title,
                                             const std::string &client_id) {
        spinel::ai::PendingSurfaceInfo info;
        bool has_info = spinel::ai::get_pending_surface_info(surface_id, info);
        bool is_async = has_info && info.is_async;
        if (!is_async) {
            std::string *sid_ptr = new std::string(surface_id);
            g_idle_add(+[](gpointer data) -> gboolean {
                std::unique_ptr<std::string> sid(static_cast<std::string *>(data));
                NativeShellState *cur = g_island_ns.load();
                if (cur && cur->app_state && sid && !sid->empty()) {
                    trigger_cmd(cur->app_state, "surface:open:" + *sid);
                }
                return G_SOURCE_REMOVE;
            }, sid_ptr);
        }
        std::string src = client_id.empty() ? "SpinelOS" : client_id;
        schedule_island_refresh_from_any_thread("✦ " + src + " · " + title + (is_async ? "（待验收）" : ""));
    });

    ns->ai_refresh_timer = g_timeout_add(2500, +[](gpointer d) -> gboolean {
        auto *n = static_cast<NativeShellState *>(d);
        if (!n) return G_SOURCE_REMOVE;
        agent_island_refresh(n);
        return G_SOURCE_CONTINUE;
    }, ns);

    agent_island_refresh(ns);
}

void shutdown_agent_island(NativeShellState *ns) {
    g_island_ns.store(nullptr);
    spinel::ai::set_agent_transition_callback(nullptr);
    spinel::ai::set_approval_changed_callback(nullptr);
    spinel::ai::set_surfaces_changed_callback(nullptr);
    spinel::ai::set_surface_present_hook(nullptr);
    if (!ns) return;
    if (ns->ai_anim_timer) {
        g_source_remove(ns->ai_anim_timer);
        ns->ai_anim_timer = 0;
    }
    if (ns->ai_refresh_timer) {
        g_source_remove(ns->ai_refresh_timer);
        ns->ai_refresh_timer = 0;
    }
    if (ns->ai_toast_timer) {
        g_source_remove(ns->ai_toast_timer);
        ns->ai_toast_timer = 0;
    }
    if (ns->ai_dir_monitor) {
        g_file_monitor_cancel(ns->ai_dir_monitor);
        g_object_unref(ns->ai_dir_monitor);
        ns->ai_dir_monitor = nullptr;
    }
}

std::string agent_island_css(const NativeShellState *ns) {
    ThemeSpec t = ns ? ns->theme : get_active_theme();
    bool is_light = t.is_light;
    const char *pill_bg = is_light ? "rgba(15, 23, 42, 0.08)" : "rgba(255, 255, 255, 0.11)";
    const char *card_bg = is_light ? "rgba(15, 23, 42, 0.04)" : "rgba(255, 255, 255, 0.06)";
    const char *sub_fg = is_light ? "rgba(15, 23, 42, 0.62)" : "rgba(255, 255, 255, 0.66)";
    const char *apr_bg = is_light ? "rgba(245, 158, 11, 0.14)" : "rgba(245, 158, 11, 0.18)";
    const char *apr_bd = is_light ? "rgba(217, 119, 6, 0.45)" : "rgba(251, 191, 36, 0.45)";

    return
        ".spinel-ai-pill > button {\n"
        "  background-color: rgba(15, 20, 32, 0.90);\n"
        "  background-image: none;\n"
        "  border: 1px solid rgba(255, 255, 255, 0.16);\n"
        "  border-radius: 999px;\n"
        "  box-shadow: 0 2px 10px rgba(0, 0, 0, 0.22);\n"
        "  padding: 1px 12px 1px 9px;\n"
        "  min-height: 22px;\n"
        "  min-width: 56px;\n"
        "  margin: 0;\n"
        "  transition: all 220ms cubic-bezier(0.22, 1, 0.36, 1);\n"
        "}\n"
        ".spinel-ai-pill > button:hover {\n"
        "  background-color: rgba(24, 32, 50, 0.96);\n"
        "  border-color: rgba(255, 255, 255, 0.28);\n"
        "}\n"
        ".spinel-ai-pill.is-running > button {\n"
        "  background-color: rgba(12, 24, 42, 0.94);\n"
        "  border-color: rgba(56, 189, 248, 0.58);\n"
        "  box-shadow: 0 2px 12px rgba(56, 189, 248, 0.24);\n"
        "  padding: 1px 14px 1px 10px;\n"
        "}\n"
        ".spinel-ai-pill.is-alert > button {\n"
        "  background-color: rgba(34, 22, 8, 0.95);\n"
        "  border-color: rgba(245, 158, 11, 0.78);\n"
        "  box-shadow: 0 2px 12px rgba(245, 158, 11, 0.28);\n"
        "  padding: 1px 14px 1px 10px;\n"
        "}\n"
        ".spinel-ai-pill.is-toast > button {\n"
        "  background-color: " + t.cc_accent + ";\n"
        "  border-color: rgba(255, 255, 255, 0.34);\n"
        "  box-shadow: 0 3px 14px rgba(37, 99, 235, 0.38);\n"
        "  padding: 1px 16px 1px 11px;\n"
        "}\n"
        ".spinel-ai-pill.is-companion > button {\n"
        "  background-color: rgba(15, 20, 32, 0.82);\n"
        "  border-color: rgba(96, 165, 250, 0.30);\n"
        "  padding: 1px 8px;\n"
        "  min-width: 34px;\n"
        "}\n"
        ".spinel-ai-pill.is-celebrate > button {\n"
        "  background-color: rgba(12, 34, 24, 0.94);\n"
        "  border-color: rgba(74, 222, 128, 0.65);\n"
        "  box-shadow: 0 2px 12px rgba(74, 222, 128, 0.28);\n"
        "  padding: 1px 12px 1px 9px;\n"
        "}\n"
        ".spinel-ai-pill.is-gaming > button {\n"
        "  background-color: rgba(15, 20, 32, 0.45);\n"
        "  border-color: rgba(255, 255, 255, 0.10);\n"
        "  box-shadow: none;\n"
        "  padding: 1px 6px;\n"
        "  min-width: 24px;\n"
        "}\n"
        ".spinel-ai-pill-lbl { font-size: 11.5px; font-weight: 600; color: #f8fafc; letter-spacing: 0.01em; }\n"
        ".spinel-ai-pop-hdr { padding: 2px 2px 4px 4px; }\n"
        ".spinel-ai-pop-title { font-size: 13px; font-weight: 700; color: " + t.bar_fg + "; }\n"
        ".spinel-ai-hdr-btn {\n"
        "  background: transparent;\n"
        "  background-image: none;\n"
        "  border: none;\n"
        "  box-shadow: none;\n"
        "  border-radius: 8px;\n"
        "  min-width: 26px;\n"
        "  min-height: 26px;\n"
        "  padding: 4px;\n"
        "  color: " + std::string(sub_fg) + ";\n"
        "}\n"
        ".spinel-ai-hdr-btn:hover { background-color: " + std::string(pill_bg) + "; color: " + t.bar_fg + "; }\n"
        ".spinel-ai-sec-title { font-size: 11.5px; font-weight: 700; color: " + std::string(sub_fg) + "; padding: 4px 4px 2px 4px; }\n"
        ".spinel-ai-sec-title.is-alert { color: #f59e0b; }\n"
        ".spinel-ai-item-title { font-size: 12.5px; font-weight: 600; color: " + t.bar_fg + "; }\n"
        ".spinel-ai-item-sub { font-size: 11.5px; color: " + std::string(sub_fg) + "; }\n"
        ".spinel-ai-dot { font-size: 11px; min-width: 14px; }\n"
        ".spinel-ai-dot.st-run { color: #38bdf8; }\n"
        ".spinel-ai-dot.st-wait { color: #f59e0b; }\n"
        ".spinel-ai-dot.st-done { color: #22c55e; }\n"
        ".spinel-ai-dot.st-err { color: #ef4444; }\n"
        ".spinel-ai-badge {\n"
        "  font-size: 10px; font-weight: 600; padding: 1px 7px; border-radius: 999px;\n"
        "  background-color: " + std::string(pill_bg) + "; color: " + t.bar_fg + ";\n"
        "}\n"
        ".spinel-ai-apr-card {\n"
        "  background-color: " + std::string(apr_bg) + ";\n"
        "  border: 1px solid " + std::string(apr_bd) + ";\n"
        "  border-radius: 10px;\n"
        "  padding: 10px 12px;\n"
        "  margin: 2px 0;\n"
        "}\n"
        ".spinel-ai-row { border-radius: 10px; padding: 7px 9px; }\n"
        ".spinel-ai-mini-btn {\n"
        "  background-color: " + std::string(pill_bg) + ";\n"
        "  background-image: none;\n"
        "  border: 1px solid " + t.bar_border + ";\n"
        "  box-shadow: none;\n"
        "  border-radius: 8px;\n"
        "  padding: 4px 10px;\n"
        "  min-height: 26px;\n"
        "  font-size: 11.5px;\n"
        "  font-weight: 600;\n"
        "  color: " + t.bar_fg + ";\n"
        "}\n"
        ".spinel-ai-mini-btn:hover { background-color: " + std::string(card_bg) + "; }\n"
        ".spinel-ai-mini-btn.is-primary { background-color: " + t.cc_accent + "; border-color: " + t.cc_accent + "; color: #ffffff; }\n"
        ".spinel-ai-mini-btn.is-danger { color: #ef4444; }\n";
}

}  // namespace shell_internal
