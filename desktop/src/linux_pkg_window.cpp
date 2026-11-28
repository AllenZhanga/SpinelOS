#include "linux_pkg_window.hpp"
#include "common.hpp"
#include "file_associations.hpp"
#include "files_theme.hpp"

#include <gio/gio.h>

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
    GtkAlertDialog *dlg = gtk_alert_dialog_new("卸载 %s？", c->pkg.pkg.c_str());
    gtk_alert_dialog_set_detail(dlg, "将从兼容容器中移除该软件包并清理桌面快捷方式。");
    const char *btns[] = {"取消", "卸载", nullptr};
    gtk_alert_dialog_set_buttons(dlg, btns);
    gtk_alert_dialog_set_cancel_button(dlg, 0);
    gtk_alert_dialog_set_default_button(dlg, 0);

    gtk_alert_dialog_choose(dlg, c->ms->window, nullptr, +[](GObject *src, GAsyncResult *res, gpointer ud) {
        std::unique_ptr<WeakWindowCtx> cc(static_cast<WeakWindowCtx *>(ud));
        if (gtk_alert_dialog_choose_finish(GTK_ALERT_DIALOG(src), res, nullptr) != 1) return;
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
    }, new WeakWindowCtx(c->ms->window, c->pkg));
    g_object_unref(dlg);
}

void populate_manager_rows(ManagerState *ms, const std::vector<InstalledPkg> &pkgs) {
    if (!ms || !ms->list) return;
    gtk_list_box_remove_all(ms->list);
    gtk_widget_set_visible(GTK_WIDGET(ms->list), !pkgs.empty());
    for (const auto &p : pkgs) {
        GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
        gtk_widget_add_css_class(row, "windows-app-row");

        GtkWidget *icon = gtk_image_new_from_icon_name("package-x-generic");
        gtk_image_set_pixel_size(GTK_IMAGE(icon), 28);
        gtk_box_append(GTK_BOX(row), icon);

        GtkWidget *col = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
        gtk_widget_set_hexpand(col, TRUE);
        std::string title_txt = p.pkg + (p.distro == "ubuntu" ? "  [Ubuntu .deb]" : "  [Fedora .rpm]");
        GtkWidget *name_lbl = gtk_label_new(title_txt.c_str());
        gtk_widget_add_css_class(name_lbl, "windows-app-name");
        gtk_label_set_xalign(GTK_LABEL(name_lbl), 0.0f);
        gtk_label_set_ellipsize(GTK_LABEL(name_lbl), PANGO_ELLIPSIZE_END);

        std::string sub_txt = p.desktops.empty()
            ? ("无桌面图标 · 安装包: " + p.source)
            : ("已导出快捷方式: " + p.desktops);
        GtkWidget *sub_lbl = gtk_label_new(sub_txt.c_str());
        gtk_widget_add_css_class(sub_lbl, "sf-muted");
        gtk_label_set_xalign(GTK_LABEL(sub_lbl), 0.0f);
        gtk_label_set_ellipsize(GTK_LABEL(sub_lbl), PANGO_ELLIPSIZE_END);

        gtk_box_append(GTK_BOX(col), name_lbl);
        gtk_box_append(GTK_BOX(col), sub_lbl);
        gtk_box_append(GTK_BOX(row), col);

        GtkWidget *rm_btn = gtk_button_new_with_label("卸载");
        gtk_widget_add_css_class(rm_btn, "sf-tool-danger");
        gtk_widget_set_valign(rm_btn, GTK_ALIGN_CENTER);
        auto *ctx = new UninstallRowCtx{ms, p};
        g_object_set_data_full(G_OBJECT(row), "pkg-ctx", ctx, +[](gpointer d) { delete static_cast<UninstallRowCtx *>(d); });
        g_signal_connect(rm_btn, "clicked", G_CALLBACK(on_uninstall_btn_clicked), ctx);

        gtk_box_append(GTK_BOX(row), rm_btn);
        gtk_list_box_append(ms->list, row);
    }
}

void refresh_manager_list(ManagerState *ms) {
    if (!ms || ms->busy) return;
    auto pkgs = query_installed_pkgs();
    populate_manager_rows(ms, pkgs);
    if (pkgs.empty()) {
        set_manager_busy(ms, false, "暂无通过容器安装的 .deb / .rpm 软件。在文件管理器双击安装包即可自动安装。");
    } else {
        set_manager_busy(ms, false, std::to_string(pkgs.size()) + " 个容器兼容软件包");
    }
}

}  // namespace

void show_linux_pkg_install_window(GtkApplication *app, const fs::path &pkg_path) {
    const auto kind = detect_linux_package_kind(pkg_path);
    if (kind == LinuxPackageKind::None) {
        GtkAlertDialog *dlg = gtk_alert_dialog_new("不支持的软件包格式");
        gtk_alert_dialog_set_detail(dlg, "请选择有效的 .deb 或 .rpm 安装包文件。");
        gtk_alert_dialog_show(dlg, gtk_application_get_active_window(app));
        g_object_unref(dlg);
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
            finish_install_ui(ref->st.get(), true, "安装完成！桌面快捷方式已自动导出，可在启动器打开。");
        } else {
            finish_install_ui(ref->st.get(), false,
                              werr ? ("安装失败: " + std::string(werr->message)) : "安装失败，请查看上方日志。");
        }
    }, new InstallRef{st});
}

void show_linux_pkgs_window(GtkApplication *app) {
    auto *window = GTK_WINDOW(gtk_application_window_new(app));
    gtk_window_set_title(window, "已安装的 .deb / .rpm 应用");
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

    GtkWidget *ref_btn = gtk_button_new_with_label("刷新");
    gtk_widget_add_css_class(ref_btn, "sf-tool-btn");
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
