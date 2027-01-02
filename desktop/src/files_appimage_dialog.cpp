#include "files_appimage_dialog.hpp"
#include "files_appimage.hpp"
#include "common.hpp"
#include "files_ops.hpp"
#include "spinel_dialog.hpp"

#include <gio/gio.h>

#include <memory>
#include <string>

namespace fs = std::filesystem;

namespace spinel::files {

void notify_shell_desktop_apps_changed() {
    GError *err = nullptr;
    GDBusConnection *bus = g_bus_get_sync(G_BUS_TYPE_SESSION, nullptr, &err);
    if (err) g_error_free(err);
    if (bus) {
        g_dbus_connection_call(
            bus, "org.spinelos.shell", "/org/spinelos/shell", "org.gtk.Actions",
            "Activate",
            g_variant_new("(sava{sv})", "sync-desktop", nullptr, nullptr),
            nullptr, G_DBUS_CALL_FLAGS_NONE, 1000, nullptr, nullptr, nullptr);
        g_object_unref(bus);
    }
}

void run_appimage_once(GtkLabel *status_label, const fs::path &appimage_path) {
    std::error_code ec;
    auto st = fs::symlink_status(appimage_path, ec);
    if (!ec && (st.permissions() & fs::perms::owner_exec) == fs::perms::none) {
        fs::permissions(appimage_path,
                        st.permissions() | fs::perms::owner_exec | fs::perms::group_exec, ec);
    }
    spawn_argv_detached({appimage_path.string()});
    if (status_label) {
        gtk_label_set_text(status_label, ("正在运行 AppImage: " + appimage_path.filename().string()).c_str());
    }
}

void show_appimage_open_dialog(GtkWindow *parent,
                               GtkLabel *status_label,
                               const fs::path &appimage_path,
                               std::function<void()> on_changed) {
    GtkWindow *dlg = GTK_WINDOW(gtk_window_new());
    gtk_window_set_title(dlg, "打开 AppImage 应用");
    if (parent) gtk_window_set_transient_for(dlg, parent);
    gtk_window_set_modal(dlg, TRUE);
    gtk_window_set_default_size(dlg, 460, -1);
    gtk_widget_add_css_class(GTK_WIDGET(dlg), "sf-win");

    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 12);
    gtk_widget_set_margin_top(box, 18);
    gtk_widget_set_margin_bottom(box, 18);
    gtk_widget_set_margin_start(box, 18);
    gtk_widget_set_margin_end(box, 18);

    std::error_code ec;
    auto fsize = fs::file_size(appimage_path, ec);
    std::string friendly = derive_appimage_display_name(appimage_path);

    GtkWidget *title_row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
    GtkWidget *ico = gtk_image_new_from_icon_name("application-x-executable");
    gtk_image_set_pixel_size(GTK_IMAGE(ico), 32);
    gtk_widget_add_css_class(ico, "sf-ico-exec");
    GtkWidget *title_col = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
    GtkWidget *title_lbl = gtk_label_new(friendly.c_str());
    gtk_widget_add_css_class(title_lbl, "sf-ql-title");
    gtk_label_set_xalign(GTK_LABEL(title_lbl), 0.0f);
    std::string sub_str = appimage_path.filename().string();
    if (!ec) sub_str += "  ·  " + format_size(fsize);
    GtkWidget *sub_lbl = gtk_label_new(sub_str.c_str());
    gtk_widget_add_css_class(sub_lbl, "sf-muted");
    gtk_label_set_xalign(GTK_LABEL(sub_lbl), 0.0f);
    gtk_label_set_ellipsize(GTK_LABEL(sub_lbl), PANGO_ELLIPSIZE_MIDDLE);
    gtk_box_append(GTK_BOX(title_col), title_lbl);
    gtk_box_append(GTK_BOX(title_col), sub_lbl);
    gtk_box_append(GTK_BOX(title_row), ico);
    gtk_box_append(GTK_BOX(title_row), title_col);

    GtkWidget *desc = gtk_label_new(
        "安装到系统应用菜单会自动将此 AppImage 托管到 ~/.local/opt/spinel-appimages/，"
        "提取应用图标并注册到 Alt+Space 启动器，后续可一键卸载。");
    gtk_widget_add_css_class(desc, "sf-muted");
    gtk_label_set_xalign(GTK_LABEL(desc), 0.0f);
    gtk_label_set_wrap(GTK_LABEL(desc), TRUE);

    GtkWidget *name_lbl = gtk_label_new("应用名称");
    gtk_widget_set_halign(name_lbl, GTK_ALIGN_START);
    GtkWidget *name_entry = gtk_entry_new();
    gtk_widget_add_css_class(name_entry, "sf-entry");
    gtk_editable_set_text(GTK_EDITABLE(name_entry), friendly.c_str());

    GtkWidget *chk_launch = gtk_check_button_new_with_label("安装完成后立即启动应用");
    gtk_check_button_set_active(GTK_CHECK_BUTTON(chk_launch), TRUE);

    GtkWidget *btns = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    gtk_widget_set_halign(btns, GTK_ALIGN_END);
    gtk_widget_set_margin_top(btns, 4);

    GtkWidget *cancel_btn = gtk_button_new_with_label("取消");
    gtk_widget_add_css_class(cancel_btn, "sf-tool-btn");
    GtkWidget *once_btn = gtk_button_new_with_label("仅运行一次");
    gtk_widget_add_css_class(once_btn, "sf-tool-btn");
    GtkWidget *inst_btn = gtk_button_new_with_label("安装到系统应用菜单");
    gtk_widget_add_css_class(inst_btn, "sf-tool-btn");
    gtk_widget_add_css_class(inst_btn, "is-on");

    gtk_box_append(GTK_BOX(btns), cancel_btn);
    gtk_box_append(GTK_BOX(btns), once_btn);
    gtk_box_append(GTK_BOX(btns), inst_btn);

    gtk_box_append(GTK_BOX(box), title_row);
    gtk_box_append(GTK_BOX(box), desc);
    gtk_box_append(GTK_BOX(box), name_lbl);
    gtk_box_append(GTK_BOX(box), name_entry);
    gtk_box_append(GTK_BOX(box), chk_launch);
    gtk_box_append(GTK_BOX(box), btns);
    gtk_window_set_child(dlg, box);

    struct AppImgDlgCtx {
        GWeakRef parent_ref;
        GWeakRef status_ref;
        GtkWindow *dlg = nullptr;
        GtkWidget *name_entry = nullptr;
        GtkWidget *chk_launch = nullptr;
        fs::path path;
        std::function<void()> on_changed;

        AppImgDlgCtx(GtkWindow *p, GtkLabel *s, fs::path pt, std::function<void()> cb)
            : path(std::move(pt)), on_changed(std::move(cb)) {
            g_weak_ref_init(&parent_ref, p);
            g_weak_ref_init(&status_ref, s);
        }
        ~AppImgDlgCtx() {
            g_weak_ref_clear(&parent_ref);
            g_weak_ref_clear(&status_ref);
        }
    };

    auto *ctx = new AppImgDlgCtx(parent, status_label, appimage_path, std::move(on_changed));
    ctx->dlg = dlg;
    ctx->name_entry = name_entry;
    ctx->chk_launch = chk_launch;

    g_signal_connect(cancel_btn, "clicked", G_CALLBACK(+[](GtkButton *, gpointer d) {
        gtk_window_close(static_cast<AppImgDlgCtx *>(d)->dlg);
    }), ctx);

    g_signal_connect(once_btn, "clicked", G_CALLBACK(+[](GtkButton *, gpointer d) {
        auto *c = static_cast<AppImgDlgCtx *>(d);
        g_autoptr(GtkLabel) st = GTK_LABEL(g_weak_ref_get(&c->status_ref));
        fs::path target = c->path;
        gtk_window_close(c->dlg);
        run_appimage_once(st, target);
    }), ctx);

    auto on_install_clicked = +[](GtkButton *, gpointer d) {
        auto *c = static_cast<AppImgDlgCtx *>(d);
        std::string custom_name = trim_copy(gtk_editable_get_text(GTK_EDITABLE(c->name_entry)));
        bool launch_after = gtk_check_button_get_active(GTK_CHECK_BUTTON(c->chk_launch)) == TRUE;

        struct BgReq {
            GWeakRef parent_ref;
            GWeakRef status_ref;
            fs::path source;
            std::string custom_name;
            bool launch_after;
            std::function<void()> on_changed;

            BgReq(GtkWindow *p, GtkLabel *s, fs::path src, std::string name, bool launch, std::function<void()> cb)
                : source(std::move(src)), custom_name(std::move(name)), launch_after(launch), on_changed(std::move(cb)) {
                g_weak_ref_init(&parent_ref, p);
                g_weak_ref_init(&status_ref, s);
            }
            ~BgReq() {
                g_weak_ref_clear(&parent_ref);
                g_weak_ref_clear(&status_ref);
            }
        };

        g_autoptr(GtkWindow) pwin = GTK_WINDOW(g_weak_ref_get(&c->parent_ref));
        g_autoptr(GtkLabel) slbl = GTK_LABEL(g_weak_ref_get(&c->status_ref));
        if (slbl) {
            gtk_label_set_text(slbl, ("正在安装 AppImage: " + c->path.filename().string() + " …").c_str());
        }
        auto *req = new BgReq(pwin, slbl, c->path, custom_name, launch_after, c->on_changed);
        gtk_window_close(c->dlg);

        g_autoptr(GTask) task = g_task_new(nullptr, nullptr, +[](GObject *, GAsyncResult *res, gpointer) {
            auto *r = static_cast<BgReq *>(g_task_get_task_data(G_TASK(res)));
            g_autoptr(GError) err = nullptr;
            std::unique_ptr<AppImageInstallResult> out(
                static_cast<AppImageInstallResult *>(g_task_propagate_pointer(G_TASK(res), &err)));
            g_autoptr(GtkWindow) owner = GTK_WINDOW(g_weak_ref_get(&r->parent_ref));
            g_autoptr(GtkLabel) status = GTK_LABEL(g_weak_ref_get(&r->status_ref));
            if (!out || !out->ok) {
                std::string msg = out && !out->error.empty() ? out->error : "AppImage 安装失败。";
                if (status) gtk_label_set_text(status, ("AppImage 安装失败: " + msg).c_str());
                spinel_show_alert(owner, "安装 AppImage 失败", msg);
                return;
            }
            notify_shell_desktop_apps_changed();
            if (status) {
                gtk_label_set_text(status, ("已安装 AppImage 到应用菜单: " + out->app.name).c_str());
            }
            if (r->on_changed) r->on_changed();
            if (r->launch_after && !out->app.appimage_path.empty()) {
                spawn_argv_detached({out->app.appimage_path.string()});
            }
        }, nullptr);
        g_task_set_task_data(task, req, +[](gpointer p) { delete static_cast<BgReq *>(p); });
        g_task_run_in_thread(task, +[](GTask *t, gpointer, gpointer data, GCancellable *) {
            auto *r = static_cast<BgReq *>(data);
            auto *result = new AppImageInstallResult(install_appimage_managed(r->source, r->custom_name, false));
            g_task_return_pointer(t, result, +[](gpointer p) { delete static_cast<AppImageInstallResult *>(p); });
        });
    };
    g_signal_connect(inst_btn, "clicked", G_CALLBACK(on_install_clicked), ctx);

    g_signal_connect(dlg, "destroy", G_CALLBACK(+[](GtkWidget *, gpointer d) {
        delete static_cast<AppImgDlgCtx *>(d);
    }), ctx);

    gtk_window_present(dlg);
}

}  // namespace spinel::files
