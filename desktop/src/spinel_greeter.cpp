#include "common.hpp"
#include "greeter_ipc.hpp"
#include "process_task.hpp"

#include <gtk/gtk.h>
#include <gtk4-layer-shell.h>

#include <algorithm>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

#include <unistd.h>

namespace fs = std::filesystem;

namespace {

struct GreeterApp {
    GtkApplication *app = nullptr;
    GtkWindow *primary_win = nullptr;
    std::vector<GtkWindow *> extra_wins;

    GtkWidget *clock_label = nullptr;
    GtkWidget *user_dropdown = nullptr;
    GtkWidget *user_entry = nullptr;
    GtkWidget *pass_entry = nullptr;
    GtkWidget *login_btn = nullptr;
    GtkWidget *error_label = nullptr;
    GtkWidget *reboot_btn = nullptr;
    GtkWidget *poweroff_btn = nullptr;

    std::vector<spinel::greeter::LoginUser> users;
    guint clock_timer = 0;
    bool busy = false;
};

std::string read_hostname_str() {
    char buf[128]{};
    if (::gethostname(buf, sizeof(buf) - 1) == 0 && buf[0]) {
        return std::string(buf);
    }
    return trim_copy(read_first_line("/etc/hostname", "SpinelOS"));
}

std::string format_clock_str() {
    std::time_t now = std::time(nullptr);
    std::tm tmv{};
    localtime_r(&now, &tmv);
    char buf[96]{};
    std::strftime(buf, sizeof(buf), "%H:%M · %m月%d日", &tmv);
    static const char *kWeekdays[] = {"周日", "周一", "周二", "周三", "周四", "周五", "周六"};
    std::string res(buf);
    if (tmv.tm_wday >= 0 && tmv.tm_wday < 7) {
        res += " ";
        res += kWeekdays[tmv.tm_wday];
    }
    return res;
}

void apply_greeter_css() {
    const char *css = R"CSS(
window.sg-root {
  background: linear-gradient(155deg, #070b14 0%, #0d1628 52%, #0a1b30 100%);
  color: #f1f5f9;
  font-family: "Noto Sans CJK SC", "Noto Sans", sans-serif;
}
.sg-topbar {
  padding: 16px 26px;
}
.sg-host {
  font-size: 13px;
  font-weight: 600;
  color: rgba(226, 232, 240, 0.78);
}
.sg-clock {
  font-size: 14px;
  font-weight: 600;
  color: rgba(248, 250, 252, 0.92);
}
.sg-power-btn {
  background: rgba(255, 255, 255, 0.08);
  border: 1px solid rgba(255, 255, 255, 0.14);
  border-radius: 999px;
  color: #e2e8f0;
  padding: 6px 14px;
  font-size: 12px;
  font-weight: 600;
}
.sg-power-btn:hover {
  background: rgba(255, 255, 255, 0.16);
}
.sg-card {
  background: rgba(15, 23, 42, 0.72);
  border: 1px solid rgba(148, 163, 184, 0.24);
  border-radius: 22px;
  padding: 34px 36px 30px 36px;
  box-shadow: 0 24px 64px rgba(0, 0, 0, 0.45);
  min-width: 340px;
}
.sg-title {
  font-size: 20px;
  font-weight: 700;
  color: #f8fafc;
}
.sg-subtitle {
  font-size: 12.5px;
  color: rgba(148, 163, 184, 0.95);
}
.sg-field-label {
  font-size: 12px;
  font-weight: 600;
  color: rgba(203, 213, 225, 0.88);
}
entry.sg-input,
passwordentry.sg-input {
  background: rgba(15, 23, 42, 0.9);
  border: 1px solid rgba(148, 163, 184, 0.30);
  border-radius: 12px;
  color: #f8fafc;
  padding: 8px 12px;
  min-height: 40px;
}
entry.sg-input:focus-within,
passwordentry.sg-input:focus-within {
  border-color: #38bdf8;
}
dropdown.sg-dropdown button {
  background: rgba(15, 23, 42, 0.9);
  border: 1px solid rgba(148, 163, 184, 0.30);
  border-radius: 12px;
  color: #f8fafc;
  padding: 8px 12px;
  min-height: 40px;
}
.sg-submit {
  background: linear-gradient(135deg, #0ea5e9 0%, #2563eb 100%);
  border: none;
  border-radius: 12px;
  color: #ffffff;
  font-size: 14px;
  font-weight: 700;
  min-height: 42px;
}
.sg-submit:hover {
  background: linear-gradient(135deg, #38bdf8 0%, #3b82f6 100%);
}
.sg-submit:disabled {
  opacity: 0.6;
}
.sg-error {
  font-size: 12.5px;
  color: #fda4af;
  min-height: 18px;
}
)CSS";
    GtkCssProvider *provider = gtk_css_provider_new();
    gtk_css_provider_load_from_string(provider, css);
    gtk_style_context_add_provider_for_display(
        gdk_display_get_default(), GTK_STYLE_PROVIDER(provider), GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);
    g_object_unref(provider);
}

void configure_fullscreen_layer(GtkWindow *win, GdkMonitor *monitor, bool interactive) {
    gtk_window_set_decorated(win, FALSE);
    gtk_widget_add_css_class(GTK_WIDGET(win), "sg-root");
    gtk_layer_init_for_window(win);
    gtk_layer_set_namespace(win, "spinel-greeter");
    gtk_layer_set_layer(win, GTK_LAYER_SHELL_LAYER_TOP);
    gtk_layer_set_anchor(win, GTK_LAYER_SHELL_EDGE_TOP, TRUE);
    gtk_layer_set_anchor(win, GTK_LAYER_SHELL_EDGE_BOTTOM, TRUE);
    gtk_layer_set_anchor(win, GTK_LAYER_SHELL_EDGE_LEFT, TRUE);
    gtk_layer_set_anchor(win, GTK_LAYER_SHELL_EDGE_RIGHT, TRUE);
    gtk_layer_set_exclusive_zone(win, -1);
    gtk_layer_set_keyboard_mode(
        win, interactive ? GTK_LAYER_SHELL_KEYBOARD_MODE_EXCLUSIVE : GTK_LAYER_SHELL_KEYBOARD_MODE_NONE);
    if (monitor) gtk_layer_set_monitor(win, monitor);
}

void set_greeter_busy(GreeterApp *ga, bool busy) {
    ga->busy = busy;
    if (ga->user_dropdown) gtk_widget_set_sensitive(ga->user_dropdown, !busy);
    if (ga->user_entry) gtk_widget_set_sensitive(ga->user_entry, !busy);
    if (ga->pass_entry) gtk_widget_set_sensitive(ga->pass_entry, !busy);
    if (ga->login_btn) {
        gtk_widget_set_sensitive(ga->login_btn, !busy);
        gtk_button_set_label(GTK_BUTTON(ga->login_btn), busy ? "正在验证..." : "登录桌面");
    }
}

std::string selected_username(GreeterApp *ga) {
    if (ga->user_dropdown && !ga->users.empty()) {
        guint idx = gtk_drop_down_get_selected(GTK_DROP_DOWN(ga->user_dropdown));
        if (idx < ga->users.size()) return ga->users[idx].username;
    }
    if (ga->user_entry) {
        return trim_copy(gtk_editable_get_text(GTK_EDITABLE(ga->user_entry)));
    }
    return "";
}

void trigger_power_action(GreeterApp *ga, const char *action) {
    if (ga->busy) return;
    spinel::process::Options opts;
    opts.argv = {"systemctl", action};
    opts.timeout_ms = 5000;
    spinel::process::start(opts, {}, [ga](spinel::process::Result res) {
        if (!res.ok() && ga->error_label) {
            gtk_label_set_text(GTK_LABEL(ga->error_label), "电源操作受限，请检查 logind 权限。");
        }
    });
}

void submit_login(GreeterApp *ga) {
    if (!ga || ga->busy) return;
    std::string username = selected_username(ga);
    std::string password = ga->pass_entry
        ? std::string(gtk_editable_get_text(GTK_EDITABLE(ga->pass_entry)))
        : std::string();

    if (username.empty()) {
        gtk_label_set_text(GTK_LABEL(ga->error_label), "请选择或输入用户名。");
        return;
    }
    if (password.empty()) {
        gtk_label_set_text(GTK_LABEL(ga->error_label), "请输入登录密码。");
        if (ga->pass_entry) gtk_widget_grab_focus(ga->pass_entry);
        return;
    }

    const char *sock_env = std::getenv("GREETD_SOCK");
    std::string sock_path = (sock_env && *sock_env) ? std::string(sock_env) : std::string();
    if (sock_path.empty()) {
        std::fill(password.begin(), password.end(), '\0');
        gtk_label_set_text(GTK_LABEL(ga->error_label), "未检测到 GREETD_SOCK（请通过 greetd 启动）。");
        return;
    }

    gtk_label_set_text(GTK_LABEL(ga->error_label), "");
    set_greeter_busy(ga, true);

    struct LoginReq {
        GreeterApp *ga = nullptr;
        std::string sock_path;
        std::string username;
        std::string password;
    };
    auto *req = new LoginReq{ga, std::move(sock_path), std::move(username), std::move(password)};
    std::fill(password.begin(), password.end(), '\0');

    g_autoptr(GTask) task = g_task_new(nullptr, nullptr, +[](GObject *, GAsyncResult *res, gpointer data) {
        auto *ga_ptr = static_cast<GreeterApp *>(data);
        g_autoptr(GError) err = nullptr;
        std::unique_ptr<spinel::greeter::AuthResult> auth(
            static_cast<spinel::greeter::AuthResult *>(g_task_propagate_pointer(G_TASK(res), &err)));
        if (!auth) {
            set_greeter_busy(ga_ptr, false);
            gtk_label_set_text(GTK_LABEL(ga_ptr->error_label), "登录验证出现内部错误。");
            return;
        }
        if (auth->outcome == spinel::greeter::AuthOutcome::Success) {
            g_application_quit(G_APPLICATION(ga_ptr->app));
            return;
        }
        set_greeter_busy(ga_ptr, false);
        if (ga_ptr->pass_entry) {
            gtk_editable_set_text(GTK_EDITABLE(ga_ptr->pass_entry), "");
            gtk_widget_grab_focus(ga_ptr->pass_entry);
        }
        gtk_label_set_text(GTK_LABEL(ga_ptr->error_label),
                           auth->message.empty() ? "用户名或密码错误，请重试。" : auth->message.c_str());
    }, ga);

    g_task_set_task_data(task, req, +[](gpointer p) {
        auto *r = static_cast<LoginReq *>(p);
        std::fill(r->password.begin(), r->password.end(), '\0');
        r->password.clear();
        delete r;
    });

    g_task_run_in_thread(task, +[](GTask *task, gpointer, gpointer data, GCancellable *) {
        auto *r = static_cast<LoginReq *>(data);
        auto res = spinel::greeter::authenticate_and_start_session(
            r->sock_path, r->username, r->password, {"/usr/local/bin/start-spinel-desktop"});
        std::fill(r->password.begin(), r->password.end(), '\0');
        r->password.clear();
        g_task_return_pointer(task, new spinel::greeter::AuthResult(std::move(res)),
                              +[](gpointer p) { delete static_cast<spinel::greeter::AuthResult *>(p); });
    });
}

GtkWidget *build_logo_widget() {
    std::error_code ec;
    for (const char *cand : {
             "/usr/share/pixmaps/spinelos.png",
             "/usr/share/icons/hicolor/256x256/apps/spinelos.png",
             "/usr/share/spinel-shell/ui/spinel-logo.png",
         }) {
        if (fs::is_regular_file(cand, ec)) {
            GtkWidget *pic = gtk_picture_new_for_filename(cand);
            gtk_widget_set_size_request(pic, 64, 64);
            gtk_picture_set_can_shrink(GTK_PICTURE(pic), TRUE);
            gtk_picture_set_content_fit(GTK_PICTURE(pic), GTK_CONTENT_FIT_CONTAIN);
            gtk_widget_set_halign(pic, GTK_ALIGN_CENTER);
            return pic;
        }
    }
    GtkWidget *ico = gtk_image_new_from_icon_name("system-lock-screen-symbolic");
    gtk_image_set_pixel_size(GTK_IMAGE(ico), 56);
    return ico;
}

void build_primary_ui(GreeterApp *ga, GtkWindow *win) {
    GtkWidget *root = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);

    // Top bar
    GtkWidget *topbar = gtk_center_box_new();
    gtk_widget_add_css_class(topbar, "sg-topbar");

    GtkWidget *host_lbl = gtk_label_new(read_hostname_str().c_str());
    gtk_widget_add_css_class(host_lbl, "sg-host");
    gtk_center_box_set_start_widget(GTK_CENTER_BOX(topbar), host_lbl);

    ga->clock_label = gtk_label_new(format_clock_str().c_str());
    gtk_widget_add_css_class(ga->clock_label, "sg-clock");
    gtk_center_box_set_center_widget(GTK_CENTER_BOX(topbar), ga->clock_label);

    GtkWidget *power_box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    ga->reboot_btn = gtk_button_new_with_label("重启");
    gtk_widget_add_css_class(ga->reboot_btn, "sg-power-btn");
    g_signal_connect(ga->reboot_btn, "clicked", G_CALLBACK(+[](GtkButton *, gpointer d) {
        trigger_power_action(static_cast<GreeterApp *>(d), "reboot");
    }), ga);

    ga->poweroff_btn = gtk_button_new_with_label("关机");
    gtk_widget_add_css_class(ga->poweroff_btn, "sg-power-btn");
    g_signal_connect(ga->poweroff_btn, "clicked", G_CALLBACK(+[](GtkButton *, gpointer d) {
        trigger_power_action(static_cast<GreeterApp *>(d), "poweroff");
    }), ga);

    gtk_box_append(GTK_BOX(power_box), ga->reboot_btn);
    gtk_box_append(GTK_BOX(power_box), ga->poweroff_btn);
    gtk_center_box_set_end_widget(GTK_CENTER_BOX(topbar), power_box);
    gtk_box_append(GTK_BOX(root), topbar);

    // Center card
    GtkWidget *center_wrap = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_widget_set_vexpand(center_wrap, TRUE);
    gtk_widget_set_valign(center_wrap, GTK_ALIGN_CENTER);
    gtk_widget_set_halign(center_wrap, GTK_ALIGN_CENTER);

    GtkWidget *card = gtk_box_new(GTK_ORIENTATION_VERTICAL, 14);
    gtk_widget_add_css_class(card, "sg-card");

    gtk_box_append(GTK_BOX(card), build_logo_widget());

    GtkWidget *title = gtk_label_new("Spinel OS");
    gtk_widget_add_css_class(title, "sg-title");
    gtk_widget_set_halign(title, GTK_ALIGN_CENTER);
    gtk_box_append(GTK_BOX(card), title);

    GtkWidget *subtitle = gtk_label_new("输入账户密码以解锁桌面与密钥环");
    gtk_widget_add_css_class(subtitle, "sg-subtitle");
    gtk_widget_set_halign(subtitle, GTK_ALIGN_CENTER);
    gtk_box_append(GTK_BOX(card), subtitle);

    GtkWidget *ulbl = gtk_label_new("账户");
    gtk_widget_add_css_class(ulbl, "sg-field-label");
    gtk_widget_set_halign(ulbl, GTK_ALIGN_START);
    gtk_box_append(GTK_BOX(card), ulbl);

    ga->users = spinel::greeter::list_login_users();
    if (!ga->users.empty()) {
        GtkStringList *list = gtk_string_list_new(nullptr);
        for (const auto &u : ga->users) {
            std::string label = (u.display_name == u.username)
                ? u.username
                : (u.display_name + " (" + u.username + ")");
            gtk_string_list_append(list, label.c_str());
        }
        ga->user_dropdown = gtk_drop_down_new(G_LIST_MODEL(list), nullptr);
        gtk_widget_add_css_class(ga->user_dropdown, "sg-dropdown");
        gtk_box_append(GTK_BOX(card), ga->user_dropdown);
    } else {
        ga->user_entry = gtk_entry_new();
        gtk_widget_add_css_class(ga->user_entry, "sg-input");
        gtk_entry_set_placeholder_text(GTK_ENTRY(ga->user_entry), "输入用户名");
        gtk_box_append(GTK_BOX(card), ga->user_entry);
    }

    GtkWidget *plbl = gtk_label_new("密码");
    gtk_widget_add_css_class(plbl, "sg-field-label");
    gtk_widget_set_halign(plbl, GTK_ALIGN_START);
    gtk_box_append(GTK_BOX(card), plbl);

    ga->pass_entry = gtk_password_entry_new();
    gtk_password_entry_set_show_peek_icon(GTK_PASSWORD_ENTRY(ga->pass_entry), TRUE);
    gtk_widget_add_css_class(ga->pass_entry, "sg-input");
    g_signal_connect(ga->pass_entry, "activate", G_CALLBACK(+[](GtkEntry *, gpointer d) {
        submit_login(static_cast<GreeterApp *>(d));
    }), ga);
    gtk_box_append(GTK_BOX(card), ga->pass_entry);

    ga->error_label = gtk_label_new("");
    gtk_widget_add_css_class(ga->error_label, "sg-error");
    gtk_widget_set_halign(ga->error_label, GTK_ALIGN_START);
    gtk_label_set_wrap(GTK_LABEL(ga->error_label), TRUE);
    gtk_box_append(GTK_BOX(card), ga->error_label);

    ga->login_btn = gtk_button_new_with_label("登录桌面");
    gtk_widget_add_css_class(ga->login_btn, "sg-submit");
    g_signal_connect(ga->login_btn, "clicked", G_CALLBACK(+[](GtkButton *, gpointer d) {
        submit_login(static_cast<GreeterApp *>(d));
    }), ga);
    gtk_box_append(GTK_BOX(card), ga->login_btn);

    gtk_box_append(GTK_BOX(center_wrap), card);
    gtk_box_append(GTK_BOX(root), center_wrap);

    gtk_window_set_child(win, root);
}

void on_activate(GtkApplication *app, gpointer user_data) {
    auto *ga = static_cast<GreeterApp *>(user_data);
    if (ga->primary_win) {
        gtk_window_present(ga->primary_win);
        return;
    }

    apply_greeter_css();

    GdkDisplay *disp = gdk_display_get_default();
    GListModel *monitors = disp ? gdk_display_get_monitors(disp) : nullptr;
    guint n_mon = monitors ? g_list_model_get_n_items(monitors) : 0;

    GdkMonitor *primary_mon = nullptr;
    if (n_mon > 0) {
        primary_mon = GDK_MONITOR(g_list_model_get_item(monitors, 0));
    }

    ga->primary_win = GTK_WINDOW(gtk_application_window_new(app));
    configure_fullscreen_layer(ga->primary_win, primary_mon, true);
    build_primary_ui(ga, ga->primary_win);
    if (primary_mon) g_object_unref(primary_mon);

    for (guint i = 1; i < n_mon; ++i) {
        GdkMonitor *extra = GDK_MONITOR(g_list_model_get_item(monitors, i));
        GtkWindow *ew = GTK_WINDOW(gtk_application_window_new(app));
        configure_fullscreen_layer(ew, extra, false);
        gtk_window_present(ew);
        ga->extra_wins.push_back(ew);
        if (extra) g_object_unref(extra);
    }

    ga->clock_timer = g_timeout_add_seconds(10, +[](gpointer d) -> gboolean {
        auto *g = static_cast<GreeterApp *>(d);
        if (g->clock_label) {
            gtk_label_set_text(GTK_LABEL(g->clock_label), format_clock_str().c_str());
        }
        return G_SOURCE_CONTINUE;
    }, ga);

    gtk_window_present(ga->primary_win);
    if (ga->pass_entry) gtk_widget_grab_focus(ga->pass_entry);
}

}  // namespace

int main(int argc, char **argv) {
    setenv("GSK_RENDERER", "cairo", 0);
    GreeterApp ga;
    ga.app = gtk_application_new("org.spinelos.greeter", G_APPLICATION_NON_UNIQUE);
    g_signal_connect(ga.app, "activate", G_CALLBACK(on_activate), &ga);
    int status = g_application_run(G_APPLICATION(ga.app), argc, argv);
    if (ga.clock_timer) {
        g_source_remove(ga.clock_timer);
        ga.clock_timer = 0;
    }
    g_object_unref(ga.app);
    return status;
}
