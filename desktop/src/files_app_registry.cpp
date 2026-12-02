#include "files_app_registry.hpp"
#include "common.hpp"
#include "files_ops.hpp"
#include "spinel_dialog.hpp"

#include <cctype>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

namespace fs = std::filesystem;

namespace spinel::files {
namespace {

std::string extract_asar_png_icon(const fs::path &asar_path, const std::string &slug) {
    std::ifstream ifs(asar_path, std::ios::binary | std::ios::ate);
    if (!ifs.is_open()) return "";
    std::streamsize total_sz = ifs.tellg();
    if (total_sz < 32) return "";
    ifs.seekg(0, std::ios::beg);

    uint8_t hdr[16]{};
    if (!ifs.read(reinterpret_cast<char *>(hdr), 16)) return "";
    auto u32le = [](const uint8_t *p) -> uint32_t {
        return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
               (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
    };
    uint32_t pickle_sz = u32le(hdr + 4);
    uint32_t jlen = u32le(hdr + 12);
    if (jlen == 0 || jlen > 4u * 1024u * 1024u || 8ULL + pickle_sz > static_cast<uint64_t>(total_sz)) {
        return "";
    }

    std::string jstr(jlen, '\0');
    if (!ifs.read(&jstr[0], jlen)) return "";
    uint64_t base_offset = 8ULL + pickle_sz;

    for (const char *key : {"\"icon.png\":{", "\"code.png\":{", "\"logo.png\":{", "\"app.png\":{"}) {
        size_t pos = jstr.find(key);
        if (pos == std::string::npos) continue;
        size_t obj_start = jstr.find('{', pos);
        size_t obj_end = jstr.find('}', obj_start);
        if (obj_start == std::string::npos || obj_end == std::string::npos) continue;
        std::string sub = jstr.substr(obj_start, obj_end - obj_start + 1);

        auto find_uint = [&](const char *field, uint64_t &out_val) -> bool {
            size_t fp = sub.find(field);
            if (fp == std::string::npos) return false;
            fp = sub.find(':', fp);
            if (fp == std::string::npos) return false;
            ++fp;
            while (fp < sub.size() && (sub[fp] == ' ' || sub[fp] == '"')) ++fp;
            if (fp >= sub.size() || !std::isdigit(static_cast<unsigned char>(sub[fp]))) return false;
            out_val = std::strtoull(sub.c_str() + fp, nullptr, 10);
            return true;
        };

        uint64_t sz = 0, off = 0;
        if (!find_uint("\"size\"", sz) || !find_uint("\"offset\"", off)) continue;
        if (sz < 16 || sz > 4ULL * 1024 * 1024 || base_offset + off + sz > static_cast<uint64_t>(total_sz)) continue;

        std::string bytes(sz, '\0');
        ifs.seekg(static_cast<std::streamoff>(base_offset + off), std::ios::beg);
        if (!ifs.read(&bytes[0], static_cast<std::streamsize>(sz))) continue;
        static const uint8_t kPngMagic[8] = {0x89, 'P', 'N', 'G', '\r', '\n', 0x1a, '\n'};
        if (std::memcmp(bytes.data(), kPngMagic, 8) != 0) continue;

        std::error_code ec;
        fs::path icon_dir = fs::path(home_dir()) / ".local/share/icons/hicolor/256x256/apps";
        fs::create_directories(icon_dir, ec);
        fs::path out_png = icon_dir / ("spinelos-user-" + slug + ".png");
        std::ofstream ofs(out_png, std::ios::binary);
        if (ofs.is_open()) {
            ofs.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
            return out_png.string();
        }
    }
    return "";
}

std::string find_nearby_app_icon(const fs::path &exe_path, const std::string &slug) {
    std::error_code ec;
    fs::path dir = exe_path.parent_path();
    std::string stem_low = to_lower_copy(exe_path.stem().string());
    const std::vector<fs::path> probe_dirs = {dir, dir / "resources", dir / "icons"};
    std::string fallback;
    for (const auto &d : probe_dirs) {
        if (!fs::is_directory(d, ec)) continue;
        for (const auto &ent : fs::directory_iterator(d, ec)) {
            if (!ent.is_regular_file(ec)) continue;
            std::string fn = ent.path().filename().string();
            std::string fn_low = to_lower_copy(fn);
            std::string ext = to_lower_copy(ent.path().extension().string());
            if (fn == ".DirIcon" || ext == ".png" || ext == ".svg") {
                if (!stem_low.empty() && fn_low.find(stem_low) != std::string::npos) {
                    return ent.path().string();
                }
                if (fn == ".DirIcon" || fn_low == "icon.png" || fn_low == "icon.svg") {
                    return ent.path().string();
                }
                if (fallback.empty()) fallback = ent.path().string();
            }
        }
    }
    if (!fallback.empty()) return fallback;
    fs::path asar = dir / "resources/app.asar";
    if (fs::is_regular_file(asar, ec)) {
        std::string extracted = extract_asar_png_icon(asar, slug);
        if (!extracted.empty()) return extracted;
    }
    return "application-x-executable";
}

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
        std::string icon = find_nearby_app_icon(c->target, slug);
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
