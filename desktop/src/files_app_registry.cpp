#include "files_app_registry.hpp"
#include "common.hpp"
#include "files_ops.hpp"
#include "icon_resolver.hpp"
#include "spinel_dialog.hpp"

#include <fstream>
#include <sstream>
#include <string>

namespace fs = std::filesystem;

namespace spinel::files {
namespace {

void notify_shell_apps_changed() {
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

}  // namespace

fs::path user_desktop_entry_path(const fs::path &exe_path) {
    return fs::path(home_dir()) / ".local/share/applications" /
           ("spinelos-user-" + sanitize_app_slug(exe_path.filename().string()) + ".desktop");
}

void remove_from_app_center(GtkLabel *status_label, const fs::path &target) {
    std::error_code ec;
    fs::path desk = user_desktop_entry_path(target);
    fs::remove(desk, ec);
    fs::path apps_dir = fs::path(home_dir()) / ".local/share/applications";
    if (has_executable("update-desktop-database")) {
        std::string out;
        int rc = 1;
        run_argv_capture({"update-desktop-database", apps_dir.string()}, out, rc);
    }
    notify_shell_apps_changed();
    if (status_label) {
        gtk_label_set_text(status_label,
                           ("已从应用中心移除: " + target.filename().string()).c_str());
    }
}

void show_add_to_app_center_dialog(GtkWindow *parent,
                                   GtkLabel *status_label,
                                   const fs::path &target) {
    GtkWindow *dlg = GTK_WINDOW(gtk_window_new());
    gtk_window_set_title(dlg, "添加到应用中心与启动器");
    if (parent) gtk_window_set_transient_for(dlg, parent);
    gtk_window_set_modal(dlg, TRUE);
    gtk_window_set_default_size(dlg, 430, -1);
    gtk_widget_add_css_class(GTK_WIDGET(dlg), "sf-win");

    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 10);
    gtk_widget_set_margin_top(box, 16);
    gtk_widget_set_margin_bottom(box, 16);
    gtk_widget_set_margin_start(box, 16);
    gtk_widget_set_margin_end(box, 16);

    GtkWidget *name_lbl = gtk_label_new("应用名称");
    gtk_widget_set_halign(name_lbl, GTK_ALIGN_START);
    GtkWidget *name_entry = gtk_entry_new();
    gtk_widget_add_css_class(name_entry, "sf-entry");
    gtk_editable_set_text(GTK_EDITABLE(name_entry), guess_friendly_app_name(target).c_str());

    GtkWidget *scheme_lbl = gtk_label_new("URL 协议（选填，例如 antigravity，用于浏览器登录回调）");
    gtk_widget_set_halign(scheme_lbl, GTK_ALIGN_START);
    gtk_widget_add_css_class(scheme_lbl, "sf-muted");
    GtkWidget *scheme_entry = gtk_entry_new();
    gtk_widget_add_css_class(scheme_entry, "sf-entry");
    gtk_entry_set_placeholder_text(GTK_ENTRY(scheme_entry), "留空则只创建普通应用快捷方式");

    GtkWidget *term_chk = gtk_check_button_new_with_label("在终端中运行（CLI 脚本或命令行程序勾选）");
    std::string ext_low = to_lower_copy(target.extension().string());
    if (ext_low == ".sh") gtk_check_button_set_active(GTK_CHECK_BUTTON(term_chk), TRUE);

    GtkWidget *btns = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    gtk_widget_set_halign(btns, GTK_ALIGN_END);
    GtkWidget *cancel_btn = gtk_button_new_with_label("取消");
    gtk_widget_add_css_class(cancel_btn, "sf-tool-btn");
    GtkWidget *ok_btn = gtk_button_new_with_label("添加到应用中心");
    gtk_widget_add_css_class(ok_btn, "sf-tool-btn");
    gtk_widget_add_css_class(ok_btn, "is-on");
    gtk_box_append(GTK_BOX(btns), cancel_btn);
    gtk_box_append(GTK_BOX(btns), ok_btn);

    gtk_box_append(GTK_BOX(box), name_lbl);
    gtk_box_append(GTK_BOX(box), name_entry);
    gtk_box_append(GTK_BOX(box), scheme_lbl);
    gtk_box_append(GTK_BOX(box), scheme_entry);
    gtk_box_append(GTK_BOX(box), term_chk);
    gtk_box_append(GTK_BOX(box), btns);
    gtk_window_set_child(dlg, box);

    struct AddAppCtx {
        GtkWindow *parent = nullptr;
        GtkLabel *status_label = nullptr;
        GtkWindow *dlg = nullptr;
        GtkWidget *name_entry = nullptr;
        GtkWidget *scheme_entry = nullptr;
        GtkWidget *term_chk = nullptr;
        fs::path target;
    };
    auto *ctx = new AddAppCtx{parent, status_label, dlg, name_entry, scheme_entry, term_chk, target};
    if (parent) g_object_add_weak_pointer(G_OBJECT(parent), reinterpret_cast<gpointer *>(&ctx->parent));
    if (status_label) g_object_add_weak_pointer(G_OBJECT(status_label), reinterpret_cast<gpointer *>(&ctx->status_label));

    g_signal_connect(cancel_btn, "clicked", G_CALLBACK(+[](GtkButton *, gpointer d) {
        gtk_window_close(static_cast<AddAppCtx *>(d)->dlg);
    }), ctx);

    auto submit_cb = +[](GtkWidget *, gpointer d) {
        auto *c = static_cast<AddAppCtx *>(d);
        std::string app_name = trim_copy(gtk_editable_get_text(GTK_EDITABLE(c->name_entry)));
        if (app_name.empty()) app_name = guess_friendly_app_name(c->target);
        for (char &ch : app_name) {
            if (ch == '\n' || ch == '\r') ch = ' ';
        }
        std::string scheme = sanitize_url_scheme(gtk_editable_get_text(GTK_EDITABLE(c->scheme_entry)));
        bool in_term = gtk_check_button_get_active(GTK_CHECK_BUTTON(c->term_chk)) == TRUE;

        std::error_code ec;
        auto st = fs::symlink_status(c->target, ec);
        if (!ec) {
            fs::permissions(c->target, st.permissions() | fs::perms::owner_exec | fs::perms::group_exec, ec);
        }

        fs::path apps_dir = fs::path(home_dir()) / ".local/share/applications";
        fs::create_directories(apps_dir, ec);
        fs::path desk_path = user_desktop_entry_path(c->target);
        std::string desk_id = desk_path.filename().string();

        std::string exe_str = c->target.string();
        std::string quoted_exe;
        quoted_exe.reserve(exe_str.size() + 4);
        quoted_exe += '"';
        for (char ch : exe_str) {
            if (ch == '"' || ch == '\\') quoted_exe += '\\';
            quoted_exe += ch;
        }
        quoted_exe += '"';

        std::string slug = sanitize_app_slug(c->target.filename().string());
        std::string icon = spinel::icons::resolve_executable_nearby_icon(c->target, slug);
        if (icon.empty()) icon = "application-x-executable";
        std::ostringstream oss;
        oss << "[Desktop Entry]\n"
            << "Name=" << app_name << "\n"
            << "Exec=" << quoted_exe << " %U\n"
            << "Path=" << c->target.parent_path().string() << "\n"
            << "Icon=" << icon << "\n"
            << "Terminal=" << (in_term ? "true" : "false") << "\n"
            << "Type=Application\n"
            << "Categories=Utility;Application;\n"
            << "StartupWMClass=" << app_name << "\n";
        if (!scheme.empty()) {
            oss << "MimeType=x-scheme-handler/" << scheme << ";\n";
        }

        std::ofstream ofs(desk_path);
        bool ok = ofs.is_open();
        if (ok) {
            ofs << oss.str();
            ofs.close();
        }
        GtkWindow *owner_parent = c->parent;
        GtkLabel *owner_status = c->status_label;
        gtk_window_close(c->dlg);

        if (!ok) {
            spinel_show_alert(owner_parent, "注册快捷方式失败", "无法写入 " + desk_path.string());
            return;
        }

        if (has_executable("update-desktop-database")) {
            std::string out;
            int rc = 1;
            run_argv_capture({"update-desktop-database", apps_dir.string()}, out, rc);
        }
        if (!scheme.empty() && has_executable("xdg-mime")) {
            std::string out;
            int rc = 1;
            run_argv_capture({"xdg-mime", "default", desk_id, "x-scheme-handler/" + scheme}, out, rc);
        }
        notify_shell_apps_changed();
        if (owner_status) {
            std::string msg = "已添加到应用中心与 Alt+Space 启动器: " + app_name;
            if (!scheme.empty()) msg += "（已绑定 " + scheme + "://）";
            gtk_label_set_text(owner_status, msg.c_str());
        }
    };

    g_signal_connect(ok_btn, "clicked", G_CALLBACK(submit_cb), ctx);
    g_signal_connect(name_entry, "activate", G_CALLBACK(submit_cb), ctx);
    g_signal_connect(scheme_entry, "activate", G_CALLBACK(submit_cb), ctx);
    g_signal_connect(dlg, "destroy", G_CALLBACK(+[](GtkWidget *, gpointer d) {
        auto *c = static_cast<AddAppCtx *>(d);
        if (c->parent) g_object_remove_weak_pointer(G_OBJECT(c->parent), reinterpret_cast<gpointer *>(&c->parent));
        if (c->status_label) g_object_remove_weak_pointer(G_OBJECT(c->status_label), reinterpret_cast<gpointer *>(&c->status_label));
        delete c;
    }), ctx);

    gtk_window_present(dlg);
    gtk_widget_grab_focus(name_entry);
}

}  // namespace spinel::files
