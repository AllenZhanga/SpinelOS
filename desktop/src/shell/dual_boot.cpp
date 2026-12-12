#include "shell/dual_boot.hpp"
#include "common.hpp"
#include "native_shell.hpp"
#include "spinel_dialog.hpp"

#include <utility>

namespace dual_boot {
namespace {

constexpr char helper[] = "/usr/local/bin/spinel-dual-boot";
bool available = false;
bool busy = false;

void on_restart(GObject *source, GAsyncResult *result, gpointer) {
    busy = false;
    auto *process = G_SUBPROCESS(source);
    if (g_subprocess_wait_check_finish(process, result, nullptr)) return;
    const int status = g_subprocess_get_if_exited(process) ? g_subprocess_get_exit_status(process) : -1;
    if (status == 126) return;  // pkexec authentication cancelled
    const char *detail = "请在重启前运行 efibootmgr 核对 BootNext，避免意外进入其他系统。";
    if (status == 127) detail = "管理员认证失败，请重试。";
    if (status == 1) detail = "请检查 Windows 启动项和阻止重启的应用，再重试。";
    spinel_show_alert(nullptr, "无法切换到 Windows", detail);
}

}  // namespace

void probe_windows(GtkWidget *item) {
    gtk_widget_set_visible(item, FALSE);
    if (is_live_iso_env() || !g_file_test("/sys/firmware/efi/efivars", G_FILE_TEST_IS_DIR)) return;
    // Once per menu construction, outside the GTK thread. No polling or authentication.
    auto *process = g_subprocess_new(static_cast<GSubprocessFlags>(
        G_SUBPROCESS_FLAGS_STDOUT_SILENCE | G_SUBPROCESS_FLAGS_STDERR_SILENCE),
        nullptr, helper, "--check", nullptr);
    if (!process) return;
    g_subprocess_wait_check_async(process, nullptr, +[](GObject *source, GAsyncResult *result, gpointer data) {
        auto *child = G_SUBPROCESS(source);
        available = g_subprocess_wait_check_finish(child, result, nullptr);
        // Root-only EFI variables require a deliberate authenticated check in the manager.
        const bool restricted = g_subprocess_get_if_exited(child) && g_subprocess_get_exit_status(child) == 4;
        if (restricted) {
            gtk_button_set_label(GTK_BUTTON(data), "双系统管理...");
            g_object_set_data_full(G_OBJECT(data), "spinel-cmd", g_strdup("settings:dual-boot"), g_free);
        }
        gtk_widget_set_visible(GTK_WIDGET(data), available || restricted);
        g_object_unref(data);
    }, g_object_ref(item));
    g_object_unref(process);
}

void confirm_windows(AppState *state) {
    if (!available || busy) return;
    busy = true;
    native_shell_set_cc_visible(state, false);
    SpinelDialogOptions dialog;
    dialog.title = "重启并切换到 Windows？";
    dialog.detail = "重启将关闭所有应用，请先保存工作。仅这一次启动 Windows，默认启动顺序保持不变。";
    dialog.cancel_label = "取消";
    dialog.confirm_label = "重启到 Windows";
    dialog.confirm_tone = SpinelDialogTone::Danger;
    dialog.focus_cancel_by_default = true;
    dialog.on_done = [](bool confirmed) {
        if (!confirmed) { busy = false; return; }
        auto *process = g_subprocess_new(G_SUBPROCESS_FLAGS_NONE, nullptr,
            "/usr/bin/pkexec", helper, "--reboot-windows", nullptr);
        if (!process) {
            busy = false;
            spinel_show_alert(nullptr, "无法切换到 Windows", "无法启动管理员认证。");
            return;
        }
        g_subprocess_wait_check_async(process, nullptr, on_restart, nullptr);
        g_object_unref(process);
    };
    spinel_show_dialog(std::move(dialog));
}
}  // namespace dual_boot
