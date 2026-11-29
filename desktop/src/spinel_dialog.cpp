#include "spinel_dialog.hpp"
#include "common.hpp"

#include <filesystem>
#include <fstream>
#include <memory>
#include <sstream>
#include <string>
#include <utility>

namespace fs = std::filesystem;

SpinelThemeColors spinel_load_theme_colors() {
    std::string id = trim_copy(read_first_line(
        (fs::path(home_dir()) / ".config/spinelos/theme.conf").string(), ""
    ));
    if (id.empty()) {
        std::string legacy = trim_copy(read_first_line(
            (fs::path(home_dir()) / ".config/spinelos/wallpaper.conf").string(), ""
        ));
        if (legacy == "obsidian-purple") id = "obsidian-neon";
        else if (legacy == "emerald-aurora") id = "emerald-nordic";
        else id = "tahoe-light";
    }

    SpinelThemeColors th;
    th.id = id;
    if (id == "tahoe-light") {
        th.is_light = true;
        th.fg = "#0f172a";
        th.muted = "#64748b";
        th.accent = "#0a84ff";
    } else if (id == "emerald-nordic") {
        th.fg = "#ecfdf5";
        th.muted = "#6ee7b7";
        th.accent = "#10b981";
    } else if (id == "obsidian-neon") {
        th.fg = "#f5f3ff";
        th.muted = "#c4b5fd";
        th.accent = "#a855f7";
    } else if (id != "crystal-aurora") {
        fs::path custom = fs::path(home_dir()) / ".config/spinelos/themes" / (id + ".theme");
        std::ifstream ifs(custom);
        std::string line;
        while (std::getline(ifs, line)) {
            line = trim_copy(line);
            auto eq = line.find('=');
            if (eq == std::string::npos) continue;
            std::string k = trim_copy(line.substr(0, eq));
            std::string v = trim_copy(line.substr(eq + 1));
            if (k == "is_light") th.is_light = (v == "true" || v == "1");
            else if (k == "ui_text") th.fg = v;
            else if (k == "ui_muted") th.muted = v;
            else if (k == "ui_accent") th.accent = v;
        }
    }
    return th;
}

void spinel_sync_gtk_color_scheme(GdkDisplay *display, bool is_light) {
    if (!display) return;
    GtkSettings *settings = gtk_settings_get_for_display(display);
#if GTK_CHECK_VERSION(4, 20, 0)
    if (g_object_class_find_property(G_OBJECT_GET_CLASS(settings), "gtk-interface-color-scheme")) {
        g_object_set(settings, "gtk-interface-color-scheme",
                     is_light ? GTK_INTERFACE_COLOR_SCHEME_LIGHT : GTK_INTERFACE_COLOR_SCHEME_DARK, nullptr);
        return;
    }
#endif
    g_object_set(settings, "gtk-application-prefer-dark-theme", !is_light, nullptr);
}

namespace {

struct DialogCssBinding {
    explicit DialogCssBinding(GdkDisplay *owner)
        : display(GDK_DISPLAY(g_object_ref(owner))), css(gtk_css_provider_new()) {
        gtk_style_context_add_provider_for_display(display, GTK_STYLE_PROVIDER(css),
                                                   GTK_STYLE_PROVIDER_PRIORITY_APPLICATION + 1);
    }

    ~DialogCssBinding() {
        gtk_style_context_remove_provider_for_display(display, GTK_STYLE_PROVIDER(css));
        g_object_unref(css);
        g_object_unref(display);
    }

    GdkDisplay *display;
    GtkCssProvider *css;
    SpinelThemeColors applied;
};

void ensure_dialog_css(GdkDisplay *display) {
    if (!display) return;
    auto *binding = static_cast<DialogCssBinding *>(
        g_object_get_data(G_OBJECT(display), "spinel-dialog-css-binding"));
    if (!binding) {
        binding = new DialogCssBinding(display);
        g_object_set_data_full(G_OBJECT(display), "spinel-dialog-css-binding", binding, +[](gpointer d) {
            delete static_cast<DialogCssBinding *>(d);
        });
    }

    SpinelThemeColors th = spinel_load_theme_colors();
    if (binding->applied == th) return;
    binding->applied = th;
    spinel_sync_gtk_color_scheme(display, th.is_light);

    const char *card_bg = th.is_light ? "#ffffff" : "#162033";
    const char *card_border = th.is_light ? "rgba(15, 23, 42, 0.10)" : "rgba(255, 255, 255, 0.12)";
    const char *card_shadow = th.is_light
        ? "0 14px 34px rgba(15, 23, 42, 0.16), 0 3px 10px rgba(15, 23, 42, 0.08)"
        : "0 16px 38px rgba(0, 0, 0, 0.48), 0 4px 12px rgba(0, 0, 0, 0.24)";
    const char *cancel_bg = th.is_light ? "#f1f5f9" : "rgba(255, 255, 255, 0.09)";
    const char *cancel_hover = th.is_light ? "#e2e8f0" : "rgba(255, 255, 255, 0.16)";
    const char *cancel_border = th.is_light ? "rgba(15, 23, 42, 0.08)" : "rgba(255, 255, 255, 0.10)";
    const char *badge_primary_bg = th.is_light ? "rgba(10, 132, 255, 0.12)" : "rgba(56, 189, 248, 0.16)";
    const char *badge_danger_bg = th.is_light ? "rgba(225, 29, 72, 0.11)" : "rgba(244, 63, 94, 0.18)";
    const char *danger_fg = th.is_light ? "#e11d48" : "#fb7185";
    const char *focus_ring = th.is_light ? "rgba(10, 132, 255, 0.36)" : "rgba(56, 189, 248, 0.42)";

    std::ostringstream css;
    css << "window.sp-dlg-host, window.sp-dlg-host.background,\n"
        << "window.sp-dlg-host.csd, window.sp-dlg-host decoration {\n"
        << "  background-color: transparent;\n"
        << "  background-image: none;\n"
        << "  box-shadow: none;\n"
        << "  border: none;\n"
        << "}\n"
        << ".sp-dlg-card {\n"
        << "  background-color: " << card_bg << ";\n"
        << "  color: " << th.fg << ";\n"
        << "  border: 1px solid " << card_border << ";\n"
        << "  border-radius: 14px;\n"
        << "  box-shadow: " << card_shadow << ";\n"
        << "  padding: 22px 24px 20px 24px;\n"
        << "  min-width: 360px;\n"
        << "}\n"
        << ".sp-dlg-badge {\n"
        << "  border-radius: 999px;\n"
        << "  min-width: 38px;\n"
        << "  min-height: 38px;\n"
        << "}\n"
        << ".sp-dlg-badge.is-primary, .sp-dlg-badge.is-normal {\n"
        << "  background-color: " << badge_primary_bg << ";\n"
        << "  color: " << th.accent << ";\n"
        << "}\n"
        << ".sp-dlg-badge.is-danger {\n"
        << "  background-color: " << badge_danger_bg << ";\n"
        << "  color: " << danger_fg << ";\n"
        << "}\n"
        << ".sp-dlg-title {\n"
        << "  font-size: 15px;\n"
        << "  font-weight: 700;\n"
        << "  color: " << th.fg << ";\n"
        << "}\n"
        << ".sp-dlg-detail {\n"
        << "  font-size: 12.5px;\n"
        << "  color: " << th.muted << ";\n"
        << "}\n"
        << ".sp-dlg-btn {\n"
        << "  border-radius: 8px;\n"
        << "  min-height: 34px;\n"
        << "  padding: 0 16px;\n"
        << "  font-size: 13px;\n"
        << "  font-weight: 600;\n"
        << "  background-image: none;\n"
        << "  box-shadow: none;\n"
        << "  transition: all 140ms ease;\n"
        << "}\n"
        << ".sp-dlg-btn:focus-visible {\n"
        << "  outline: 2px solid " << focus_ring << ";\n"
        << "  outline-offset: 2px;\n"
        << "}\n"
        << ".sp-dlg-cancel {\n"
        << "  background-color: " << cancel_bg << ";\n"
        << "  color: " << th.fg << ";\n"
        << "  border: 1px solid " << cancel_border << ";\n"
        << "}\n"
        << ".sp-dlg-cancel:hover {\n"
        << "  background-color: " << cancel_hover << ";\n"
        << "}\n"
        << ".sp-dlg-primary {\n"
        << "  background-color: " << th.accent << ";\n"
        << "  color: #ffffff;\n"
        << "  border: 1px solid transparent;\n"
        << "}\n"
        << ".sp-dlg-primary:hover {\n"
        << "  opacity: 0.90;\n"
        << "}\n"
        << ".sp-dlg-danger {\n"
        << "  background-color: #e11d48;\n"
        << "  color: #ffffff;\n"
        << "  border: 1px solid transparent;\n"
        << "}\n"
        << ".sp-dlg-danger:hover {\n"
        << "  background-color: #be123c;\n"
        << "}\n";

    gtk_css_provider_load_from_string(binding->css, css.str().c_str());
}

struct DialogCtx {
    GtkWindow *dlg = nullptr;
    std::function<void(bool)> on_done;
    bool resolved = false;

    void finish(bool confirmed) {
        if (resolved) return;
        resolved = true;
        auto cb = std::move(on_done);
        on_done = nullptr;
        if (cb) cb(confirmed);
    }
};

} // namespace

void spinel_show_dialog(SpinelDialogOptions opts) {
    GdkDisplay *display = opts.parent
        ? gtk_widget_get_display(GTK_WIDGET(opts.parent))
        : gdk_display_get_default();
    ensure_dialog_css(display);

    GtkWindow *dlg = GTK_WINDOW(gtk_window_new());
    if (opts.parent) {
        if (GtkApplication *app = gtk_window_get_application(opts.parent)) {
            gtk_window_set_application(dlg, app);
        }
        gtk_window_set_transient_for(dlg, opts.parent);
        gtk_window_set_modal(dlg, TRUE);
        gtk_window_set_destroy_with_parent(dlg, TRUE);
    } else if (GApplication *gapp = g_application_get_default(); GTK_IS_APPLICATION(gapp)) {
        gtk_window_set_application(dlg, GTK_APPLICATION(gapp));
    }
    gtk_window_set_title(dlg, opts.title.empty() ? "Spinel OS" : opts.title.c_str());
    gtk_window_set_decorated(dlg, FALSE);
    gtk_window_set_resizable(dlg, FALSE);
    gtk_widget_add_css_class(GTK_WIDGET(dlg), "sp-dlg-host");

    // Outer margin larger than CSS shadow radius prevents Wayland surface edge clipping.
    GtkWidget *stage = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_widget_set_margin_top(stage, 22);
    gtk_widget_set_margin_bottom(stage, 30);
    gtk_widget_set_margin_start(stage, 24);
    gtk_widget_set_margin_end(stage, 24);

    GtkWidget *card = gtk_box_new(GTK_ORIENTATION_VERTICAL, 18);
    gtk_widget_add_css_class(card, "sp-dlg-card");
    gtk_widget_set_size_request(card, 380, -1);

    GtkWidget *header = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 14);
    gtk_widget_set_valign(header, GTK_ALIGN_START);

    const char *default_icon = (opts.confirm_tone == SpinelDialogTone::Danger)
        ? "dialog-warning-symbolic"
        : "dialog-information-symbolic";
    const char *icon_name = opts.icon_name.empty() ? default_icon : opts.icon_name.c_str();
    const char *tone_cls = "is-normal";
    if (opts.confirm_tone == SpinelDialogTone::Danger) tone_cls = "is-danger";
    else if (opts.confirm_tone == SpinelDialogTone::Primary) tone_cls = "is-primary";

    GtkWidget *badge = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
    gtk_widget_add_css_class(badge, "sp-dlg-badge");
    gtk_widget_add_css_class(badge, tone_cls);
    gtk_widget_set_size_request(badge, 38, 38);
    gtk_widget_set_valign(badge, GTK_ALIGN_START);
    GtkWidget *img = gtk_image_new_from_icon_name(icon_name);
    gtk_image_set_pixel_size(GTK_IMAGE(img), 18);
    gtk_widget_set_hexpand(img, TRUE);
    gtk_widget_set_vexpand(img, TRUE);
    gtk_widget_set_halign(img, GTK_ALIGN_CENTER);
    gtk_widget_set_valign(img, GTK_ALIGN_CENTER);
    gtk_box_append(GTK_BOX(badge), img);
    gtk_box_append(GTK_BOX(header), badge);

    GtkWidget *text_col = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
    gtk_widget_set_hexpand(text_col, TRUE);
    gtk_widget_set_valign(text_col, GTK_ALIGN_CENTER);

    GtkWidget *title_lbl = gtk_label_new(opts.title.c_str());
    gtk_widget_add_css_class(title_lbl, "sp-dlg-title");
    gtk_label_set_xalign(GTK_LABEL(title_lbl), 0.0f);
    gtk_label_set_wrap(GTK_LABEL(title_lbl), TRUE);
    gtk_label_set_wrap_mode(GTK_LABEL(title_lbl), PANGO_WRAP_WORD_CHAR);
    gtk_label_set_max_width_chars(GTK_LABEL(title_lbl), 34);
    gtk_box_append(GTK_BOX(text_col), title_lbl);

    if (!opts.detail.empty()) {
        GtkWidget *detail_lbl = gtk_label_new(opts.detail.c_str());
        gtk_widget_add_css_class(detail_lbl, "sp-dlg-detail");
        gtk_label_set_xalign(GTK_LABEL(detail_lbl), 0.0f);
        gtk_label_set_wrap(GTK_LABEL(detail_lbl), TRUE);
        gtk_label_set_wrap_mode(GTK_LABEL(detail_lbl), PANGO_WRAP_WORD_CHAR);
        gtk_label_set_max_width_chars(GTK_LABEL(detail_lbl), 42);
        gtk_box_append(GTK_BOX(text_col), detail_lbl);
    }

    gtk_box_append(GTK_BOX(header), text_col);
    gtk_box_append(GTK_BOX(card), header);

    GtkWidget *actions = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
    gtk_widget_set_halign(actions, GTK_ALIGN_END);
    gtk_widget_set_margin_top(actions, 2);

    GtkWidget *cancel_btn = nullptr;
    if (!opts.cancel_label.empty()) {
        cancel_btn = gtk_button_new_with_label(opts.cancel_label.c_str());
        gtk_widget_add_css_class(cancel_btn, "sp-dlg-btn");
        gtk_widget_add_css_class(cancel_btn, "sp-dlg-cancel");
        gtk_box_append(GTK_BOX(actions), cancel_btn);
    }

    const char *confirm_text = opts.confirm_label.empty() ? "确定" : opts.confirm_label.c_str();
    GtkWidget *confirm_btn = gtk_button_new_with_label(confirm_text);
    gtk_widget_add_css_class(confirm_btn, "sp-dlg-btn");
    if (opts.confirm_tone == SpinelDialogTone::Danger) {
        gtk_widget_add_css_class(confirm_btn, "sp-dlg-danger");
    } else if (opts.confirm_tone == SpinelDialogTone::Primary) {
        gtk_widget_add_css_class(confirm_btn, "sp-dlg-primary");
    } else {
        gtk_widget_add_css_class(confirm_btn, "sp-dlg-cancel");
    }
    gtk_box_append(GTK_BOX(actions), confirm_btn);

    gtk_box_append(GTK_BOX(card), actions);
    gtk_box_append(GTK_BOX(stage), card);
    gtk_window_set_child(dlg, stage);

    auto *ctx = new DialogCtx{dlg, std::move(opts.on_done), false};
    g_object_set_data_full(G_OBJECT(dlg), "spinel-dialog-ctx", ctx, +[](gpointer d) {
        auto *c = static_cast<DialogCtx *>(d);
        c->finish(false);
        delete c;
    });

    if (cancel_btn) {
        g_signal_connect(cancel_btn, "clicked", G_CALLBACK(+[](GtkButton *, gpointer d) {
            auto *c = static_cast<DialogCtx *>(d);
            c->finish(false);
            gtk_window_destroy(c->dlg);
        }), ctx);
    }

    g_signal_connect(confirm_btn, "clicked", G_CALLBACK(+[](GtkButton *, gpointer d) {
        auto *c = static_cast<DialogCtx *>(d);
        c->finish(true);
        gtk_window_destroy(c->dlg);
    }), ctx);

    g_signal_connect(dlg, "close-request", G_CALLBACK(+[](GtkWindow *w, gpointer d) -> gboolean {
        static_cast<DialogCtx *>(d)->finish(false);
        gtk_window_destroy(w);
        return TRUE;
    }), ctx);

    GtkEventController *key_ctrl = gtk_event_controller_key_new();
    g_signal_connect(key_ctrl, "key-pressed",
        G_CALLBACK(+[](GtkEventControllerKey *, guint keyval, guint, GdkModifierType, gpointer d) -> gboolean {
            if (keyval == GDK_KEY_Escape) {
                auto *c = static_cast<DialogCtx *>(d);
                c->finish(false);
                gtk_window_destroy(c->dlg);
                return TRUE;
            }
            return FALSE;
        }), ctx);
    gtk_widget_add_controller(GTK_WIDGET(dlg), key_ctrl);

    gtk_window_present(dlg);
    if (opts.focus_cancel_by_default && cancel_btn) {
        gtk_window_set_default_widget(dlg, cancel_btn);
        gtk_widget_grab_focus(cancel_btn);
    } else {
        gtk_window_set_default_widget(dlg, confirm_btn);
        gtk_widget_grab_focus(confirm_btn);
    }
}

void spinel_show_alert(GtkWindow *parent,
                       const std::string &title,
                       const std::string &detail,
                       const std::string &confirm_label) {
    SpinelDialogOptions opts;
    opts.parent = parent;
    opts.title = title;
    opts.detail = detail;
    opts.confirm_label = confirm_label.empty() ? "确定" : confirm_label;
    opts.confirm_tone = SpinelDialogTone::Primary;
    spinel_show_dialog(std::move(opts));
}

void spinel_show_confirm(GtkWindow *parent,
                         const std::string &title,
                         const std::string &detail,
                         const std::string &confirm_label,
                         SpinelDialogTone tone,
                         std::function<void(bool confirmed)> on_done,
                         const std::string &icon_name,
                         const std::string &cancel_label) {
    SpinelDialogOptions opts;
    opts.parent = parent;
    opts.title = title;
    opts.detail = detail;
    opts.cancel_label = cancel_label.empty() ? "取消" : cancel_label;
    opts.confirm_label = confirm_label.empty() ? "确定" : confirm_label;
    opts.icon_name = icon_name;
    opts.confirm_tone = tone;
    opts.focus_cancel_by_default = (tone == SpinelDialogTone::Danger);
    opts.on_done = std::move(on_done);
    spinel_show_dialog(std::move(opts));
}
