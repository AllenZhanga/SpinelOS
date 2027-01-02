#include "shell/clipboard_overlay.hpp"
#include "common.hpp"
#include "system_control.hpp"

#include <gtk4-layer-shell.h>

#include <algorithm>
#include <ctime>
#include <filesystem>
#include <string>
#include <vector>

namespace fs = std::filesystem;

namespace shell_internal {
namespace {

std::string format_clip_age(long long ts) {
    if (ts <= 0) return "";
    long long now = static_cast<long long>(std::time(nullptr));
    long long diff = std::max(0LL, now - ts);
    if (diff < 60) return "刚刚";
    if (diff < 3600) return std::to_string(diff / 60) + " 分钟前";
    if (diff < 86400) return std::to_string(diff / 3600) + " 小时前";
    return std::to_string(diff / 86400) + " 天前";
}

std::string single_line_preview(const std::string &s, size_t max_chars = 120) {
    std::string out;
    out.reserve(std::min(s.size(), max_chars + 4));
    bool prev_ws = false;
    for (unsigned char c : s) {
        if (c == '\r' || c == '\n' || c == '\t' || c == ' ') {
            if (!prev_ws && !out.empty()) out.push_back(' ');
            prev_ws = true;
        } else {
            out.push_back(static_cast<char>(c));
            prev_ws = false;
        }
        if (out.size() >= max_chars) break;
    }
    return trim_copy(out);
}

int count_clip_rows(GtkListBox *list) {
    int n = 0;
    for (GtkWidget *c = gtk_widget_get_first_child(GTK_WIDGET(list)); c; c = gtk_widget_get_next_sibling(c)) ++n;
    return n;
}

void scroll_clip_row_into_view(NativeShellState *ns, GtkListBoxRow *row) {
    if (!ns || !ns->clip_overlay_scroll || !ns->clip_overlay_list || !row) return;
    GtkAdjustment *vadj = gtk_scrolled_window_get_vadjustment(GTK_SCROLLED_WINDOW(ns->clip_overlay_scroll));
    if (!vadj) return;
    graphene_rect_t bounds{};
    double top = 0.0, bot = 0.0;
    if (gtk_widget_compute_bounds(GTK_WIDGET(row), ns->clip_overlay_list, &bounds) && bounds.size.height > 1.0f) {
        top = bounds.origin.y;
        bot = top + bounds.size.height;
    } else {
        int idx = std::max(0, gtk_list_box_row_get_index(row));
        top = idx * 54.0;
        bot = top + 54.0;
    }
    double val = gtk_adjustment_get_value(vadj);
    double page = gtk_adjustment_get_page_size(vadj);
    double max_v = std::max(0.0, gtk_adjustment_get_upper(vadj) - page);
    if (page <= 1.0) return;
    if (top < val) gtk_adjustment_set_value(vadj, std::clamp(top - 4.0, 0.0, max_v));
    else if (bot > val + page) gtk_adjustment_set_value(vadj, std::clamp(bot + 4.0 - page, 0.0, max_v));
}

void populate_clipboard_overlay(NativeShellState *ns) {
    if (!ns || !ns->clip_overlay_list) return;
    while (GtkWidget *c = gtk_widget_get_first_child(ns->clip_overlay_list)) {
        gtk_list_box_remove(GTK_LIST_BOX(ns->clip_overlay_list), c);
    }

    std::string q = to_lower_copy(trim_copy(
        ns->clip_overlay_entry ? gtk_editable_get_text(GTK_EDITABLE(ns->clip_overlay_entry)) : ""));
    auto items = load_clipboard_history();

    int shown = 0;
    for (const auto &it : items) {
        if (ns->clip_overlay_filter == "pinned" && !it.pinned) continue;
        if (ns->clip_overlay_filter == "image" && it.kind != "image") continue;
        if (!q.empty()) {
            std::string hay = to_lower_copy(it.text);
            if (hay.find(q) == std::string::npos) continue;
        }

        GtkWidget *row_box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
        gtk_widget_set_margin_top(row_box, 4);
        gtk_widget_set_margin_bottom(row_box, 4);
        gtk_widget_set_margin_start(row_box, 6);
        gtk_widget_set_margin_end(row_box, 4);

        if (it.kind == "image" && !it.image_path.empty()) {
            GtkWidget *pic = gtk_picture_new_for_filename(it.image_path.c_str());
            gtk_picture_set_content_fit(GTK_PICTURE(pic), GTK_CONTENT_FIT_COVER);
            gtk_widget_set_size_request(pic, 60, 42);
            gtk_widget_add_css_class(pic, "spinel-clip-thumb");
            gtk_box_append(GTK_BOX(row_box), pic);
        }

        GtkWidget *col = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
        gtk_widget_set_hexpand(col, TRUE);
        gtk_widget_set_valign(col, GTK_ALIGN_CENTER);

        std::string preview = (it.kind == "image") ? it.text : single_line_preview(it.text, 140);
        if (it.pinned) preview = "📌 " + preview;
        GtkWidget *lbl = gtk_label_new(preview.c_str());
        gtk_widget_add_css_class(lbl, "spinel-launcher-title");
        gtk_widget_set_halign(lbl, GTK_ALIGN_START);
        gtk_label_set_ellipsize(GTK_LABEL(lbl), PANGO_ELLIPSIZE_END);
        gtk_label_set_max_width_chars(GTK_LABEL(lbl), 52);

        std::string meta = (it.kind == "image" ? "图片 PNG" : (std::to_string(it.text.size()) + " 字节")) +
                           " · " + format_clip_age(it.ts);
        GtkWidget *sub = gtk_label_new(meta.c_str());
        gtk_widget_add_css_class(sub, "spinel-launcher-sub");
        gtk_widget_set_halign(sub, GTK_ALIGN_START);

        gtk_box_append(GTK_BOX(col), lbl);
        gtk_box_append(GTK_BOX(col), sub);
        gtk_box_append(GTK_BOX(row_box), col);

        GtkWidget *pin_btn = gtk_button_new_with_label(it.pinned ? "取消置顶" : "置顶");
        gtk_widget_add_css_class(pin_btn, "spinel-ai-mini-btn");
        if (it.pinned) gtk_widget_add_css_class(pin_btn, "is-primary");
        gtk_widget_set_valign(pin_btn, GTK_ALIGN_CENTER);
        g_object_set_data_full(G_OBJECT(pin_btn), "clip-id", g_strdup(it.id.c_str()), g_free);
        g_signal_connect(pin_btn, "clicked", G_CALLBACK(+[](GtkButton *b, gpointer d) {
            auto *n = static_cast<NativeShellState *>(d);
            const char *cid = static_cast<const char *>(g_object_get_data(G_OBJECT(b), "clip-id"));
            if (cid && toggle_pin_clipboard_item(cid)) populate_clipboard_overlay(n);
        }), ns);

        GtkWidget *del_btn = gtk_button_new_with_label("×");
        gtk_widget_add_css_class(del_btn, "spinel-ai-mini-btn");
        gtk_widget_set_valign(del_btn, GTK_ALIGN_CENTER);
        gtk_widget_set_tooltip_text(del_btn, "删除此条记录");
        g_object_set_data_full(G_OBJECT(del_btn), "clip-id", g_strdup(it.id.c_str()), g_free);
        g_signal_connect(del_btn, "clicked", G_CALLBACK(+[](GtkButton *b, gpointer d) {
            auto *n = static_cast<NativeShellState *>(d);
            const char *cid = static_cast<const char *>(g_object_get_data(G_OBJECT(b), "clip-id"));
            if (cid && delete_clipboard_item(cid)) populate_clipboard_overlay(n);
        }), ns);

        gtk_box_append(GTK_BOX(row_box), pin_btn);
        gtk_box_append(GTK_BOX(row_box), del_btn);

        GtkWidget *row = gtk_list_box_row_new();
        gtk_list_box_row_set_child(GTK_LIST_BOX_ROW(row), row_box);
        g_object_set_data_full(G_OBJECT(row), "clip-id", g_strdup(it.id.c_str()), g_free);
        gtk_list_box_append(GTK_LIST_BOX(ns->clip_overlay_list), row);
        ++shown;
    }

    if (shown == 0) {
        GtkWidget *empty = gtk_label_new(q.empty() ? "暂无剪贴板记录（复制文字或截图后自动收录）" : "没有匹配的剪贴板记录");
        gtk_widget_add_css_class(empty, "spinel-clip-empty");
        gtk_widget_set_margin_top(empty, 24);
        gtk_widget_set_margin_bottom(empty, 24);
        GtkWidget *row = gtk_list_box_row_new();
        gtk_list_box_row_set_selectable(GTK_LIST_BOX_ROW(row), FALSE);
        gtk_list_box_row_set_activatable(GTK_LIST_BOX_ROW(row), FALSE);
        gtk_list_box_row_set_child(GTK_LIST_BOX_ROW(row), empty);
        gtk_list_box_append(GTK_LIST_BOX(ns->clip_overlay_list), row);
    } else if (GtkListBoxRow *first = gtk_list_box_get_row_at_index(GTK_LIST_BOX(ns->clip_overlay_list), 0)) {
        gtk_list_box_select_row(GTK_LIST_BOX(ns->clip_overlay_list), first);
    }
}

void activate_selected_clip_row(NativeShellState *ns, GtkListBoxRow *row = nullptr) {
    if (!ns || !ns->clip_overlay_list) return;
    if (!row) row = gtk_list_box_get_selected_row(GTK_LIST_BOX(ns->clip_overlay_list));
    if (!row) return;
    const char *cid = static_cast<const char *>(g_object_get_data(G_OBJECT(row), "clip-id"));
    if (!cid || !*cid) return;
    std::string id_copy(cid);
    set_clipboard_overlay_visible(ns, false);
    copy_clipboard_item_by_id(id_copy);
}

void update_filter_buttons(NativeShellState *ns) {
    if (!ns) return;
    for (int i = 0; i < 3; ++i) {
        if (!ns->clip_filter_btns[i]) continue;
        const char *tag = (i == 0) ? "all" : (i == 1 ? "pinned" : "image");
        if (ns->clip_overlay_filter == tag) gtk_widget_add_css_class(ns->clip_filter_btns[i], "is-primary");
        else gtk_widget_remove_css_class(ns->clip_filter_btns[i], "is-primary");
    }
}

}  // namespace

void set_clipboard_overlay_visible(NativeShellState *ns, bool visible) {
    if (!ns || !ns->clip_overlay_win) return;
    ns->clip_overlay_was_active = false;
    if (ns->clip_overlay_backdrop) {
        gtk_widget_set_visible(GTK_WIDGET(ns->clip_overlay_backdrop), visible ? TRUE : FALSE);
        if (visible) gtk_window_present(ns->clip_overlay_backdrop);
    }
    if (visible) {
        ns->clip_overlay_filter = "all";
        update_filter_buttons(ns);
        gtk_editable_set_text(GTK_EDITABLE(ns->clip_overlay_entry), "");
        populate_clipboard_overlay(ns);
        gtk_layer_set_keyboard_mode(ns->clip_overlay_win, GTK_LAYER_SHELL_KEYBOARD_MODE_EXCLUSIVE);
        gtk_widget_set_visible(GTK_WIDGET(ns->clip_overlay_win), TRUE);
        gtk_window_present(ns->clip_overlay_win);
        gtk_widget_grab_focus(ns->clip_overlay_entry);
    } else {
        gtk_layer_set_keyboard_mode(ns->clip_overlay_win, GTK_LAYER_SHELL_KEYBOARD_MODE_NONE);
        gtk_widget_set_visible(GTK_WIDGET(ns->clip_overlay_win), FALSE);
    }
}

void build_clipboard_overlay(GtkApplication *app, NativeShellState *ns) {
    GtkWindow *backdrop = GTK_WINDOW(gtk_application_window_new(app));
    gtk_window_set_title(backdrop, "SpinelClipboardBackdrop");
    gtk_window_set_decorated(backdrop, FALSE);
    gtk_widget_add_css_class(GTK_WIDGET(backdrop), "spinel-transparent");
    gtk_layer_init_for_window(backdrop);
    gtk_layer_set_namespace(backdrop, "spinel-clipboard-backdrop");
    gtk_layer_set_layer(backdrop, GTK_LAYER_SHELL_LAYER_OVERLAY);
    gtk_layer_set_anchor(backdrop, GTK_LAYER_SHELL_EDGE_TOP, TRUE);
    gtk_layer_set_anchor(backdrop, GTK_LAYER_SHELL_EDGE_BOTTOM, TRUE);
    gtk_layer_set_anchor(backdrop, GTK_LAYER_SHELL_EDGE_LEFT, TRUE);
    gtk_layer_set_anchor(backdrop, GTK_LAYER_SHELL_EDGE_RIGHT, TRUE);
    gtk_layer_set_exclusive_zone(backdrop, -1);
    gtk_layer_set_keyboard_mode(backdrop, GTK_LAYER_SHELL_KEYBOARD_MODE_NONE);
    GtkWidget *bg = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_widget_set_hexpand(bg, TRUE);
    gtk_widget_set_vexpand(bg, TRUE);
    GtkGesture *bclick = gtk_gesture_click_new();
    gtk_gesture_single_set_button(GTK_GESTURE_SINGLE(bclick), 0);
    g_signal_connect(bclick, "pressed", G_CALLBACK(+[](GtkGestureClick *, int, double, double, gpointer d) {
        set_clipboard_overlay_visible(static_cast<NativeShellState *>(d), false);
    }), ns);
    gtk_widget_add_controller(bg, GTK_EVENT_CONTROLLER(bclick));
    gtk_window_set_child(backdrop, bg);
    gtk_widget_set_visible(GTK_WIDGET(backdrop), FALSE);
    ns->clip_overlay_backdrop = backdrop;

    GtkWindow *win = GTK_WINDOW(gtk_application_window_new(app));
    gtk_window_set_title(win, "SpinelClipboard");
    gtk_window_set_decorated(win, FALSE);
    gtk_widget_add_css_class(GTK_WIDGET(win), "spinel-transparent");
    gtk_layer_init_for_window(win);
    gtk_layer_set_namespace(win, "spinel-clipboard");
    gtk_layer_set_layer(win, GTK_LAYER_SHELL_LAYER_OVERLAY);
    gtk_layer_set_anchor(win, GTK_LAYER_SHELL_EDGE_TOP, TRUE);
    gtk_layer_set_margin(win, GTK_LAYER_SHELL_EDGE_TOP, 130);
    gtk_layer_set_keyboard_mode(win, GTK_LAYER_SHELL_KEYBOARD_MODE_NONE);
    gtk_widget_set_visible(GTK_WIDGET(win), FALSE);

    GtkWidget *panel = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_widget_add_css_class(panel, "spinel-launcher-panel");
    gtk_widget_set_size_request(panel, 620, -1);
    gtk_widget_set_margin_top(panel, 28);
    gtk_widget_set_margin_bottom(panel, 48);
    gtk_widget_set_margin_start(panel, 36);
    gtk_widget_set_margin_end(panel, 36);

    GtkWidget *search_row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
    gtk_widget_add_css_class(search_row, "spinel-launcher-search");
    GtkWidget *entry = gtk_entry_new();
    gtk_widget_add_css_class(entry, "spinel-launcher-entry");
    gtk_entry_set_has_frame(GTK_ENTRY(entry), FALSE);
    gtk_entry_set_placeholder_text(GTK_ENTRY(entry), "搜索剪贴板历史（文字 / 图片 / 置顶）· Enter 复制 · Ctrl+P 置顶…");
    gtk_widget_set_hexpand(entry, TRUE);
    GtkWidget *esc = gtk_label_new("Super+V");
    gtk_widget_add_css_class(esc, "spinel-launcher-esc");
    gtk_box_append(GTK_BOX(search_row), entry);
    gtk_box_append(GTK_BOX(search_row), esc);

    GtkWidget *bar = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    gtk_widget_set_margin_top(bar, 6);
    gtk_widget_set_margin_bottom(bar, 4);
    gtk_widget_set_margin_start(bar, 12);
    gtk_widget_set_margin_end(bar, 12);

    const char *flabels[] = {"全部", "已置顶", "图片"};
    const char *ftags[] = {"all", "pinned", "image"};
    for (int i = 0; i < 3; ++i) {
        GtkWidget *fb = gtk_button_new_with_label(flabels[i]);
        gtk_widget_add_css_class(fb, "spinel-ai-mini-btn");
        g_object_set_data(G_OBJECT(fb), "clip-filter", const_cast<char *>(ftags[i]));
        g_signal_connect(fb, "clicked", G_CALLBACK(+[](GtkButton *b, gpointer d) {
            auto *n = static_cast<NativeShellState *>(d);
            const char *tag = static_cast<const char *>(g_object_get_data(G_OBJECT(b), "clip-filter"));
            if (tag) {
                n->clip_overlay_filter = tag;
                update_filter_buttons(n);
                populate_clipboard_overlay(n);
            }
        }), ns);
        ns->clip_filter_btns[i] = fb;
        gtk_box_append(GTK_BOX(bar), fb);
    }

    GtkWidget *spacer = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
    gtk_widget_set_hexpand(spacer, TRUE);
    gtk_box_append(GTK_BOX(bar), spacer);

    GtkWidget *clr_btn = gtk_button_new_with_label("清空未置顶");
    gtk_widget_add_css_class(clr_btn, "spinel-ai-mini-btn");
    g_signal_connect(clr_btn, "clicked", G_CALLBACK(+[](GtkButton *, gpointer d) {
        clear_clipboard_history(true);
        populate_clipboard_overlay(static_cast<NativeShellState *>(d));
    }), ns);
    gtk_box_append(GTK_BOX(bar), clr_btn);

    GtkWidget *scroll = gtk_scrolled_window_new();
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroll), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
    gtk_scrolled_window_set_propagate_natural_height(GTK_SCROLLED_WINDOW(scroll), TRUE);
    gtk_scrolled_window_set_max_content_height(GTK_SCROLLED_WINDOW(scroll), 420);
    gtk_widget_set_margin_start(scroll, 8);
    gtk_widget_set_margin_end(scroll, 8);
    gtk_widget_set_margin_bottom(scroll, 10);

    GtkWidget *list = gtk_list_box_new();
    gtk_widget_add_css_class(list, "spinel-launcher-list");
    gtk_list_box_set_selection_mode(GTK_LIST_BOX(list), GTK_SELECTION_SINGLE);
    gtk_list_box_set_activate_on_single_click(GTK_LIST_BOX(list), TRUE);
    gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scroll), list);

    gtk_box_append(GTK_BOX(panel), search_row);
    gtk_box_append(GTK_BOX(panel), bar);
    gtk_box_append(GTK_BOX(panel), scroll);
    gtk_window_set_child(win, panel);

    ns->clip_overlay_win = win;
    ns->clip_overlay_entry = entry;
    ns->clip_overlay_scroll = scroll;
    ns->clip_overlay_list = list;

    g_signal_connect(entry, "changed", G_CALLBACK(+[](GtkEditable *, gpointer d) {
        populate_clipboard_overlay(static_cast<NativeShellState *>(d));
    }), ns);
    g_signal_connect(entry, "activate", G_CALLBACK(+[](GtkEntry *, gpointer d) {
        activate_selected_clip_row(static_cast<NativeShellState *>(d));
    }), ns);
    g_signal_connect(list, "row-activated", G_CALLBACK(+[](GtkListBox *, GtkListBoxRow *row, gpointer d) {
        activate_selected_clip_row(static_cast<NativeShellState *>(d), row);
    }), ns);

    GtkEventController *keys = gtk_event_controller_key_new();
    gtk_event_controller_set_propagation_phase(keys, GTK_PHASE_CAPTURE);
    auto on_key = +[](GtkEventControllerKey *, guint keyval, guint, GdkModifierType mods, gpointer d) -> gboolean {
        auto *n = static_cast<NativeShellState *>(d);
        if (keyval == GDK_KEY_Escape) {
            set_clipboard_overlay_visible(n, false);
            return TRUE;
        }
        bool ctrl = (mods & GDK_CONTROL_MASK) != 0;
        if (ctrl && (keyval == GDK_KEY_p || keyval == GDK_KEY_P)) {
            if (GtkListBoxRow *sel = gtk_list_box_get_selected_row(GTK_LIST_BOX(n->clip_overlay_list))) {
                const char *cid = static_cast<const char *>(g_object_get_data(G_OBJECT(sel), "clip-id"));
                if (cid && toggle_pin_clipboard_item(cid)) populate_clipboard_overlay(n);
            }
            return TRUE;
        }
        if (keyval == GDK_KEY_Delete && !gtk_widget_has_focus(n->clip_overlay_entry)) {
            if (GtkListBoxRow *sel = gtk_list_box_get_selected_row(GTK_LIST_BOX(n->clip_overlay_list))) {
                const char *cid = static_cast<const char *>(g_object_get_data(G_OBJECT(sel), "clip-id"));
                if (cid && delete_clipboard_item(cid)) populate_clipboard_overlay(n);
            }
            return TRUE;
        }
        int step = 0;
        if (keyval == GDK_KEY_Down || keyval == GDK_KEY_KP_Down) step = 1;
        else if (keyval == GDK_KEY_Up || keyval == GDK_KEY_KP_Up) step = -1;
        if (step != 0) {
            int total = count_clip_rows(GTK_LIST_BOX(n->clip_overlay_list));
            if (total > 0) {
                GtkListBoxRow *sel = gtk_list_box_get_selected_row(GTK_LIST_BOX(n->clip_overlay_list));
                int cur = sel ? gtk_list_box_row_get_index(sel) : 0;
                int next = std::clamp(cur + step, 0, total - 1);
                if (GtkListBoxRow *target = gtk_list_box_get_row_at_index(GTK_LIST_BOX(n->clip_overlay_list), next)) {
                    gtk_list_box_select_row(GTK_LIST_BOX(n->clip_overlay_list), target);
                    scroll_clip_row_into_view(n, target);
                    gtk_widget_grab_focus(n->clip_overlay_entry);
                }
            }
            return TRUE;
        }
        return FALSE;
    };
    g_signal_connect(keys, "key-pressed", G_CALLBACK(on_key), ns);
    gtk_widget_add_controller(GTK_WIDGET(win), keys);

    g_signal_connect(win, "notify::is-active", G_CALLBACK(+[](GObject *obj, GParamSpec *, gpointer d) {
        auto *n = static_cast<NativeShellState *>(d);
        if (!n || !gtk_widget_get_visible(GTK_WIDGET(obj))) return;
        if (gtk_window_is_active(GTK_WINDOW(obj))) n->clip_overlay_was_active = true;
        else if (n->clip_overlay_was_active) set_clipboard_overlay_visible(n, false);
    }), ns);
}

}  // namespace shell_internal
