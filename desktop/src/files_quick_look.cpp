#include "files_quick_look.hpp"
#include "common.hpp"
#include "files_open_with.hpp"
#include "files_ops.hpp"
#include "process_task.hpp"
#include "widget_task.hpp"

#include <sstream>
#include <string>

namespace fs = std::filesystem;

namespace spinel::files {

void close_quick_look(QuickLookState &state) {
    if (!state.win) return;
    GtkWindow *ql = state.win;
    state.win = nullptr;
    state.path.clear();
    g_signal_handlers_disconnect_by_data(ql, &state);
    gtk_window_destroy(ql);
}

void open_quick_look(QuickLookState &state,
                     GtkWindow *parent,
                     GtkLabel *status_label,
                     const fs::path &p,
                     std::function<void(const fs::path &)> on_open) {
    if (p.empty()) return;
    if (state.win) {
        bool same = (state.path == p);
        close_quick_look(state);
        if (same) return;
    }

    std::error_code ec;
    bool is_dir = fs::is_directory(p, ec);
    auto sz = is_dir ? 0ULL : fs::file_size(p, ec);
    if (ec) sz = 0;

    GtkWidget *ql_w = gtk_window_new();
    GtkWindow *ql = GTK_WINDOW(ql_w);
    state.win = ql;
    state.path = p;
    if (parent) gtk_window_set_transient_for(ql, parent);
    gtk_window_set_destroy_with_parent(ql, TRUE);
    gtk_window_set_default_size(ql, 720, 520);
    gtk_window_set_title(ql, ("快速预览 · " + p.filename().string()).c_str());
    gtk_widget_add_css_class(ql_w, "sf-win");

    GtkWidget *vbox = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    GtkWidget *hdr = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
    gtk_widget_add_css_class(hdr, "sf-ql-header");

    GtkWidget *title_box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
    gtk_widget_set_hexpand(title_box, TRUE);
    GtkWidget *lbl_name = gtk_label_new(p.filename().string().c_str());
    gtk_widget_add_css_class(lbl_name, "sf-ql-title");
    gtk_widget_set_halign(lbl_name, GTK_ALIGN_START);
    gtk_label_set_ellipsize(GTK_LABEL(lbl_name), PANGO_ELLIPSIZE_MIDDLE);

    std::ostringstream sub_oss;
    if (is_dir) {
        size_t child_cnt = 0;
        for (const auto &e : fs::directory_iterator(p, fs::directory_options::skip_permission_denied, ec)) {
            (void)e;
            ++child_cnt;
            if (child_cnt >= 5000) break;
        }
        sub_oss << "文件夹 · " << (child_cnt >= 5000 ? "5000+" : std::to_string(child_cnt)) << " 个直接项目";
    } else {
        sub_oss << format_size(sz) << " · " << p.parent_path().string();
    }
    GtkWidget *lbl_sub = gtk_label_new(sub_oss.str().c_str());
    gtk_widget_add_css_class(lbl_sub, "sf-muted");
    gtk_widget_set_halign(lbl_sub, GTK_ALIGN_START);
    gtk_label_set_ellipsize(GTK_LABEL(lbl_sub), PANGO_ELLIPSIZE_MIDDLE);
    gtk_box_append(GTK_BOX(title_box), lbl_name);
    gtk_box_append(GTK_BOX(title_box), lbl_sub);
    gtk_box_append(GTK_BOX(hdr), title_box);

    struct QlActionCtx {
        QuickLookState *state = nullptr;
        GtkLabel *status_label = nullptr;
        fs::path path;
        std::function<void(const fs::path &)> on_open;
    };
    auto *ctx = new QlActionCtx{&state, status_label, p, std::move(on_open)};
    if (status_label) g_object_add_weak_pointer(G_OBJECT(status_label), reinterpret_cast<gpointer *>(&ctx->status_label));
    g_object_set_data_full(G_OBJECT(ql_w), "sf-ql-ctx", ctx, +[](gpointer x) {
        auto *c = static_cast<QlActionCtx *>(x);
        if (c->status_label) g_object_remove_weak_pointer(G_OBJECT(c->status_label), reinterpret_cast<gpointer *>(&c->status_label));
        delete c;
    });

    GtkWidget *btn_open = gtk_button_new_with_label(is_dir ? "在此进入" : "用默认程序打开");
    gtk_widget_add_css_class(btn_open, "sf-tool-btn");
    g_signal_connect(btn_open, "clicked", G_CALLBACK(+[](GtkButton *, gpointer d) {
        auto *c = static_cast<QlActionCtx *>(d);
        fs::path target = c->path;
        auto cb = c->on_open;
        close_quick_look(*c->state);
        if (cb) cb(target);
    }), ctx);
    gtk_box_append(GTK_BOX(hdr), btn_open);

    if (is_dir) {
        GtkWidget *btn_term = gtk_button_new_with_label("终端");
        gtk_widget_add_css_class(btn_term, "sf-tool-btn");
        g_signal_connect(btn_term, "clicked", G_CALLBACK(+[](GtkButton *, gpointer d) {
            auto *c = static_cast<QlActionCtx *>(d);
            open_terminal_at(c->path);
        }), ctx);
        gtk_box_append(GTK_BOX(hdr), btn_term);
    }

    GtkWidget *btn_copy = gtk_button_new_with_label("复制路径");
    gtk_widget_add_css_class(btn_copy, "sf-tool-btn");
    g_signal_connect(btn_copy, "clicked", G_CALLBACK(+[](GtkButton *, gpointer d) {
        auto *c = static_cast<QlActionCtx *>(d);
        if (GdkDisplay *disp = gdk_display_get_default()) {
            gdk_clipboard_set_text(gdk_display_get_clipboard(disp), c->path.string().c_str());
        }
        if (c->status_label) {
            gtk_label_set_text(c->status_label, ("已复制路径: " + c->path.string()).c_str());
        }
    }), ctx);
    gtk_box_append(GTK_BOX(hdr), btn_copy);

    GtkWidget *btn_close = gtk_button_new_from_icon_name("window-close-symbolic");
    gtk_widget_add_css_class(btn_close, "sf-tool-btn");
    g_signal_connect(btn_close, "clicked", G_CALLBACK(+[](GtkButton *, gpointer d) {
        close_quick_look(*static_cast<QuickLookState *>(d));
    }), &state);
    gtk_box_append(GTK_BOX(hdr), btn_close);

    gtk_box_append(GTK_BOX(vbox), hdr);

    GtkWidget *body = gtk_box_new(GTK_ORIENTATION_VERTICAL, 10);
    gtk_widget_add_css_class(body, "sf-ql-body");
    gtk_widget_set_vexpand(body, TRUE);

    if (!is_dir && is_image_file(p)) {
        GtkWidget *frame = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
        gtk_widget_add_css_class(frame, "sf-ql-frame");
        gtk_widget_set_vexpand(frame, TRUE);
        g_autoptr(GFile) gf = g_file_new_for_path(p.c_str());
        GtkWidget *pic = gtk_picture_new_for_file(gf);
        gtk_picture_set_can_shrink(GTK_PICTURE(pic), TRUE);
        gtk_picture_set_content_fit(GTK_PICTURE(pic), GTK_CONTENT_FIT_CONTAIN);
        gtk_widget_set_vexpand(pic, TRUE);
        gtk_widget_set_hexpand(pic, TRUE);
        gtk_box_append(GTK_BOX(frame), pic);

        int img_w = 0, img_h = 0;
        if (gdk_pixbuf_get_file_info(p.c_str(), &img_w, &img_h)) {
            std::string dim = std::to_string(img_w) + " × " + std::to_string(img_h) + " px";
            gtk_label_set_text(GTK_LABEL(lbl_sub), (sub_oss.str() + " · " + dim).c_str());
        }
        gtk_box_append(GTK_BOX(body), frame);
    } else if (!is_dir && is_archive_file(p)) {
        GtkWidget *scroll = gtk_scrolled_window_new();
        gtk_widget_add_css_class(scroll, "sf-ql-frame");
        gtk_widget_set_vexpand(scroll, TRUE);
        GtkWidget *tv = gtk_text_view_new();
        gtk_widget_add_css_class(tv, "sf-ql-code");
        gtk_text_view_set_editable(GTK_TEXT_VIEW(tv), FALSE);
        gtk_text_view_set_cursor_visible(GTK_TEXT_VIEW(tv), FALSE);
        gtk_text_view_set_wrap_mode(GTK_TEXT_VIEW(tv), GTK_WRAP_WORD_CHAR);
        gtk_text_buffer_set_text(gtk_text_view_get_buffer(GTK_TEXT_VIEW(tv)), "正在读取压缩包目录...", -1);
        gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scroll), tv);
        gtk_box_append(GTK_BOX(body), scroll);

        spinel::ui::widget_task<std::string>(
            tv,
            [p](GCancellable *cancel, GError **) -> std::string * {
                spinel::process::Options opts;
                opts.argv = {"bsdtar", "-tf", p.string()};
                opts.timeout_ms = 8000;
                opts.output_limit = 512 * 1024;
                opts.keep_output_tail = true;
                opts.own_process_group = true;
                opts.cancel = cancel;
                auto res = spinel::process::run(opts);
                auto lines = split_lines(res.out);
                std::ostringstream preview;
                if (!res.ok() && lines.empty()) {
                    preview << "无法列出压缩包内容。";
                } else {
                    const size_t limit = 250;
                    for (size_t i = 0; i < lines.size() && i < limit; ++i) {
                        preview << lines[i] << "\n";
                    }
                    if (lines.size() > limit) {
                        preview << "\n... 共 " << lines.size() << " 项（仅展示前 " << limit << " 项）\n";
                    }
                }
                return new std::string(preview.str());
            },
            [](GtkWidget *view, std::string *text, const GError *) {
                if (!text) return;
                gtk_text_buffer_set_text(gtk_text_view_get_buffer(GTK_TEXT_VIEW(view)), text->c_str(), -1);
            });
    } else {
        bool show_text = !is_dir && (is_text_previewable_file(p) || sz <= 256 * 1024);
        bool truncated = false, is_binary = false;
        std::string txt = show_text ? read_text_preview(p, 65536, truncated, is_binary) : "";
        if (show_text && !is_binary) {
            if (truncated) txt += "\n\n...（文件较大，仅展示前 64 KB）";
            if (txt.empty()) txt = "(空文件)";
            GtkWidget *scroll = gtk_scrolled_window_new();
            gtk_widget_add_css_class(scroll, "sf-ql-frame");
            gtk_widget_set_vexpand(scroll, TRUE);
            GtkWidget *tv = gtk_text_view_new();
            gtk_widget_add_css_class(tv, "sf-ql-code");
            gtk_text_view_set_editable(GTK_TEXT_VIEW(tv), FALSE);
            gtk_text_view_set_cursor_visible(GTK_TEXT_VIEW(tv), FALSE);
            gtk_text_view_set_wrap_mode(GTK_TEXT_VIEW(tv), GTK_WRAP_WORD_CHAR);
            gtk_text_buffer_set_text(gtk_text_view_get_buffer(GTK_TEXT_VIEW(tv)), txt.c_str(), -1);
            gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scroll), tv);
            gtk_box_append(GTK_BOX(body), scroll);
        } else {
            GtkWidget *card = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
            gtk_widget_add_css_class(card, "sf-ql-frame");
            gtk_widget_set_vexpand(card, TRUE);
            gtk_widget_set_valign(card, GTK_ALIGN_CENTER);
            FileBadge badge = classify_path_badge(p, is_dir, false);
            GtkWidget *ico = gtk_image_new_from_icon_name(badge.icon_name);
            gtk_image_set_pixel_size(GTK_IMAGE(ico), 72);
            gtk_widget_add_css_class(ico, badge.css_class);

            auto st = fs::symlink_status(p, ec);
            g_autofree char *ctype = is_dir ? g_strdup("inode/directory")
                                           : g_content_type_guess(p.filename().c_str(), nullptr, 0, nullptr);
            std::ostringstream meta;
            meta << "类型: " << (ctype ? ctype : "application/octet-stream") << "\n"
                 << "权限: " << format_perms(st.permissions()) << "\n"
                 << "路径: " << p.string();
            GtkWidget *lbl_meta = gtk_label_new(meta.str().c_str());
            gtk_label_set_justify(GTK_LABEL(lbl_meta), GTK_JUSTIFY_CENTER);
            gtk_label_set_selectable(GTK_LABEL(lbl_meta), TRUE);
            gtk_box_append(GTK_BOX(card), ico);
            gtk_box_append(GTK_BOX(card), lbl_meta);
            gtk_box_append(GTK_BOX(body), card);
        }
    }

    gtk_box_append(GTK_BOX(vbox), body);
    gtk_window_set_child(ql, vbox);

    GtkEventController *ql_key = gtk_event_controller_key_new();
    g_signal_connect(ql_key, "key-pressed", G_CALLBACK(+[](GtkEventControllerKey *, guint keyval, guint, GdkModifierType, gpointer d) -> gboolean {
        if (keyval == GDK_KEY_Escape || keyval == GDK_KEY_space) {
            close_quick_look(*static_cast<QuickLookState *>(d));
            return TRUE;
        }
        return FALSE;
    }), &state);
    gtk_widget_add_controller(ql_w, ql_key);

    g_signal_connect(ql_w, "destroy", G_CALLBACK(+[](GtkWidget *, gpointer d) {
        auto *st = static_cast<QuickLookState *>(d);
        st->win = nullptr;
        st->path.clear();
    }), &state);
    gtk_window_present(ql);
}

}  // namespace spinel::files
