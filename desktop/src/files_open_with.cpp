#include "files_open_with.hpp"
#include "common.hpp"
#include "file_associations.hpp"
#include "files_appimage.hpp"
#include "files_appimage_dialog.hpp"
#include "files_windows_actions.hpp"
#include "linux_pkg_window.hpp"
#include "spinel_dialog.hpp"
#include "wine_launcher.hpp"
#include "windows_runtime_window.hpp"

#include <memory>
#include <string>
#include <vector>

namespace fs = std::filesystem;

namespace spinel::files {
namespace {

bool is_wine_open_app(GAppInfo *app) {
    return app && g_strcmp0(g_app_info_get_id(app), wine_open_desktop_id) == 0;
}

bool is_pkg_install_app(GAppInfo *app) {
    return app && g_strcmp0(g_app_info_get_id(app), pkg_install_desktop_id) == 0;
}

bool launch_file_app(GtkApplication *app_inst,
                     GtkWindow *parent,
                     GtkLabel *status_label,
                     GAppInfo *app,
                     GFile *file) {
    if (is_wine_open_app(app)) {
        g_autofree char *path = g_file_get_path(file);
        if (!path) {
            spinel_show_alert(parent, "无法启动 Windows 程序", "请先将此文件复制到本地，再打开。");
            return false;
        }
        launch_files_windows_target(parent, status_label, path);
        return true;
    }
    if (is_pkg_install_app(app)) {
        g_autofree char *path = g_file_get_path(file);
        if (!path) {
            spinel_show_alert(parent, "无法安装软件包", "请先将此文件复制到本地再安装。");
            return false;
        }
        show_linux_pkg_install_window(app_inst, path);
        return true;
    }
    g_autoptr(GdkAppLaunchContext) context = parent
        ? gdk_display_get_app_launch_context(gtk_widget_get_display(GTK_WIDGET(parent)))
        : nullptr;
    if (context) {
        g_app_launch_context_setenv(G_APP_LAUNCH_CONTEXT(context), "XDG_CURRENT_DESKTOP", "SpinelOS:GNOME");
        for (const auto &kv : collect_active_proxy_envs()) {
            g_app_launch_context_setenv(G_APP_LAUNCH_CONTEXT(context), kv.first.c_str(), kv.second.c_str());
        }
    }
    GList files{file, nullptr, nullptr};
    g_autoptr(GError) error = nullptr;
    if (g_app_info_launch(app, &files, G_APP_LAUNCH_CONTEXT(context), &error)) return true;
    spinel_show_alert(parent, "无法打开文件", error->message);
    return false;
}

struct OpenWithDialog {
    GtkApplication *app = nullptr;
    GtkWindow *parent = nullptr;
    GtkLabel *status_label = nullptr;
    GFile *file = nullptr;
    FileOpenType type;
    GtkWindow *window = nullptr;
    GtkDropDown *apps_dropdown = nullptr;
    GtkCheckButton *set_default = nullptr;
    std::vector<GAppInfo *> apps;

    ~OpenWithDialog() {
        if (parent) g_object_remove_weak_pointer(G_OBJECT(parent), reinterpret_cast<gpointer *>(&parent));
        if (status_label) g_object_remove_weak_pointer(G_OBJECT(status_label), reinterpret_cast<gpointer *>(&status_label));
        if (file) g_object_unref(file);
        for (auto *app_info : apps) g_object_unref(app_info);
    }
};

void choose_file_app(GtkApplication *app_inst,
                     GtkWindow *parent,
                     GtkLabel *status_label,
                     GFile *file,
                     const FileOpenType &type,
                     GAppInfo *current_default) {
    auto dialog = std::make_unique<OpenWithDialog>();
    dialog->app = app_inst;
    dialog->parent = parent;
    dialog->status_label = status_label;
    dialog->file = G_FILE(g_object_ref(file));
    dialog->type = type;
    if (dialog->parent) g_object_add_weak_pointer(G_OBJECT(dialog->parent), reinterpret_cast<gpointer *>(&dialog->parent));
    if (dialog->status_label) g_object_add_weak_pointer(G_OBJECT(dialog->status_label), reinterpret_cast<gpointer *>(&dialog->status_label));

    auto add_app = [&](GAppInfo *app_info) {
        if (!app_info || (is_wine_open_app(app_info) && !type.windows_exe) ||
            (is_pkg_install_app(app_info) && !type.linux_pkg) ||
            (!g_app_info_supports_files(app_info) && !g_app_info_supports_uris(app_info))) return;
        for (auto *existing : dialog->apps) {
            if (g_app_info_equal(existing, app_info)) return;
        }
        dialog->apps.push_back(G_APP_INFO(g_object_ref(app_info)));
    };
    add_app(current_default);
    GList *recommended = g_app_info_get_recommended_for_type(type.content_type.c_str());
    for (auto *entry = recommended; entry; entry = entry->next) {
        auto *app_info = G_APP_INFO(entry->data);
        if (g_app_info_should_show(app_info) || is_wine_open_app(app_info) || is_pkg_install_app(app_info)) add_app(app_info);
    }
    g_list_free_full(recommended, g_object_unref);

    GList *all = g_app_info_get_all();
    for (auto *entry = all; entry; entry = entry->next) {
        auto *app_info = G_APP_INFO(entry->data);
        if (g_app_info_should_show(app_info)) add_app(app_info);
    }
    g_list_free_full(all, g_object_unref);
    if (dialog->apps.empty()) {
        spinel_show_alert(parent, "没有可用的打开方式", "系统里找不到可接收此文件的应用。");
        return;
    }

    auto *window = GTK_WINDOW(gtk_window_new());
    dialog->window = window;
    gtk_window_set_title(window, "打开方式");
    if (parent) gtk_window_set_transient_for(window, parent);
    gtk_window_set_destroy_with_parent(window, TRUE);
    gtk_window_set_modal(window, TRUE);
    gtk_window_set_default_size(window, 420, -1);
    gtk_widget_add_css_class(GTK_WIDGET(window), "sf-win");

    GtkWidget *content = gtk_box_new(GTK_ORIENTATION_VERTICAL, 12);
    gtk_widget_set_margin_start(content, 16);
    gtk_widget_set_margin_end(content, 16);
    gtk_widget_set_margin_top(content, 16);
    gtk_widget_set_margin_bottom(content, 16);
    gtk_window_set_child(window, content);
    g_autofree char *basename = g_file_get_basename(file);
    g_autofree char *file_name = g_filename_display_name(basename);
    GtkWidget *label = gtk_label_new(file_name);
    gtk_label_set_xalign(GTK_LABEL(label), 0.0f);
    gtk_label_set_ellipsize(GTK_LABEL(label), PANGO_ELLIPSIZE_MIDDLE);
    gtk_box_append(GTK_BOX(content), label);

    GtkStringList *names = gtk_string_list_new(nullptr);
    for (auto *app_info : dialog->apps) {
        std::string name = g_app_info_get_display_name(app_info);
        if (current_default && g_app_info_equal(app_info, current_default)) name += "（当前默认）";
        gtk_string_list_append(names, name.c_str());
    }
    dialog->apps_dropdown = GTK_DROP_DOWN(gtk_drop_down_new(G_LIST_MODEL(names), nullptr));
    gtk_drop_down_set_enable_search(dialog->apps_dropdown, TRUE);
    gtk_box_append(GTK_BOX(content), GTK_WIDGET(dialog->apps_dropdown));

    dialog->set_default = GTK_CHECK_BUTTON(gtk_check_button_new_with_label("始终使用所选应用打开这类文件"));
    gtk_widget_set_sensitive(GTK_WIDGET(dialog->set_default), type.can_set_default());
    gtk_box_append(GTK_BOX(content), GTK_WIDGET(dialog->set_default));

    GtkWidget *buttons = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    gtk_widget_set_halign(buttons, GTK_ALIGN_END);
    GtkWidget *cancel = gtk_button_new_with_label("取消");
    GtkWidget *open = gtk_button_new_with_label("打开");
    gtk_widget_add_css_class(cancel, "sf-tool-btn");
    gtk_widget_add_css_class(open, "sf-tool-btn");
    gtk_widget_add_css_class(open, "is-on");
    gtk_box_append(GTK_BOX(buttons), cancel);
    gtk_box_append(GTK_BOX(buttons), open);
    gtk_box_append(GTK_BOX(content), buttons);

    g_signal_connect_swapped(cancel, "clicked", G_CALLBACK(gtk_window_destroy), window);
    g_signal_connect(open, "clicked", G_CALLBACK(+[](GtkButton *, gpointer data) {
        auto *ctx = static_cast<OpenWithDialog *>(data);
        const auto selected = gtk_drop_down_get_selected(ctx->apps_dropdown);
        if (selected >= ctx->apps.size()) return;
        auto *app_info = ctx->apps[selected];
        if (gtk_check_button_get_active(ctx->set_default)) {
            g_autoptr(GError) error = nullptr;
            if (!ctx->type.set_default(app_info, &error)) {
                spinel_show_alert(ctx->parent, "无法保存默认应用", error->message);
                return;
            }
        }
        if (launch_file_app(ctx->app, ctx->parent, ctx->status_label, app_info, ctx->file)) {
            gtk_window_destroy(ctx->window);
        }
    }), dialog.get());
    g_object_set_data_full(G_OBJECT(window), "open-with-dialog", dialog.release(),
                          +[](gpointer data) { delete static_cast<OpenWithDialog *>(data); });
    gtk_window_set_default_widget(window, open);
    gtk_window_present(window);
}

}  // namespace

void open_terminal_at(const fs::path &dir) {
    fs::path target = (dir.empty() || dir == fs::path("spinel://computer")) ? fs::path(home_dir()) : dir;
    std::string term = has_executable("spinel-terminal") ? "spinel-terminal" : (has_executable("ptyxis") ? "ptyxis" : "foot");
    spawn_argv_detached({term, "--working-directory", target.string()});
}

void execute_file_direct(GtkLabel *status_label, const fs::path &p) {
    std::string dir = p.has_parent_path() ? p.parent_path().string() : home_dir();
    auto envs = collect_active_proxy_envs();
    envs.emplace_back("XDG_CURRENT_DESKTOP", "SpinelOS:GNOME");
    spawn_argv_detached({
        "sh", "-c", "cd \"$1\" && exec \"$2\"", "_", dir, p.string()
    }, envs);
    if (status_label) {
        gtk_label_set_text(status_label, ("已启动执行: " + p.filename().string()).c_str());
    }
}

void execute_file_in_terminal(const fs::path &p, bool force_bash) {
    std::string dir = p.has_parent_path() ? p.parent_path().string() : home_dir();
    std::string term = has_executable("spinel-terminal") ? "spinel-terminal" : (has_executable("ptyxis") ? "ptyxis" : "foot");
    if (force_bash) {
        spawn_argv_detached({
            term, "--working-directory", dir, "-e",
            "sh", "-c", "bash \"$1\"; echo \"\"; echo \"[执行结束，按回车关闭]\"; read _", "_", p.string()
        });
    } else {
        spawn_argv_detached({
            term, "--working-directory", dir, "-e",
            "sh", "-c", "\"$1\"; echo \"\"; echo \"[执行结束，按回车关闭]\"; read _", "_", p.string()
        });
    }
}

int run_external_wine(const fs::path &path) {
    g_autoptr(GError) error = nullptr;
    g_autoptr(GSubprocess) process = launch_windows_executable(path, &error);
    if (process && g_subprocess_wait_check(process, nullptr, &error)) return 0;
    if (!process && g_error_matches(error, G_IO_ERROR, G_IO_ERROR_NOT_INITIALIZED))
        return run_windows_runtime_dialog(path, true);
    if (!process && open_store_for_missing_wine(nullptr, error)) return 1;

    const bool program_exited = process && g_subprocess_get_if_exited(process);
    const int status = program_exited ? g_subprocess_get_exit_status(process) : 1;
    g_autofree char *name = g_filename_display_basename(path.c_str());
    const std::string title = program_exited ? "Windows 程序已退出" : "无法启动 Windows 程序";
    const std::string detail = std::string(name) + "\n" +
        (program_exited ? "退出代码 " + std::to_string(status) : std::string(error->message)) +
        "\n日志位于 " + spinel_state_dir() + "/apps.log";
    append_app_log("[Wine] " + std::string(error->message));
    g_printerr("%s\n%s\n", title.c_str(), detail.c_str());
    g_autofree char *body = g_markup_escape_text(detail.c_str(), -1);
    std::string output;
    int notification_status = 0;
    run_argv_capture({"notify-send", "--app-name=SpinelOS", "--icon=org.spinelos.WindowsApps",
                      "--", title, body}, output, notification_status);
    return status;
}

void open_files_item_action(GtkApplication *app,
                            GtkWindow *parent,
                            GtkLabel *status_label,
                            const fs::path &path,
                            bool choose_app,
                            std::function<void(const fs::path &)> on_navigate_dir) {
    std::error_code ec;
    if (fs::is_directory(path, ec)) {
        if (on_navigate_dir) on_navigate_dir(path);
        return;
    }

    g_autoptr(GFile) file = g_file_new_for_path(path.c_str());
    g_autoptr(GError) error = nullptr;
    const auto type = query_file_open_type(file, &error);
    if (!type) {
        spinel_show_alert(parent, "无法打开文件", error->message);
        return;
    }
    if (type->linux_pkg && !choose_app) {
        show_linux_pkg_install_window(app, path);
        return;
    }
    if (is_appimage_file(path) && !choose_app) {
        if (is_in_managed_appimages_dir(path)) {
            run_appimage_once(status_label, path);
        } else {
            show_appimage_open_dialog(parent, status_label, path);
        }
        return;
    }
    g_autoptr(GAppInfo) app_info = g_app_info_get_default_for_type(type->content_type.c_str(), false);
    if (is_wine_open_app(app_info) && !type->windows_exe) g_clear_object(&app_info);
    if (is_pkg_install_app(app_info) && !type->linux_pkg) g_clear_object(&app_info);
    if (choose_app || !app_info) {
        choose_file_app(app, parent, status_label, file, *type, app_info);
    } else {
        launch_file_app(app, parent, status_label, app_info, file);
    }
}

}  // namespace spinel::files
