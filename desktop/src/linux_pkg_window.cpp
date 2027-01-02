#include "linux_pkg_window.hpp"
#include "common.hpp"
#include "file_associations.hpp"
#include "files_appimage.hpp"
#include "files_appimage_dialog.hpp"
#include "files_theme.hpp"
#include "spinel_dialog.hpp"
#include "app_management.hpp"
#include "process_task.hpp"

#include <gio/gio.h>
#include <gio/gdesktopappinfo.h>

#include <memory>
#include <sstream>
#include <string>
#include <vector>

namespace fs = std::filesystem;

namespace {

std::string resolve_spinel_pkg_bin() {
    g_autofree char *found = g_find_program_in_path("spinel-pkg");
    if (found && *found) return found;
    std::error_code ec;
    if (fs::exists("/usr/local/bin/spinel-pkg", ec)) return "/usr/local/bin/spinel-pkg";
    return "spinel-pkg";
}

gboolean pulse_progress_cb(gpointer data) {
    auto *bar = GTK_PROGRESS_BAR(data);
    if (!GTK_IS_PROGRESS_BAR(bar)) return G_SOURCE_REMOVE;
    gtk_progress_bar_pulse(bar);
    return G_SOURCE_CONTINUE;
}

struct InstallState {
    GtkApplication *app = nullptr;
    GtkWindow *window = nullptr;
    GtkLabel *status = nullptr;
    GtkProgressBar *progress = nullptr;
    GtkTextView *log_view = nullptr;
    GtkButton *action_btn = nullptr;
    GSubprocess *proc = nullptr;
    GDataInputStream *stream = nullptr;
    GCancellable *cancellable = nullptr;
    guint pulse_id = 0;
    bool running = false;
    bool cancelled = false;

    ~InstallState() {
        if (pulse_id) {
            g_source_remove(pulse_id);
            pulse_id = 0;
        }
        if (cancellable) {
            g_cancellable_cancel(cancellable);
            g_object_unref(cancellable);
            cancellable = nullptr;
        }
        if (stream) {
            g_object_unref(stream);
            stream = nullptr;
        }
        if (proc) {
            g_object_unref(proc);
            proc = nullptr;
        }
    }
};

struct InstallRef {
    std::shared_ptr<InstallState> st;
};

constexpr auto kInstallKey = "spinel-linux-pkg-install";

void append_log_line(InstallState *st, const std::string &line) {
    if (!st || !st->window || !st->log_view) return;
    GtkTextBuffer *buf = gtk_text_view_get_buffer(st->log_view);
    GtkTextIter end;
    gtk_text_buffer_get_end_iter(buf, &end);
    std::string text = line + "\n";
    gtk_text_buffer_insert(buf, &end, text.c_str(), static_cast<gint>(text.size()));
    gtk_text_buffer_get_end_iter(buf, &end);
    gtk_text_view_scroll_to_iter(st->log_view, &end, 0.0, FALSE, 0.0, 1.0);
}

void read_next_log_line(const std::shared_ptr<InstallState> &st);

void on_log_line_ready(GObject *src, GAsyncResult *res, gpointer data) {
    std::unique_ptr<InstallRef> ref(static_cast<InstallRef *>(data));
    const auto &st = ref->st;
    g_autoptr(GError) err = nullptr;
    gsize len = 0;
    g_autofree char *line = g_data_input_stream_read_line_finish_utf8(G_DATA_INPUT_STREAM(src), res, &len, &err);
    if (!st || !st->window) return;
    if (line) {
        append_log_line(st.get(), line);
        read_next_log_line(st);
    }
}

void read_next_log_line(const std::shared_ptr<InstallState> &st) {
    if (!st || !st->window || !st->stream) return;
    g_data_input_stream_read_line_async(
        st->stream, G_PRIORITY_DEFAULT, st->cancellable, on_log_line_ready, new InstallRef{st});
}

void finish_install_ui(InstallState *st, bool ok, const std::string &msg) {
    if (!st || !st->window) return;
    st->running = false;
    if (st->pulse_id) {
        g_source_remove(st->pulse_id);
        st->pulse_id = 0;
    }
    if (st->progress) {
        gtk_progress_bar_set_fraction(st->progress, ok ? 1.0 : 0.0);
    }
    if (st->status) {
        gtk_label_set_text(st->status, msg.c_str());
    }
    if (st->action_btn) {
        gtk_button_set_label(st->action_btn, "关闭");
    }
}

struct InstalledPkg {
    std::string distro;
    std::string pkg;
    std::string desktops;
    std::string source;
    std::string installed_at;
};

std::vector<InstalledPkg> query_installed_pkgs() {
    std::vector<InstalledPkg> res;
    std::string out;
    int rc = 1;
    if (!run_argv_capture({resolve_spinel_pkg_bin(), "list"}, out, rc) || rc != 0) return res;
    for (const auto &line : split_lines(out)) {
        if (line.empty()) continue;
        std::vector<std::string> cols;
        std::stringstream ss(line);
        std::string item;
        while (std::getline(ss, item, '\t')) cols.push_back(item);
        if (cols.size() >= 2) {
            InstalledPkg p;
            p.distro = cols[0];
            p.pkg = cols[1];
            if (cols.size() > 2) p.desktops = cols[2];
            if (cols.size() > 3) p.source = cols[3];
            if (cols.size() > 4) p.installed_at = cols[4];
            res.push_back(std::move(p));
        }
    }
    return res;
}

struct ManagerState {
    GtkApplication *app = nullptr;
    GtkWindow *window = nullptr;
    GtkListBox *list = nullptr;
    GtkLabel *status = nullptr;
    GtkWidget *refresh_btn = nullptr;
    GtkWidget *install_btn = nullptr;
    bool busy = false;
};

struct WeakWindowCtx {
    GWeakRef win;
    InstalledPkg pkg;
    explicit WeakWindowCtx(GtkWindow *w, InstalledPkg target = {}) : pkg(std::move(target)) {
        g_weak_ref_init(&win, G_OBJECT(w));
    }
    ~WeakWindowCtx() { g_weak_ref_clear(&win); }
};

constexpr auto kManagerKey = "spinel-linux-pkgs-mgr";

void refresh_manager_list(ManagerState *ms);

struct UninstallRowCtx {
    ManagerState *ms = nullptr;
    InstalledPkg pkg;
};

void set_manager_busy(ManagerState *ms, bool busy, const std::string &msg) {
    if (!ms) return;
    ms->busy = busy;
    if (ms->list) gtk_widget_set_sensitive(GTK_WIDGET(ms->list), !busy);
    if (ms->refresh_btn) gtk_widget_set_sensitive(ms->refresh_btn, !busy);
    if (ms->install_btn) gtk_widget_set_sensitive(ms->install_btn, !busy);
    if (ms->status) gtk_label_set_text(ms->status, msg.c_str());
}

void on_uninstall_btn_clicked(GtkButton *, gpointer d) {
    auto *c = static_cast<UninstallRowCtx *>(d);
    if (!c || !c->ms || c->ms->busy) return;
    auto cc = std::make_shared<WeakWindowCtx>(c->ms->window, c->pkg);
    spinel_show_confirm(
        c->ms->window,
        "卸载 " + c->pkg.pkg + "？",
        "将从兼容容器中移除该软件包并清理桌面快捷方式。",
        "卸载",
        SpinelDialogTone::Danger,
        [cc](bool confirmed) {
            if (!confirmed) return;
            g_autoptr(GtkWindow) win = GTK_WINDOW(g_weak_ref_get(&cc->win));
            if (!win) return;
            auto *ms = static_cast<ManagerState *>(g_object_get_data(G_OBJECT(win), kManagerKey));
            if (!ms || ms->busy) return;
            set_manager_busy(ms, true, "正在卸载 " + cc->pkg.pkg + " …");

            g_autoptr(GSubprocessLauncher) launcher = g_subprocess_launcher_new(
                static_cast<GSubprocessFlags>(G_SUBPROCESS_FLAGS_STDOUT_SILENCE | G_SUBPROCESS_FLAGS_STDERR_MERGE));
            std::string bin = resolve_spinel_pkg_bin();
            g_autoptr(GError) err = nullptr;
            g_autoptr(GSubprocess) proc = g_subprocess_launcher_spawn(
                launcher, &err, bin.c_str(), "uninstall", cc->pkg.distro.c_str(), cc->pkg.pkg.c_str(), nullptr);
            if (!proc) {
                set_manager_busy(ms, false, err ? err->message : "卸载启动失败");
                return;
            }
            auto *done_ctx = new WeakWindowCtx(win, cc->pkg);
            g_subprocess_wait_check_async(proc, nullptr, +[](GObject *s, GAsyncResult *r, gpointer ud2) {
                std::unique_ptr<WeakWindowCtx> dc(static_cast<WeakWindowCtx *>(ud2));
                g_autoptr(GError) werr = nullptr;
                bool ok = g_subprocess_wait_check_finish(G_SUBPROCESS(s), r, &werr);
                g_autoptr(GtkWindow) w = GTK_WINDOW(g_weak_ref_get(&dc->win));
                if (!w) return;
                auto *m = static_cast<ManagerState *>(g_object_get_data(G_OBJECT(w), kManagerKey));
                if (!m) return;
                set_manager_busy(m, false, ok ? ("已卸载 " + dc->pkg.pkg) : "卸载失败，请检查日志。");
                refresh_manager_list(m);
            }, done_ctx);
        });
}

struct EntryCtx {
    std::shared_ptr<WeakWindowCtx> owner;
    std::string path;
};

void on_open_entry(GtkButton *, gpointer data) {
    auto *ctx = static_cast<EntryCtx *>(data);
    g_autoptr(GtkWindow) window = GTK_WINDOW(g_weak_ref_get(&ctx->owner->win));
    if (!window) return;
    g_autoptr(GDesktopAppInfo) entry = g_desktop_app_info_new_from_filename(ctx->path.c_str());
    g_autoptr(GError) error = nullptr;
    if (!entry || !g_app_info_launch(G_APP_INFO(entry), nullptr, nullptr, &error))
        spinel_show_alert(window, "无法打开应用", error ? error->message : "应用入口已失效，请修复后重试。");
}

GtkWidget *icon_button(const char *icon, const char *description, bool danger = false) {
    auto *button = gtk_button_new_from_icon_name(icon);
    gtk_widget_add_css_class(button, danger ? "sf-tool-danger" : "sf-tool-btn");
    gtk_widget_set_tooltip_text(button, description);
    gtk_accessible_update_property(GTK_ACCESSIBLE(button), GTK_ACCESSIBLE_PROPERTY_LABEL, description, -1);
    gtk_widget_set_valign(button, GTK_ALIGN_CENTER);
    return button;
}

void on_repair_entry(GtkButton *, gpointer data) {
    auto *ctx = static_cast<UninstallRowCtx *>(data);
    if (!ctx || !ctx->ms || ctx->ms->busy) return;
    auto owner = std::make_shared<WeakWindowCtx>(ctx->ms->window, ctx->pkg);
    auto *ms = ctx->ms;
    set_manager_busy(ms, true, "正在修复应用入口 …");
    spinel::process::Options options;
    options.argv = {resolve_spinel_pkg_bin(), "export", ctx->pkg.distro, ctx->pkg.pkg};
    options.timeout_ms = 60000;
    options.output_limit = 8192;
    options.keep_output_tail = true;
    options.own_process_group = true;
    options.application = G_APPLICATION(ms->app);
    g_autoptr(GError) error = nullptr;
    if (!spinel::process::start(options, {}, [owner](spinel::process::Result result) {
        g_autoptr(GtkWindow) window = GTK_WINDOW(g_weak_ref_get(&owner->win));
        if (!window || !gtk_widget_get_realized(GTK_WIDGET(window))) return;
        auto *state = static_cast<ManagerState *>(g_object_get_data(G_OBJECT(window), kManagerKey));
        if (!state) return;
        set_manager_busy(state, false, "");
        refresh_manager_list(state);
        const bool partial = result.ok() && result.err.find("[WARN]") != std::string::npos;
        gtk_label_set_text(state->status, result.ok()
            ? (partial ? "部分入口已修复，仍有入口导出失败。" : "应用入口已修复，可在此打开或通过 Alt+Space 搜索。")
            : "入口修复失败，安装的软件和个人数据保留。");
        if (partial) {
            g_autofree char *valid = g_utf8_make_valid(result.err.c_str(), -1);
            spinel_show_alert(window, "部分入口未能导出", valid);
        }
        if (!result.ok()) {
            std::string detail = result.err.empty() ? result.message : result.err;
            g_autofree char *valid = g_utf8_make_valid(detail.c_str(), -1);
            spinel_show_alert(window, "无法修复应用入口", valid);
        }
    }, &error)) set_manager_busy(ms, false, error ? error->message : "无法启动入口修复。");
}

void populate_manager_rows(ManagerState *ms,
                           const std::vector<InstalledPkg> &pkgs,
                           const std::vector<spinel::files::ManagedAppImage> &appimages) {
    if (!ms || !ms->list) return;
    gtk_list_box_remove_all(ms->list);
    gtk_widget_set_visible(GTK_WIDGET(ms->list), !pkgs.empty() || !appimages.empty());
    for (const auto &ai : appimages) {
        GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
        gtk_widget_add_css_class(row, "windows-app-row");

        GtkWidget *icon = gtk_image_new_from_icon_name("application-x-executable");
        std::error_code iec;
        if (!ai.icon_path.empty() && fs::is_regular_file(ai.icon_path, iec)) {
            gtk_image_set_from_file(GTK_IMAGE(icon), ai.icon_path.c_str());
        }
        gtk_image_set_pixel_size(GTK_IMAGE(icon), 28);
        gtk_box_append(GTK_BOX(row), icon);

        GtkWidget *col = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
        gtk_widget_set_hexpand(col, TRUE);
        std::string title_txt = ai.name + "  [AppImage]";
        GtkWidget *name_lbl = gtk_label_new(title_txt.c_str());
        gtk_widget_add_css_class(name_lbl, "windows-app-name");
        gtk_label_set_xalign(GTK_LABEL(name_lbl), 0.0f);
        gtk_label_set_ellipsize(GTK_LABEL(name_lbl), PANGO_ELLIPSIZE_END);

        GtkWidget *sub_lbl = gtk_label_new(ai.appimage_path.c_str());
        gtk_widget_add_css_class(sub_lbl, "sf-muted");
        gtk_label_set_xalign(GTK_LABEL(sub_lbl), 0.0f);
        gtk_label_set_ellipsize(GTK_LABEL(sub_lbl), PANGO_ELLIPSIZE_MIDDLE);

        gtk_box_append(GTK_BOX(col), name_lbl);
        gtk_box_append(GTK_BOX(col), sub_lbl);
        gtk_box_append(GTK_BOX(row), col);

        struct AppImgRowCtx {
            ManagerState *ms;
            spinel::files::ManagedAppImage app;
        };
        auto *actx = new AppImgRowCtx{ms, ai};
        g_object_set_data_full(G_OBJECT(row), "appimg-ctx", actx, +[](gpointer d) {
            delete static_cast<AppImgRowCtx *>(d);
        });

        auto *open_btn = icon_button("system-run-symbolic", "打开 AppImage 应用");
        g_signal_connect(open_btn, "clicked", G_CALLBACK(+[](GtkButton *, gpointer d) {
            auto *c = static_cast<AppImgRowCtx *>(d);
            if (!c || c->app.appimage_path.empty()) return;
            spinel::files::run_appimage_once(c->ms ? c->ms->status : nullptr, c->app.appimage_path);
        }), actx);
        gtk_box_append(GTK_BOX(row), open_btn);

        auto *rm_btn = icon_button("user-trash-symbolic", "卸载托管 AppImage 与桌面入口", true);
        g_signal_connect(rm_btn, "clicked", G_CALLBACK(+[](GtkButton *, gpointer d) {
            auto *c = static_cast<AppImgRowCtx *>(d);
            if (!c || !c->ms || !c->ms->window) return;
            ManagerState *state = c->ms;
            spinel::files::ManagedAppImage app = c->app;
            spinel_show_confirm(
                state->window,
                "卸载 AppImage 应用 " + app.name + "？",
                "将移除托管的 AppImage 本体与桌面快捷方式，不删除应用在主目录中产生的个人数据。",
                "卸载",
                SpinelDialogTone::Danger,
                [state, app](bool ok) {
                    if (!ok) return;
                    std::string err;
                    if (!spinel::files::uninstall_managed_appimage(app, err)) {
                        spinel_show_alert(state->window, "卸载失败", err);
                        return;
                    }
                    spinel::files::notify_shell_desktop_apps_changed();
                    refresh_manager_list(state);
                });
        }), actx);
        gtk_box_append(GTK_BOX(row), rm_btn);
        gtk_list_box_append(ms->list, row);
    }
    for (const auto &p : pkgs) {
        const auto paths = container_desktop_paths(p.distro, p.desktops,
            {fs::path(g_get_user_data_dir()) / "applications", fs::path(home_dir()) / ".local/share/applications"});
        g_autoptr(GDesktopAppInfo) first = paths.empty() ? nullptr : g_desktop_app_info_new_from_filename(paths.front().c_str());
        GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
        gtk_widget_add_css_class(row, "windows-app-row");

        GtkWidget *icon = gtk_image_new_from_icon_name("package-x-generic");
        if (first && g_app_info_get_icon(G_APP_INFO(first)))
            gtk_image_set_from_gicon(GTK_IMAGE(icon), g_app_info_get_icon(G_APP_INFO(first)));
        gtk_image_set_pixel_size(GTK_IMAGE(icon), 28);
        gtk_box_append(GTK_BOX(row), icon);

        GtkWidget *col = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
        gtk_widget_set_hexpand(col, TRUE);
        std::string title_txt = p.pkg + (p.distro == "ubuntu" ? "  [Ubuntu .deb]" : "  [Fedora .rpm]");
        GtkWidget *name_lbl = gtk_label_new(title_txt.c_str());
        gtk_widget_add_css_class(name_lbl, "windows-app-name");
        gtk_label_set_xalign(GTK_LABEL(name_lbl), 0.0f);
        gtk_label_set_ellipsize(GTK_LABEL(name_lbl), PANGO_ELLIPSIZE_END);

        std::string sub_txt = paths.empty()
            ? ("尚无可用入口，请尝试修复 · " + p.source)
            : ("已导出快捷方式: " + p.desktops);
        GtkWidget *sub_lbl = gtk_label_new(sub_txt.c_str());
        gtk_widget_add_css_class(sub_lbl, "sf-muted");
        gtk_label_set_xalign(GTK_LABEL(sub_lbl), 0.0f);
        gtk_label_set_ellipsize(GTK_LABEL(sub_lbl), PANGO_ELLIPSIZE_END);

        gtk_box_append(GTK_BOX(col), name_lbl);
        gtk_box_append(GTK_BOX(col), sub_lbl);
        gtk_box_append(GTK_BOX(row), col);

        auto *ctx = new UninstallRowCtx{ms, p};
        g_object_set_data_full(G_OBJECT(row), "pkg-ctx", ctx, +[](gpointer d) { delete static_cast<UninstallRowCtx *>(d); });
        auto owner = std::make_shared<WeakWindowCtx>(ms->window, p);
        if (paths.size() <= 1) {
            auto *open = icon_button("system-run-symbolic", "打开应用");
            gtk_widget_set_sensitive(open, first && !g_desktop_app_info_get_is_hidden(first));
            auto *entry = new EntryCtx{owner, paths.empty() ? "" : paths.front().string()};
            g_signal_connect_data(open, "clicked", G_CALLBACK(on_open_entry), entry,
                +[](gpointer d, GClosure *) { delete static_cast<EntryCtx *>(d); }, GConnectFlags(0));
            gtk_box_append(GTK_BOX(row), open);
        } else {
            auto *menu = gtk_menu_button_new();
            gtk_menu_button_set_icon_name(GTK_MENU_BUTTON(menu), "system-run-symbolic");
            gtk_widget_set_tooltip_text(menu, "选择要打开的应用入口");
            gtk_accessible_update_property(GTK_ACCESSIBLE(menu), GTK_ACCESSIBLE_PROPERTY_LABEL, "选择要打开的应用入口", -1);
            gtk_widget_set_valign(menu, GTK_ALIGN_CENTER);
            auto *popover = gtk_popover_new();
            auto *entries = gtk_box_new(GTK_ORIENTATION_VERTICAL, 4);
            for (const auto &path : paths) {
                g_autoptr(GDesktopAppInfo) info = g_desktop_app_info_new_from_filename(path.c_str());
                if (!info || g_desktop_app_info_get_is_hidden(info)) continue;
                auto *button = gtk_button_new_with_label(g_app_info_get_display_name(G_APP_INFO(info)));
                g_signal_connect_data(button, "clicked", G_CALLBACK(on_open_entry), new EntryCtx{owner, path.string()},
                    +[](gpointer d, GClosure *) { delete static_cast<EntryCtx *>(d); }, GConnectFlags(0));
                gtk_box_append(GTK_BOX(entries), button);
            }
            gtk_popover_set_child(GTK_POPOVER(popover), entries);
            gtk_menu_button_set_popover(GTK_MENU_BUTTON(menu), popover);
            gtk_box_append(GTK_BOX(row), menu);
        }
        auto *repair = icon_button("view-refresh-symbolic", "修复应用入口");
        g_signal_connect(repair, "clicked", G_CALLBACK(on_repair_entry), ctx);
        gtk_box_append(GTK_BOX(row), repair);
        GtkWidget *rm_btn = icon_button("user-trash-symbolic", "卸载应用（保留个人文件和配置）", true);
        g_signal_connect(rm_btn, "clicked", G_CALLBACK(on_uninstall_btn_clicked), ctx);

        gtk_box_append(GTK_BOX(row), rm_btn);
        gtk_list_box_append(ms->list, row);
    }
}

void refresh_manager_list(ManagerState *ms) {
    if (!ms || ms->busy) return;
    auto pkgs = query_installed_pkgs();
    auto appimages = spinel::files::list_managed_appimages();
    populate_manager_rows(ms, pkgs, appimages);
    if (pkgs.empty() && appimages.empty()) {
        set_manager_busy(ms, false, "暂无已安装的 .deb / .rpm 或托管 AppImage 软件。在文件管理器双击安装包即可安装。");
    } else {
        std::ostringstream oss;
        if (!appimages.empty()) oss << appimages.size() << " 个托管 AppImage";
        if (!appimages.empty() && !pkgs.empty()) oss << " · ";
        if (!pkgs.empty()) oss << pkgs.size() << " 个容器兼容软件包";
        set_manager_busy(ms, false, oss.str());
    }
}

}  // namespace

void show_linux_pkg_install_window(GtkApplication *app, const fs::path &pkg_path) {
    const auto kind = detect_linux_package_kind(pkg_path);
    if (kind == LinuxPackageKind::None) {
        spinel_show_alert(gtk_application_get_active_window(app),
                          "不支持的软件包格式",
                          "请选择有效的 .deb 或 .rpm 安装包文件。");
        return;
    }

    auto *window = GTK_WINDOW(gtk_application_window_new(app));
    gtk_window_set_title(window, "Spinel 软件包安装器");
    gtk_window_set_default_size(window, 620, 420);
    gtk_widget_add_css_class(GTK_WIDGET(window), "sf-win");

    auto st = std::make_shared<InstallState>();
    st->app = app;
    st->window = window;
    st->cancellable = g_cancellable_new();

    GtkWidget *root = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_window_set_child(window, root);

    GtkWidget *header = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    gtk_widget_add_css_class(header, "sf-toolbar");
    std::string fname = pkg_path.filename().string();
    std::string badge_txt = (kind == LinuxPackageKind::Deb) ? "Ubuntu 24.04 容器 (.deb)" : "Fedora 41 容器 (.rpm)";
    GtkWidget *title_lbl = gtk_label_new((fname + "  ·  " + badge_txt).c_str());
    gtk_label_set_xalign(GTK_LABEL(title_lbl), 0.0f);
    gtk_label_set_ellipsize(GTK_LABEL(title_lbl), PANGO_ELLIPSIZE_MIDDLE);
    gtk_widget_set_hexpand(title_lbl, TRUE);
    gtk_box_append(GTK_BOX(header), title_lbl);

    GtkWidget *mgr_btn = gtk_button_new_with_label("已安装管理");
    gtk_widget_add_css_class(mgr_btn, "sf-tool-btn");
    g_signal_connect_data(mgr_btn, "clicked", G_CALLBACK(+[](GtkButton *, gpointer d) {
        auto *ref = static_cast<InstallRef *>(d);
        if (ref && ref->st && ref->st->app) show_linux_pkgs_window(ref->st->app);
    }), new InstallRef{st}, +[](gpointer d, GClosure *) { delete static_cast<InstallRef *>(d); }, static_cast<GConnectFlags>(0));
    gtk_box_append(GTK_BOX(header), mgr_btn);

    GtkWidget *act_btn = gtk_button_new_with_label("取消");
    gtk_widget_add_css_class(act_btn, "sf-tool-btn");
    st->action_btn = GTK_BUTTON(act_btn);
    gtk_box_append(GTK_BOX(header), act_btn);
    gtk_box_append(GTK_BOX(root), header);

    GtkWidget *body = gtk_box_new(GTK_ORIENTATION_VERTICAL, 10);
    gtk_widget_set_margin_start(body, 20);
    gtk_widget_set_margin_end(body, 20);
    gtk_widget_set_margin_top(body, 14);
    gtk_widget_set_margin_bottom(body, 18);
    gtk_widget_set_vexpand(body, TRUE);

    GtkWidget *hint = gtk_label_new("首次安装此类软件包将从国内加速镜像拉取轻量容器基础环境，之后可离线秒装并自动导出桌面快捷方式。");
    gtk_widget_add_css_class(hint, "sf-muted");
    gtk_label_set_xalign(GTK_LABEL(hint), 0.0f);
    gtk_label_set_wrap(GTK_LABEL(hint), TRUE);
    gtk_box_append(GTK_BOX(body), hint);

    GtkWidget *status = gtk_label_new("正在准备兼容容器环境…");
    gtk_label_set_xalign(GTK_LABEL(status), 0.0f);
    st->status = GTK_LABEL(status);
    gtk_box_append(GTK_BOX(body), status);

    GtkWidget *pbar = gtk_progress_bar_new();
    st->progress = GTK_PROGRESS_BAR(pbar);
    gtk_box_append(GTK_BOX(body), pbar);

    GtkWidget *scroll = gtk_scrolled_window_new();
    gtk_widget_add_css_class(scroll, "sf-ql-frame");
    gtk_widget_set_vexpand(scroll, TRUE);
    GtkWidget *tv = gtk_text_view_new();
    gtk_widget_add_css_class(tv, "sf-ql-code");
    gtk_text_view_set_editable(GTK_TEXT_VIEW(tv), FALSE);
    gtk_text_view_set_cursor_visible(GTK_TEXT_VIEW(tv), FALSE);
    gtk_text_view_set_wrap_mode(GTK_TEXT_VIEW(tv), GTK_WRAP_WORD_CHAR);
    st->log_view = GTK_TEXT_VIEW(tv);
    gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scroll), tv);
    gtk_box_append(GTK_BOX(body), scroll);
    gtk_box_append(GTK_BOX(root), body);

    g_object_set_data_full(G_OBJECT(window), kInstallKey, new InstallRef{st}, +[](gpointer d) {
        std::unique_ptr<InstallRef> ref(static_cast<InstallRef *>(d));
        if (ref && ref->st) {
            if (ref->st->proc && ref->st->running) g_subprocess_force_exit(ref->st->proc);
            if (ref->st->cancellable) g_cancellable_cancel(ref->st->cancellable);
            ref->st->window = nullptr;
        }
    });

    g_signal_connect_data(act_btn, "clicked", G_CALLBACK(+[](GtkButton *, gpointer d) {
        auto *ref = static_cast<InstallRef *>(d);
        if (!ref || !ref->st || !ref->st->window) return;
        auto *s = ref->st.get();
        if (s->running && s->proc) {
            s->cancelled = true;
            g_subprocess_force_exit(s->proc);
            finish_install_ui(s, false, "已请求取消安装。");
        } else {
            gtk_window_close(s->window);
        }
    }), new InstallRef{st}, +[](gpointer d, GClosure *) { delete static_cast<InstallRef *>(d); }, static_cast<GConnectFlags>(0));

    bind_files_window_theme(window);
    gtk_window_present(window);

    g_autoptr(GSubprocessLauncher) launcher = g_subprocess_launcher_new(
        static_cast<GSubprocessFlags>(G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_MERGE));
    for (const auto &kv : collect_active_proxy_envs()) {
        g_subprocess_launcher_setenv(launcher, kv.first.c_str(), kv.second.c_str(), TRUE);
    }
    std::string bin = resolve_spinel_pkg_bin();
    std::string pkg_str = pkg_path.string();
    g_autoptr(GError) err = nullptr;
    GSubprocess *proc = g_subprocess_launcher_spawn(launcher, &err, bin.c_str(), "install", pkg_str.c_str(), nullptr);
    if (!proc) {
        finish_install_ui(st.get(), false, err ? err->message : "无法启动安装器进程。");
        append_log_line(st.get(), err ? err->message : "spawn spinel-pkg failed");
        return;
    }

    st->proc = proc;
    st->running = true;
    st->pulse_id = g_timeout_add(120, pulse_progress_cb, pbar);
    st->stream = g_data_input_stream_new(g_subprocess_get_stdout_pipe(proc));
    read_next_log_line(st);

    g_subprocess_wait_check_async(proc, st->cancellable, +[](GObject *src, GAsyncResult *res, gpointer d) {
        std::unique_ptr<InstallRef> ref(static_cast<InstallRef *>(d));
        g_autoptr(GError) werr = nullptr;
        bool ok = g_subprocess_wait_check_finish(G_SUBPROCESS(src), res, &werr);
        if (!ref->st || !ref->st->window) return;
        if (ref->st->cancelled) {
            finish_install_ui(ref->st.get(), false, "已取消安装。");
        } else if (ok) {
            finish_install_ui(ref->st.get(), true, "软件包安装完成。可在「已安装管理」中打开应用或修复入口；导出结果见上方日志。");
        } else {
            finish_install_ui(ref->st.get(), false,
                              werr ? ("安装失败: " + std::string(werr->message)) : "安装失败，请查看上方日志。");
        }
    }, new InstallRef{st});
}

void show_linux_pkgs_window(GtkApplication *app) {
    auto *window = GTK_WINDOW(gtk_application_window_new(app));
    gtk_window_set_title(window, "已安装的 Linux / AppImage 应用");
    gtk_window_set_default_size(window, 620, 380);
    gtk_widget_add_css_class(GTK_WIDGET(window), "sf-win");

    auto *ms = new ManagerState();
    ms->app = app;
    ms->window = window;

    GtkWidget *content = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_window_set_child(window, content);

    GtkWidget *header = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    gtk_widget_add_css_class(header, "sf-toolbar");
    GtkWidget *status = gtk_label_new(nullptr);
    gtk_label_set_xalign(GTK_LABEL(status), 0.0f);
    gtk_label_set_wrap(GTK_LABEL(status), TRUE);
    gtk_widget_add_css_class(status, "sf-muted");
    gtk_widget_set_hexpand(status, TRUE);
    ms->status = GTK_LABEL(status);
    gtk_box_append(GTK_BOX(header), status);

    GtkWidget *inst_btn = gtk_button_new_with_label("安装 .deb / .rpm…");
    gtk_widget_add_css_class(inst_btn, "sf-tool-btn");
    ms->install_btn = inst_btn;
    gtk_box_append(GTK_BOX(header), inst_btn);

    GtkWidget *ref_btn = icon_button("view-refresh-symbolic", "刷新已安装应用");
    ms->refresh_btn = ref_btn;
    gtk_box_append(GTK_BOX(header), ref_btn);
    gtk_box_append(GTK_BOX(content), header);

    GtkWidget *scroll = gtk_scrolled_window_new();
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroll), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
    gtk_widget_set_vexpand(scroll, TRUE);
    gtk_widget_set_margin_start(scroll, 26);
    gtk_widget_set_margin_end(scroll, 26);
    gtk_widget_set_margin_top(scroll, 22);
    gtk_widget_set_margin_bottom(scroll, 22);
    gtk_box_append(GTK_BOX(content), scroll);

    GtkWidget *list = gtk_list_box_new();
    gtk_widget_add_css_class(list, "windows-app-list");
    gtk_widget_set_valign(list, GTK_ALIGN_START);
    gtk_list_box_set_selection_mode(GTK_LIST_BOX(list), GTK_SELECTION_NONE);
    ms->list = GTK_LIST_BOX(list);
    gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scroll), list);

    g_object_set_data_full(G_OBJECT(window), kManagerKey, ms, +[](gpointer d) { delete static_cast<ManagerState *>(d); });

    g_signal_connect(ref_btn, "clicked", G_CALLBACK(+[](GtkButton *, gpointer d) {
        refresh_manager_list(static_cast<ManagerState *>(d));
    }), ms);

    g_signal_connect(inst_btn, "clicked", G_CALLBACK(+[](GtkButton *, gpointer d) {
        auto *m = static_cast<ManagerState *>(d);
        if (!m || !m->window) return;
        g_autoptr(GtkFileDialog) dlg = gtk_file_dialog_new();
        gtk_file_dialog_set_title(dlg, "选择 .deb 或 .rpm 安装包");
        g_autoptr(GtkFileFilter) flt = gtk_file_filter_new();
        gtk_file_filter_set_name(flt, "Linux 安装包 (*.deb, *.rpm)");
        gtk_file_filter_add_suffix(flt, "deb");
        gtk_file_filter_add_suffix(flt, "rpm");
        gtk_file_dialog_set_default_filter(dlg, flt);
        gtk_file_dialog_open(dlg, m->window, nullptr, +[](GObject *src, GAsyncResult *res, gpointer ud) {
            std::unique_ptr<WeakWindowCtx> wc(static_cast<WeakWindowCtx *>(ud));
            g_autoptr(GFile) file = gtk_file_dialog_open_finish(GTK_FILE_DIALOG(src), res, nullptr);
            g_autoptr(GtkWindow) w = GTK_WINDOW(g_weak_ref_get(&wc->win));
            if (!file || !w) return;
            auto *mgr = static_cast<ManagerState *>(g_object_get_data(G_OBJECT(w), kManagerKey));
            if (!mgr || !mgr->app) return;
            g_autofree char *p = g_file_get_path(file);
            if (p && *p) show_linux_pkg_install_window(mgr->app, p);
        }, new WeakWindowCtx(m->window));
    }), ms);

    bind_files_window_theme(window);
    refresh_manager_list(ms);
    gtk_window_present(window);
}
