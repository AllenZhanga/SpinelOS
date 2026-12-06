#include "windows_apps_window.hpp"
#include "files_theme.hpp"
#include "icon_resolver.hpp"
#include "spinel_dialog.hpp"
#include "wine_launcher.hpp"
#include "windows_runtime.hpp"
#include "windows_runtime_window.hpp"
#include "common.hpp"

#include <algorithm>
#include <memory>

namespace fs = std::filesystem;

namespace {

struct WindowState {
    GtkWindow *window;
    GtkListBox *list;
    GtkLabel *status;
    GtkWidget *refresh;
    GtkWidget *install;
    bool busy = false;
    bool refresh_requested = false;
    guint refresh_timer = 0;
    GFileMonitor *registry = nullptr;
    GCancellable *query_cancel = g_cancellable_new();

    ~WindowState() {
        g_cancellable_cancel(query_cancel); g_object_unref(query_cancel);
        if (refresh_timer) g_source_remove(refresh_timer);
        if (registry) {
            g_file_monitor_cancel(registry);
            g_object_unref(registry);
        }
    }
};

struct PendingAction {
    GWeakRef window;
    WineInstalledApp app;

    explicit PendingAction(GtkWindow *owner, WineInstalledApp target = {}) : app(std::move(target)) {
        g_weak_ref_init(&window, G_OBJECT(owner));
    }
    ~PendingAction() { g_weak_ref_clear(&window); }
};

struct AppRow {
    WindowState *state;
    WineInstalledApp app;
    WineShortcut shortcut;
};

constexpr auto state_key = "spinel-windows-apps";

void set_busy(WindowState &state, bool busy, const char *message) {
    state.busy = busy;
    gtk_widget_set_sensitive(GTK_WIDGET(state.list), !busy);
    gtk_widget_set_sensitive(state.refresh, !busy);
    gtk_label_set_text(state.status, message);
}

void show_error(GtkWindow *window, const char *title, const GError *error) {
    spinel_show_alert(window, title ? title : "操作失败", error ? error->message : "");
}

void watch_launch(GtkWindow *window, GSubprocess *process, const GError *error) {
    if (!process) {
        show_error(window, "无法启动 Windows 应用", error);
        return;
    }
    g_subprocess_wait_check_async(process, nullptr, +[](GObject *source, GAsyncResult *result, gpointer data) {
        std::unique_ptr<PendingAction> action(static_cast<PendingAction *>(data));
        g_autoptr(GError) error = nullptr;
        if (g_subprocess_wait_check_finish(G_SUBPROCESS(source), result, &error)) return;
        g_autoptr(GtkWindow) window = GTK_WINDOW(g_weak_ref_get(&action->window));
        if (window) show_error(window, "Windows 程序启动失败", error);
    }, new PendingAction(window));
}

void launch_target(GtkWindow *window, const fs::path &target, WineShortcut shortcut = {}) {
    run_windows_action(window, [target, shortcut](GCancellable *cancel, GError **error) {
        return shortcut.link.empty() ? launch_windows_executable(target, error, cancel)
                                     : launch_wine_shortcut(shortcut, error, cancel);
    }, [target](GtkWindow *window, GSubprocess *process, const GError *error) {
        if (!process && g_error_matches(error, G_IO_ERROR, G_IO_ERROR_NOT_INITIALIZED))
            show_windows_runtime_dialog(window, target, true);
        else watch_launch(window, process, error);
    });
}

void choose_executable(GtkWindow *window) {
    g_autoptr(GtkFileDialog) dialog = gtk_file_dialog_new();
    gtk_file_dialog_set_title(dialog, "选择要启动的 Windows 程序");
    const fs::path drive = spinel_wine_prefix() / "drive_c";
    g_autoptr(GFile) folder = g_file_new_for_path(drive.c_str());
    gtk_file_dialog_set_initial_folder(dialog, folder);
    g_autoptr(GtkFileFilter) filter = gtk_file_filter_new();
    for (const char *suffix : {"exe", "bat", "cmd", "msi", "lnk"}) gtk_file_filter_add_suffix(filter, suffix);
    gtk_file_dialog_set_default_filter(dialog, filter);
    gtk_file_dialog_open(dialog, window, nullptr, +[](GObject *source, GAsyncResult *result, gpointer data) {
        std::unique_ptr<PendingAction> action(static_cast<PendingAction *>(data));
        g_autoptr(GFile) file = gtk_file_dialog_open_finish(GTK_FILE_DIALOG(source), result, nullptr);
        g_autoptr(GtkWindow) window = GTK_WINDOW(g_weak_ref_get(&action->window));
        if (!file || !window) return;
        g_autofree char *path = g_file_get_path(file);
        if (!path) {
            g_autoptr(GError) error = g_error_new_literal(G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED,
                                                        "请先将此文件复制到本地，再打开。");
            show_error(window, "无法启动 Windows 程序", error);
            return;
        }
        launch_target(window, path);
    }, new PendingAction(window));
}

void refresh_apps(WindowState &state);

void schedule_refresh(WindowState &state) {
    state.refresh_requested = true;
    if (state.busy || state.refresh_timer) return;
    state.refresh_timer = g_timeout_add(300, +[](gpointer data) -> gboolean {
        auto &state = *static_cast<WindowState *>(data);
        state.refresh_timer = 0;
        if (!state.busy && state.refresh_requested) refresh_apps(state);
        return G_SOURCE_REMOVE;
    }, &state);
}

void watch_registry(WindowState &state) {
    if (state.registry) return;
    g_autoptr(GFile) directory = g_file_new_for_path(spinel_wine_prefix().c_str());
    state.registry = g_file_monitor_directory(directory, G_FILE_MONITOR_WATCH_MOVES, nullptr, nullptr);
    if (!state.registry) return;
    // Wine writes registry files by replacing them, so watch the containing directory.
    g_signal_connect(state.registry, "changed",
        G_CALLBACK(+[](GFileMonitor *, GFile *file, GFile *other, GFileMonitorEvent, gpointer data) {
            auto is_registry = [](GFile *candidate) {
                if (!candidate) return false;
                g_autofree char *name = g_file_get_basename(candidate);
                return g_strcmp0(name, "system.reg") == 0 || g_strcmp0(name, "user.reg") == 0;
            };
            if (is_registry(file) || is_registry(other)) schedule_refresh(*static_cast<WindowState *>(data));
        }), &state);
}

void confirm_uninstall(const AppRow &row) {
    auto target = row.app;
    if (!row.shortcut.link.empty()) target.target = row.shortcut.link;
    auto action = std::make_shared<PendingAction>(row.state->window, std::move(target));
    spinel_show_confirm(
        row.state->window,
        "卸载 " + row.app.name + "？",
        "将运行此应用自己的卸载程序。",
        "卸载",
        SpinelDialogTone::Danger,
        [action](bool confirmed) {
            if (!confirmed) return;
            g_autoptr(GtkWindow) window = GTK_WINDOW(g_weak_ref_get(&action->window));
            if (!window) return;
            auto &state = *static_cast<WindowState *>(g_object_get_data(G_OBJECT(window), state_key));
            if (state.busy) return;
            set_busy(state, true, "正在查询卸载环境…");
            run_windows_action(window, [action](GCancellable *cancel, GError **error) {
                return uninstall_wine_app(action->app.key, error, action->app.target, cancel);
            }, [action](GtkWindow *window, GSubprocess *process, const GError *error) {
                auto &state = *static_cast<WindowState *>(g_object_get_data(G_OBJECT(window), state_key));
                if (!process) {
                    set_busy(state, false, "无法开始卸载，可重试。");
                    if (state.refresh_requested) schedule_refresh(state);
                    show_error(window, "无法开始卸载", error); return;
                }
                set_busy(state, true, "正在打开卸载程序…");
                g_subprocess_wait_check_async(process, nullptr,
                    +[](GObject *source, GAsyncResult *result, gpointer data) {
                        std::unique_ptr<PendingAction> act(static_cast<PendingAction *>(data));
                        g_autoptr(GError) error = nullptr;
                        const bool success = g_subprocess_wait_check_finish(G_SUBPROCESS(source), result, &error);
                        g_autoptr(GtkWindow) window = GTK_WINDOW(g_weak_ref_get(&act->window));
                        if (!window) return;
                        auto &state = *static_cast<WindowState *>(g_object_get_data(G_OBJECT(window), state_key));
                        if (!success) show_error(window, "Windows 应用卸载失败", error);
                        set_busy(state, false, success ? "请按 Windows 卸载程序的提示操作。" : "卸载程序执行失败。");
                        if (state.refresh_requested) schedule_refresh(state);
                    }, new PendingAction(window, action->app));
            });
        });
}

void populate_rows(WindowState &state, const std::vector<WineInstalledApp> &apps, const std::vector<WineShortcut> &shortcuts) {
    gtk_list_box_remove_all(state.list);
    gtk_widget_set_visible(GTK_WIDGET(state.list), !apps.empty());
    for (const auto &app : apps) {
        const auto *shortcut = find_wine_app_shortcut(app, shortcuts);
        const bool unique_key = !app.key.empty() && g_utf8_validate(app.key.c_str(), app.key.size(), nullptr) &&
            std::ranges::count_if(apps, [&](const WineInstalledApp &other) {
                return other.prefix == app.prefix && g_ascii_strcasecmp(other.key.c_str(), app.key.c_str()) == 0;
            }) == 1;
        GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
        gtk_widget_add_css_class(row, "windows-app-row");
        auto *data = new AppRow{&state, app, shortcut ? *shortcut : WineShortcut{}};
        g_object_set_data_full(G_OBJECT(row), "app", data, +[](gpointer p) { delete static_cast<AppRow *>(p); });

        std::string icon_path;
        if (shortcut && !shortcut->icon.empty()) {
            icon_path = spinel::icons::resolve_icon_path(shortcut->icon);
        }
        if (icon_path.empty() && shortcut && !shortcut->link.empty() && !app.prefix.empty()) {
            icon_path = spinel::icons::resolve_windows_lnk_icon(shortcut->link, app.prefix / "drive_c");
        }
        if (icon_path.empty() && !app.display_icon.empty() && !app.prefix.empty()) {
            fs::path icon_src;
            int icon_idx = 0;
            if (spinel::icons::parse_windows_icon_spec(app.display_icon, app.prefix / "drive_c", icon_src, icon_idx)) {
                icon_path = spinel::icons::extract_windows_icon(icon_src, icon_idx);
            }
        }
        if (icon_path.empty() && !app.target.empty()) {
            icon_path = spinel::icons::extract_windows_icon(app.target, 0);
        }
        GtkWidget *image = !icon_path.empty() ? gtk_image_new_from_file(icon_path.c_str())
                                              : gtk_image_new_from_icon_name("application-x-executable");
        gtk_image_set_pixel_size(GTK_IMAGE(image), 28);
        gtk_box_append(GTK_BOX(row), image);

        GtkWidget *name = gtk_label_new(app.name.c_str());
        gtk_widget_add_css_class(name, "windows-app-name");
        gtk_label_set_xalign(GTK_LABEL(name), 0.0f);
        gtk_label_set_ellipsize(GTK_LABEL(name), PANGO_ELLIPSIZE_END);
        gtk_widget_set_tooltip_text(name, app.name.c_str());
        gtk_widget_set_hexpand(name, TRUE);
        gtk_box_append(GTK_BOX(row), name);

        const bool can_launch = shortcut || (app.key.empty() && !app.target.empty());
        GtkWidget *launch = gtk_button_new_with_label(can_launch ? "启动" : "选择程序…");
        gtk_widget_add_css_class(launch, "sf-tool-btn");
        if (!can_launch) gtk_widget_set_tooltip_text(launch, "此应用没有匹配的 Windows 快捷方式");
        g_signal_connect(launch, "clicked", G_CALLBACK(+[](GtkButton *, gpointer p) {
            const auto &row = *static_cast<AppRow *>(p);
            GtkWindow *window = row.state->window;
            if (row.shortcut.link.empty()) {
                if (row.app.key.empty() && !row.app.target.empty()) {
                    launch_target(window, row.app.target);
                    return;
                }
                choose_executable(window);
                return;
            }
            launch_target(window, row.shortcut.link, row.shortcut);
        }), data);
        gtk_box_append(GTK_BOX(row), launch);

        GtkWidget *runtime = gtk_button_new_from_icon_name("preferences-system-symbolic");
        gtk_widget_add_css_class(runtime, "sf-tool-btn");
        gtk_widget_set_tooltip_text(runtime, "兼容设置：为此应用选择 UMU、GE、DW 或 WE-Proton");
        gtk_accessible_update_property(GTK_ACCESSIBLE(runtime), GTK_ACCESSIBLE_PROPERTY_LABEL, "兼容设置", -1);
        gtk_widget_set_valign(runtime, GTK_ALIGN_CENTER);
        g_signal_connect(runtime, "clicked", G_CALLBACK(+[](GtkButton *, gpointer p) {
            const auto &row = *static_cast<AppRow *>(p);
            show_windows_runtime_dialog(row.state->window,
                row.shortcut.link.empty() ? row.app.target : row.shortcut.link);
        }), data);
        gtk_box_append(GTK_BOX(row), runtime);

        GtkWidget *remove = gtk_button_new_with_label("卸载");
        gtk_widget_add_css_class(remove, "sf-tool-danger");
        gtk_widget_set_sensitive(remove, unique_key);
        gtk_widget_set_visible(remove, !app.key.empty());
        if (!unique_key) gtk_widget_set_tooltip_text(remove, "请在 Windows 应用卸载面板里选择这条记录");
        g_signal_connect(remove, "clicked", G_CALLBACK(+[](GtkButton *, gpointer p) {
            confirm_uninstall(*static_cast<AppRow *>(p));
        }), data);
        gtk_box_append(GTK_BOX(row), remove);
        gtk_widget_set_valign(launch, GTK_ALIGN_CENTER);
        gtk_widget_set_valign(remove, GTK_ALIGN_CENTER);
        gtk_list_box_append(state.list, row);
    }
}

void refresh_apps(WindowState &state) {
    if (state.busy) return;
    state.refresh_requested = false;
    const bool wine_available = wine_is_available();
    gtk_widget_set_visible(state.install, TRUE);
    if (!wine_available) {
        gtk_list_box_remove_all(state.list);
        gtk_widget_set_visible(GTK_WIDGET(state.list), FALSE);
        set_busy(state, false, "缺少 Windows 兼容环境管理组件，请升级 SpinelOS。");
        return;
    }
    watch_registry(state);
    set_busy(state, true, "正在读取已安装应用…");
    struct Catalog { std::vector<WineInstalledApp> apps; std::vector<WineShortcut> shortcuts; };
    g_cancellable_reset(state.query_cancel);
    g_autoptr(GTask) query = g_task_new(nullptr, state.query_cancel,
        +[](GObject *, GAsyncResult *result, gpointer data) {
            std::unique_ptr<PendingAction> action(static_cast<PendingAction *>(data));
            g_autoptr(GError) error = nullptr;
            std::unique_ptr<Catalog> catalog(static_cast<Catalog *>(g_task_propagate_pointer(G_TASK(result), &error)));
            g_autoptr(GtkWindow) window = GTK_WINDOW(g_weak_ref_get(&action->window));
            if (!window) return;
            auto &state = *static_cast<WindowState *>(g_object_get_data(G_OBJECT(window), state_key));
            if (!catalog) {
                set_busy(state, false, error ? error->message : "无法读取已安装的 Windows 应用。");
                if (state.refresh_requested) schedule_refresh(state);
                return;
            }
            populate_rows(state, catalog->apps, catalog->shortcuts);
            const std::string message = catalog->apps.empty() ?
                "还没有安装 Windows 应用。可以在文件管理器里右键安装包，选择「运行 Windows 程序」。" :
                std::to_string(catalog->apps.size()) + " 个已安装应用";
            set_busy(state, false, message.c_str());
            if (state.refresh_requested) schedule_refresh(state);
        }, new PendingAction(state.window));
    g_task_run_in_thread(query, +[](GTask *task, gpointer, gpointer, GCancellable *cancel) {
        auto catalog = std::make_unique<Catalog>(); GError *error = nullptr;
        try {
            if (!list_wine_installed_apps(catalog->apps, &error, cancel)) { g_task_return_error(task, error); return; }
            catalog->shortcuts = list_wine_shortcuts(cancel, &error);
        } catch (const std::exception &failure) { g_set_error(&error, G_IO_ERROR, G_IO_ERROR_FAILED, "%s", failure.what()); }
        if (error) { g_task_return_error(task, error); return; }
        g_task_return_pointer(task, catalog.release(), +[](gpointer data) { delete static_cast<Catalog *>(data); });
    });
}

} // namespace

bool open_wine_store(GtkWindow *parent, GError **error) {
    g_autoptr(GdkAppLaunchContext) context = nullptr;
    g_autofree char *token = nullptr;
    if (parent) {
        context = gdk_display_get_app_launch_context(gtk_widget_get_display(GTK_WIDGET(parent)));
        token = g_app_launch_context_get_startup_notify_id(G_APP_LAUNCH_CONTEXT(context), nullptr, nullptr);
    } else if (gtk_init_check()) {
        // Preserve the activation token from the external MIME launch.
        G_GNUC_BEGIN_IGNORE_DEPRECATIONS
        token = g_strdup(gdk_display_get_startup_notification_id(gdk_display_get_default()));
        G_GNUC_END_IGNORE_DEPRECATIONS
    }

    const auto flags = static_cast<GSubprocessFlags>(G_SUBPROCESS_FLAGS_STDOUT_SILENCE |
                                                     G_SUBPROCESS_FLAGS_STDERR_SILENCE);
    g_autoptr(GSubprocessLauncher) launcher = g_subprocess_launcher_new(flags);
    if (token) g_subprocess_launcher_setenv(launcher, "DESKTOP_STARTUP_ID", token, TRUE);
    g_autoptr(GSubprocess) store = g_subprocess_launcher_spawn(launcher, error,
        "spinel-files", "--windows-runtime", nullptr);
    if (!store && context && token) g_app_launch_context_launch_failed(G_APP_LAUNCH_CONTEXT(context), token);
    return store != nullptr;
}

void show_windows_apps_window(GtkApplication *app) {
    if (GtkWindow *existing = gtk_application_get_active_window(app)) {
        gtk_window_present(existing);
        return;
    }
    auto *window = GTK_WINDOW(gtk_application_window_new(app));
    gtk_window_set_title(window, "Windows 应用");
    gtk_window_set_icon_name(window, "org.spinelos.WindowsApps");
    gtk_window_set_default_size(window, 600, 370);
    gtk_widget_add_css_class(GTK_WIDGET(window), "sf-win");

    GtkWidget *content = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_window_set_child(window, content);

    GtkWidget *header = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    gtk_widget_add_css_class(header, "sf-toolbar");
    auto *status = GTK_LABEL(gtk_label_new(nullptr));
    gtk_label_set_xalign(status, 0.0f);
    gtk_label_set_wrap(status, TRUE);
    gtk_widget_add_css_class(GTK_WIDGET(status), "sf-muted");
    gtk_widget_set_hexpand(GTK_WIDGET(status), TRUE);
    gtk_box_append(GTK_BOX(header), GTK_WIDGET(status));
    GtkWidget *install = gtk_button_new_with_label("兼容环境…");
    gtk_widget_add_css_class(install, "sf-tool-btn");
    gtk_widget_set_valign(install, GTK_ALIGN_CENTER);
    gtk_box_append(GTK_BOX(header), install);
    GtkWidget *refresh = gtk_button_new_with_label("刷新");
    gtk_widget_add_css_class(refresh, "sf-tool-btn");
    gtk_widget_set_valign(refresh, GTK_ALIGN_CENTER);
    gtk_box_append(GTK_BOX(header), refresh);
    gtk_box_append(GTK_BOX(content), header);

    GtkWidget *scroll = gtk_scrolled_window_new();
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroll), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
    gtk_widget_set_vexpand(scroll, TRUE);
    gtk_widget_set_margin_start(scroll, 26);
    gtk_widget_set_margin_end(scroll, 26);
    gtk_widget_set_margin_top(scroll, 22);
    gtk_widget_set_margin_bottom(scroll, 22);
    gtk_box_append(GTK_BOX(content), scroll);
    auto *list = GTK_LIST_BOX(gtk_list_box_new());
    gtk_widget_add_css_class(GTK_WIDGET(list), "windows-app-list");
    gtk_widget_set_valign(GTK_WIDGET(list), GTK_ALIGN_START);
    gtk_list_box_set_selection_mode(list, GTK_SELECTION_NONE);
    gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scroll), GTK_WIDGET(list));

    auto *state = new WindowState{window, list, status, refresh, install};
    g_signal_connect_swapped(window, "unrealize", G_CALLBACK(g_cancellable_cancel), state->query_cancel);
    g_object_set_data_full(G_OBJECT(window), state_key, state, +[](gpointer p) { delete static_cast<WindowState *>(p); });
    g_signal_connect(install, "clicked", G_CALLBACK(+[](GtkButton *, gpointer data) {
        auto &state = *static_cast<WindowState *>(data);
        g_autoptr(GError) error = nullptr;
        if (!open_wine_store(state.window, &error)) show_error(state.window, "无法打开应用商店", error);
    }), state);
    g_signal_connect(refresh, "clicked", G_CALLBACK(+[](GtkButton *, gpointer data) {
        refresh_apps(*static_cast<WindowState *>(data));
    }), state);
    g_signal_connect(window, "notify::is-active", G_CALLBACK(+[](GtkWindow *window, GParamSpec *, gpointer data) {
        if (gtk_window_is_active(window)) schedule_refresh(*static_cast<WindowState *>(data));
    }), state);
    bind_files_window_theme(window);
    refresh_apps(*state);
    gtk_window_present(window);
}
