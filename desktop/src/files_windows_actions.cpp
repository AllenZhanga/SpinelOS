#include "files_windows_actions.hpp"
#include "windows_runtime_window.hpp"
#include "windows_apps_window.hpp"
#include "wine_launcher.hpp"
#include "spinel_dialog.hpp"
#include "common.hpp"
#include <memory>

namespace {
struct StatusRef {
    GWeakRef window, label;
    StatusRef(GtkWindow *owner, GtkLabel *status) { g_weak_ref_init(&window, owner); g_weak_ref_init(&label, status); }
    ~StatusRef() { g_weak_ref_clear(&window); g_weak_ref_clear(&label); }
    void set(const std::string &text) {
        g_autoptr(GtkLabel) status = GTK_LABEL(g_weak_ref_get(&label));
        if (status) gtk_label_set_text(status, text.c_str());
    }
};
}
bool open_store_for_missing_wine(GtkWindow *parent, const GError *launch_error) {
    if (!g_error_matches(launch_error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND) || wine_is_available()) return false;
    g_autoptr(GError) error = nullptr;
    if (open_wine_store(parent, &error)) return true;
    append_app_log("[Wine] 无法打开应用商店：" + std::string(error->message)); return false;
}
void launch_files_windows_target(GtkWindow *parent, GtkLabel *status, const std::filesystem::path &path) {
    auto ref = std::make_shared<StatusRef>(parent, status);
    ref->set("正在查询 Windows 兼容环境…");
    run_windows_action(parent, [path](GCancellable *cancel, GError **error) {
        return launch_windows_executable(path, error, cancel);
    }, [ref, path](GtkWindow *window, GSubprocess *process, const GError *error) {
        if (!process) {
            if (g_error_matches(error, G_IO_ERROR, G_IO_ERROR_NOT_INITIALIZED)) {
                show_windows_runtime_dialog(window, path, true); return;
            }
            if (open_store_for_missing_wine(window, error)) {
                ref->set("请先准备 Windows 兼容环境，再重新打开此文件。"); return;
            }
            ref->set("无法启动 Windows 程序，可重试。");
            spinel_show_alert(window, "无法启动 Windows 程序", error->message); return;
        }
        g_autofree char *name = g_filename_display_basename(path.c_str());
        ref->set("正在启动 Windows 程序 " + std::string(name) + "。首次运行会初始化虚拟 C 盘。");
        auto *owner = new std::shared_ptr<StatusRef>(ref);
        g_subprocess_wait_check_async(process, nullptr, +[](GObject *object, GAsyncResult *result, gpointer data) {
            std::unique_ptr<std::shared_ptr<StatusRef>> owner(static_cast<std::shared_ptr<StatusRef> *>(data));
            auto ref = *owner; g_autoptr(GError) error = nullptr;
            if (g_subprocess_wait_check_finish(G_SUBPROCESS(object), result, &error)) return;
            g_autoptr(GtkWindow) window = GTK_WINDOW(g_weak_ref_get(&ref->window));
            if (!window || !gtk_window_get_application(window)) return;
            if (error->domain == G_SPAWN_EXIT_ERROR) {
                ref->set("Windows 程序已退出（代码 " + std::to_string(error->code) + "）。"); return;
            }
            spinel_show_alert(window, "Windows 程序运行失败", std::string(error->message) + "\n日志位于 " + spinel_state_dir() + "/apps.log");
        }, owner);
    });
}
