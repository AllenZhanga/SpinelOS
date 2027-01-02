#include "files_network_dialog.hpp"
#include "files_network.hpp"
#include "common.hpp"
#include "spinel_dialog.hpp"

#include <gio/gio.h>

#include <memory>
#include <string>

namespace fs = std::filesystem;

namespace spinel::files {
namespace {

struct MountOpCreds {
    std::string username;
    std::string password;
    bool remember = true;
    int attempts = 0;
};

struct MountTaskCtx {
    GWeakRef parent_ref;
    GWeakRef status_ref;
    std::string uri;
    NetworkMountCallback on_mounted;
    bool save_bookmark = false;
    std::string bookmark_label;
    std::function<void()> on_bookmarks_changed;

    MountTaskCtx(GtkWindow *parent, GtkLabel *status, std::string u, NetworkMountCallback cb)
        : uri(std::move(u)), on_mounted(std::move(cb)) {
        g_weak_ref_init(&parent_ref, parent);
        g_weak_ref_init(&status_ref, status);
    }

    ~MountTaskCtx() {
        g_weak_ref_clear(&parent_ref);
        g_weak_ref_clear(&status_ref);
    }
};

void set_weak_status(GWeakRef *ref, const std::string &text) {
    if (!ref) return;
    g_autoptr(GtkLabel) lbl = GTK_LABEL(g_weak_ref_get(ref));
    if (lbl) gtk_label_set_text(lbl, text.c_str());
}

void show_weak_alert(GWeakRef *ref, const std::string &title, const std::string &detail) {
    g_autoptr(GtkWindow) win = ref ? GTK_WINDOW(g_weak_ref_get(ref)) : nullptr;
    spinel_show_alert(win, title, detail);
}

void start_mount_impl(MountTaskCtx *ctx,
                      const std::string &username,
                      const std::string &password,
                      bool remember_password) {
    std::string norm = normalize_network_uri(ctx->uri);
    if (norm.empty()) {
        show_weak_alert(&ctx->parent_ref, "网络地址无效",
                        "请输入有效的 SMB 或 SFTP 地址，例如：\nsmb://192.168.1.10/share\nsftp://user@192.168.1.10/home");
        delete ctx;
        return;
    }
    ctx->uri = norm;
    set_weak_status(&ctx->status_ref, "正在连接 " + derive_network_label(norm) + " …");

    g_autoptr(GFile) file = g_file_new_for_uri(norm.c_str());
    if (g_autofree char *existing = g_file_get_path(file); existing && *existing) {
        std::error_code ec;
        if (fs::is_directory(existing, ec)) {
            if (ctx->save_bookmark) {
                upsert_network_bookmark(ctx->bookmark_label, norm);
                if (ctx->on_bookmarks_changed) ctx->on_bookmarks_changed();
            }
            set_weak_status(&ctx->status_ref, "已连接: " + derive_network_label(norm));
            if (ctx->on_mounted) ctx->on_mounted(fs::path(existing));
            delete ctx;
            return;
        }
    }

    g_autoptr(GMountOperation) op = g_mount_operation_new();
    auto *creds = new MountOpCreds{username, password, remember_password, 0};
    g_object_set_data_full(G_OBJECT(op), "sf-creds", creds, +[](gpointer p) {
        delete static_cast<MountOpCreds *>(p);
    });

    g_signal_connect(op, "ask-password", G_CALLBACK(+[](GMountOperation *mop,
                                                        const char *,
                                                        const char *default_user,
                                                        const char *,
                                                        GAskPasswordFlags flags,
                                                        gpointer) {
        auto *c = static_cast<MountOpCreds *>(g_object_get_data(G_OBJECT(mop), "sf-creds"));
        if (!c || c->attempts >= 2) {
            g_mount_operation_reply(mop, G_MOUNT_OPERATION_ABORTED);
            return;
        }
        ++c->attempts;
        if (c->username.empty() && c->password.empty() && (flags & G_ASK_PASSWORD_ANONYMOUS_SUPPORTED)) {
            g_mount_operation_set_anonymous(mop, TRUE);
            g_mount_operation_reply(mop, G_MOUNT_OPERATION_HANDLED);
            return;
        }
        if ((flags & G_ASK_PASSWORD_NEED_USERNAME) && !c->username.empty()) {
            g_mount_operation_set_username(mop, c->username.c_str());
        } else if ((flags & G_ASK_PASSWORD_NEED_USERNAME) && default_user && *default_user) {
            g_mount_operation_set_username(mop, default_user);
        }
        if ((flags & G_ASK_PASSWORD_NEED_PASSWORD)) {
            if (c->password.empty() && !(flags & G_ASK_PASSWORD_ANONYMOUS_SUPPORTED)) {
                g_mount_operation_reply(mop, G_MOUNT_OPERATION_ABORTED);
                return;
            }
            g_mount_operation_set_password(mop, c->password.c_str());
        }
        if (flags & G_ASK_PASSWORD_SAVING_SUPPORTED) {
            g_mount_operation_set_password_save(
                mop, c->remember ? G_PASSWORD_SAVE_PERMANENTLY : G_PASSWORD_SAVE_FOR_SESSION);
        }
        g_mount_operation_reply(mop, G_MOUNT_OPERATION_HANDLED);
    }), nullptr);

    g_signal_connect(op, "ask-question", G_CALLBACK(+[](GMountOperation *mop,
                                                        const char *message,
                                                        GStrv choices,
                                                        gpointer) {
        append_app_log(std::string("[Files Network] GVFS question: ") + (message ? message : ""));
        if (choices && choices[0]) {
            g_mount_operation_set_choice(mop, 0);
            g_mount_operation_reply(mop, G_MOUNT_OPERATION_HANDLED);
        } else {
            g_mount_operation_reply(mop, G_MOUNT_OPERATION_ABORTED);
        }
    }), nullptr);

    g_file_mount_enclosing_volume(
        file,
        G_MOUNT_MOUNT_NONE,
        op,
        nullptr,
        +[](GObject *src, GAsyncResult *res, gpointer data) {
            std::unique_ptr<MountTaskCtx> c(static_cast<MountTaskCtx *>(data));
            g_autoptr(GError) err = nullptr;
            bool ok = g_file_mount_enclosing_volume_finish(G_FILE(src), res, &err);
            bool already = err && g_error_matches(err, G_IO_ERROR, G_IO_ERROR_ALREADY_MOUNTED);
            if (!ok && !already) {
                std::string msg = err && err->message ? err->message : "无法挂载远程位置。";
                if (msg.find("Operation was cancelled") != std::string::npos ||
                    msg.find("aborted") != std::string::npos) {
                    msg = "服务器需要凭据认证，请通过「连接服务器」填写用户名与密码。";
                }
                set_weak_status(&c->status_ref, "连接失败: " + derive_network_label(c->uri));
                show_weak_alert(&c->parent_ref, "连接远程位置失败", msg);
                return;
            }

            g_autofree char *local_path = g_file_get_path(G_FILE(src));
            fs::path target;
            if (local_path && *local_path) {
                target = fs::path(local_path);
            } else {
                // Fallback: locate matching entry in active GVFS mounts
                for (const auto &m : scan_active_gvfs_mounts()) {
                    if (normalize_network_uri(m.uri) == c->uri) {
                        target = m.mount_path;
                        break;
                    }
                }
            }

            if (c->save_bookmark) {
                upsert_network_bookmark(c->bookmark_label, c->uri);
                if (c->on_bookmarks_changed) c->on_bookmarks_changed();
            }
            if (target.empty()) {
                set_weak_status(&c->status_ref, "已挂载但未定位本地映射路径，请检查 gvfs 守护进程。");
                show_weak_alert(&c->parent_ref, "未能打开挂载目录",
                                "已挂载 " + c->uri + "，但未找到本地 GVFS 路径。请确认系统已安装 gvfs 与 gvfs-smb。");
                return;
            }
            set_weak_status(&c->status_ref, "已连接: " + derive_network_label(c->uri));
            if (c->on_mounted) c->on_mounted(target);
        },
        ctx);
}

}  // namespace

void mount_network_uri_async(GtkWindow *parent,
                             GtkLabel *status_label,
                             const std::string &uri,
                             const std::string &username,
                             const std::string &password,
                             bool remember_password,
                             NetworkMountCallback on_mounted) {
    auto *ctx = new MountTaskCtx(parent, status_label, uri, std::move(on_mounted));
    start_mount_impl(ctx, username, password, remember_password);
}

void unmount_network_uri_async(GtkWindow *parent,
                               GtkLabel *status_label,
                               const std::string &uri,
                               std::function<void()> on_done) {
    std::string norm = normalize_network_uri(uri);
    if (norm.empty()) return;

    struct UnmountCtx {
        GWeakRef parent_ref;
        GWeakRef status_ref;
        std::string uri;
        std::function<void()> on_done;
        UnmountCtx(GtkWindow *p, GtkLabel *s, std::string u, std::function<void()> d)
            : uri(std::move(u)), on_done(std::move(d)) {
            g_weak_ref_init(&parent_ref, p);
            g_weak_ref_init(&status_ref, s);
        }
        ~UnmountCtx() {
            g_weak_ref_clear(&parent_ref);
            g_weak_ref_clear(&status_ref);
        }
    };

    g_autoptr(GFile) file = g_file_new_for_uri(norm.c_str());
    g_autoptr(GError) err = nullptr;
    g_autoptr(GMount) mount = g_file_find_enclosing_mount(file, nullptr, &err);
    if (!mount) {
        if (on_done) on_done();
        return;
    }

    auto *uctx = new UnmountCtx(parent, status_label, norm, std::move(on_done));
    set_weak_status(&uctx->status_ref, "正在断开 " + derive_network_label(norm) + " …");
    g_mount_unmount_with_operation(
        mount,
        G_MOUNT_UNMOUNT_NONE,
        nullptr,
        nullptr,
        +[](GObject *src, GAsyncResult *res, gpointer data) {
            std::unique_ptr<UnmountCtx> c(static_cast<UnmountCtx *>(data));
            g_autoptr(GError) uerr = nullptr;
            if (!g_mount_unmount_with_operation_finish(G_MOUNT(src), res, &uerr)) {
                show_weak_alert(&c->parent_ref, "断开网络位置失败",
                                uerr && uerr->message ? uerr->message : c->uri);
                return;
            }
            set_weak_status(&c->status_ref, "已断开: " + derive_network_label(c->uri));
            if (c->on_done) c->on_done();
        },
        uctx);
}

void show_connect_server_dialog(GtkWindow *parent,
                                GtkLabel *status_label,
                                const std::string &initial_uri,
                                NetworkMountCallback on_mounted,
                                std::function<void()> on_bookmarks_changed) {
    GtkWindow *dlg = GTK_WINDOW(gtk_window_new());
    gtk_window_set_title(dlg, "连接到服务器 (SMB / SFTP)");
    if (parent) gtk_window_set_transient_for(dlg, parent);
    gtk_window_set_modal(dlg, TRUE);
    gtk_window_set_default_size(dlg, 460, -1);
    gtk_widget_add_css_class(GTK_WIDGET(dlg), "sf-win");

    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 10);
    gtk_widget_set_margin_top(box, 16);
    gtk_widget_set_margin_bottom(box, 16);
    gtk_widget_set_margin_start(box, 18);
    gtk_widget_set_margin_end(box, 18);

    GtkWidget *hint = gtk_label_new(
        "支持局域网 NAS (smb://IP/共享名) 与 SSH 远程主机 (sftp://用户@主机/路径)");
    gtk_widget_add_css_class(hint, "sf-muted");
    gtk_label_set_xalign(GTK_LABEL(hint), 0.0f);
    gtk_label_set_wrap(GTK_LABEL(hint), TRUE);
    gtk_box_append(GTK_BOX(box), hint);

    GtkWidget *uri_lbl = gtk_label_new("服务器地址");
    gtk_widget_set_halign(uri_lbl, GTK_ALIGN_START);
    GtkWidget *uri_entry = gtk_entry_new();
    gtk_widget_add_css_class(uri_entry, "sf-entry");
    gtk_entry_set_placeholder_text(GTK_ENTRY(uri_entry), "smb://192.168.1.10/share 或 sftp://user@host/home");
    if (!initial_uri.empty()) gtk_editable_set_text(GTK_EDITABLE(uri_entry), initial_uri.c_str());

    GtkWidget *name_lbl = gtk_label_new("显示名称（选填）");
    gtk_widget_set_halign(name_lbl, GTK_ALIGN_START);
    GtkWidget *name_entry = gtk_entry_new();
    gtk_widget_add_css_class(name_entry, "sf-entry");
    gtk_entry_set_placeholder_text(GTK_ENTRY(name_entry), "例如：家庭 NAS、办公服务器");

    GtkWidget *cred_row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
    GtkWidget *user_col = gtk_box_new(GTK_ORIENTATION_VERTICAL, 4);
    gtk_widget_set_hexpand(user_col, TRUE);
    GtkWidget *user_lbl = gtk_label_new("用户名（访客可留空）");
    gtk_widget_set_halign(user_lbl, GTK_ALIGN_START);
    gtk_widget_add_css_class(user_lbl, "sf-muted");
    GtkWidget *user_entry = gtk_entry_new();
    gtk_widget_add_css_class(user_entry, "sf-entry");
    gtk_box_append(GTK_BOX(user_col), user_lbl);
    gtk_box_append(GTK_BOX(user_col), user_entry);

    GtkWidget *pass_col = gtk_box_new(GTK_ORIENTATION_VERTICAL, 4);
    gtk_widget_set_hexpand(pass_col, TRUE);
    GtkWidget *pass_lbl = gtk_label_new("密码（SSH 密钥可留空）");
    gtk_widget_set_halign(pass_lbl, GTK_ALIGN_START);
    gtk_widget_add_css_class(pass_lbl, "sf-muted");
    GtkWidget *pass_entry = gtk_password_entry_new();
    gtk_password_entry_set_show_peek_icon(GTK_PASSWORD_ENTRY(pass_entry), TRUE);
    gtk_widget_add_css_class(pass_entry, "sf-entry");
    gtk_box_append(GTK_BOX(pass_col), pass_lbl);
    gtk_box_append(GTK_BOX(pass_col), pass_entry);

    gtk_box_append(GTK_BOX(cred_row), user_col);
    gtk_box_append(GTK_BOX(cred_row), pass_col);

    GtkWidget *chk_bookmark = gtk_check_button_new_with_label("保存到侧栏「网络位置」以便下次一键连接");
    gtk_check_button_set_active(GTK_CHECK_BUTTON(chk_bookmark), TRUE);

    GtkWidget *chk_remember = gtk_check_button_new_with_label("记住密码到系统密钥环");
    gtk_check_button_set_active(GTK_CHECK_BUTTON(chk_remember), TRUE);

    GtkWidget *btns = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    gtk_widget_set_halign(btns, GTK_ALIGN_END);
    gtk_widget_set_margin_top(btns, 4);
    GtkWidget *cancel_btn = gtk_button_new_with_label("取消");
    gtk_widget_add_css_class(cancel_btn, "sf-tool-btn");
    GtkWidget *ok_btn = gtk_button_new_with_label("连接并挂载");
    gtk_widget_add_css_class(ok_btn, "sf-tool-btn");
    gtk_widget_add_css_class(ok_btn, "is-on");
    gtk_box_append(GTK_BOX(btns), cancel_btn);
    gtk_box_append(GTK_BOX(btns), ok_btn);

    gtk_box_append(GTK_BOX(box), uri_lbl);
    gtk_box_append(GTK_BOX(box), uri_entry);
    gtk_box_append(GTK_BOX(box), name_lbl);
    gtk_box_append(GTK_BOX(box), name_entry);
    gtk_box_append(GTK_BOX(box), cred_row);
    gtk_box_append(GTK_BOX(box), chk_bookmark);
    gtk_box_append(GTK_BOX(box), chk_remember);
    gtk_box_append(GTK_BOX(box), btns);
    gtk_window_set_child(dlg, box);

    struct DlgCtx {
        GWeakRef parent_ref;
        GWeakRef status_ref;
        GtkWindow *dlg = nullptr;
        GtkWidget *uri_entry = nullptr;
        GtkWidget *name_entry = nullptr;
        GtkWidget *user_entry = nullptr;
        GtkWidget *pass_entry = nullptr;
        GtkWidget *chk_bookmark = nullptr;
        GtkWidget *chk_remember = nullptr;
        NetworkMountCallback on_mounted;
        std::function<void()> on_bookmarks_changed;

        DlgCtx(GtkWindow *p, GtkLabel *s) {
            g_weak_ref_init(&parent_ref, p);
            g_weak_ref_init(&status_ref, s);
        }
        ~DlgCtx() {
            g_weak_ref_clear(&parent_ref);
            g_weak_ref_clear(&status_ref);
        }
    };

    auto *dctx = new DlgCtx(parent, status_label);
    dctx->dlg = dlg;
    dctx->uri_entry = uri_entry;
    dctx->name_entry = name_entry;
    dctx->user_entry = user_entry;
    dctx->pass_entry = pass_entry;
    dctx->chk_bookmark = chk_bookmark;
    dctx->chk_remember = chk_remember;
    dctx->on_mounted = std::move(on_mounted);
    dctx->on_bookmarks_changed = std::move(on_bookmarks_changed);

    g_signal_connect(cancel_btn, "clicked", G_CALLBACK(+[](GtkButton *, gpointer d) {
        gtk_window_close(static_cast<DlgCtx *>(d)->dlg);
    }), dctx);

    auto submit = +[](GtkWidget *, gpointer d) {
        auto *c = static_cast<DlgCtx *>(d);
        std::string raw_uri = trim_copy(gtk_editable_get_text(GTK_EDITABLE(c->uri_entry)));
        std::string norm = normalize_network_uri(raw_uri);
        if (norm.empty()) {
            spinel_show_alert(c->dlg, "地址格式不正确",
                              "请输入以 smb:// 或 sftp:// 开头的有效地址。\n例如：smb://192.168.1.10/share");
            return;
        }
        std::string label = trim_copy(gtk_editable_get_text(GTK_EDITABLE(c->name_entry)));
        std::string user = trim_copy(gtk_editable_get_text(GTK_EDITABLE(c->user_entry)));
        std::string pass = gtk_editable_get_text(GTK_EDITABLE(c->pass_entry));
        bool save_bm = gtk_check_button_get_active(GTK_CHECK_BUTTON(c->chk_bookmark)) == TRUE;
        bool remember = gtk_check_button_get_active(GTK_CHECK_BUTTON(c->chk_remember)) == TRUE;

        g_autoptr(GtkWindow) owner_parent = GTK_WINDOW(g_weak_ref_get(&c->parent_ref));
        g_autoptr(GtkLabel) owner_status = GTK_LABEL(g_weak_ref_get(&c->status_ref));

        auto *mctx = new MountTaskCtx(owner_parent, owner_status, norm, c->on_mounted);
        mctx->save_bookmark = save_bm;
        mctx->bookmark_label = label;
        mctx->on_bookmarks_changed = c->on_bookmarks_changed;

        gtk_window_close(c->dlg);
        start_mount_impl(mctx, user, pass, remember);
    };

    g_signal_connect(ok_btn, "clicked", G_CALLBACK(submit), dctx);
    g_signal_connect(uri_entry, "activate", G_CALLBACK(submit), dctx);
    g_signal_connect(pass_entry, "activate", G_CALLBACK(submit), dctx);
    g_signal_connect(dlg, "destroy", G_CALLBACK(+[](GtkWidget *, gpointer d) {
        delete static_cast<DlgCtx *>(d);
    }), dctx);

    gtk_window_present(dlg);
    gtk_widget_grab_focus(uri_entry);
}

}  // namespace spinel::files
