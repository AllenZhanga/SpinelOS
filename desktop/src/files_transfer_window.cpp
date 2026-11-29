#include "files_transfer_window.hpp"
#include "files_theme.hpp"
#include "common.hpp"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <memory>
#include <mutex>

namespace spinel::files {
namespace {
using Clock = std::chrono::steady_clock;
struct State {
    GCancellable *cancel = g_cancellable_new();
    std::mutex mutex;
    TransferProgress progress;
    TransferResult result;
    bool done = false, presented = false, copy = true, error_displayed = false;
    GWeakRef window;
    bool closed = false;
    GtkWidget *title = nullptr, *current = nullptr, *amount = nullptr, *bar = nullptr, *cancel_button = nullptr;
    Clock::time_point started = Clock::now(), transfer_started{};
    std::function<void(const TransferResult &)> finished;
    State() { g_weak_ref_init(&window, nullptr); }
    ~State() { g_weak_ref_clear(&window); g_object_unref(cancel); }
};
using Shared = std::shared_ptr<State>;
void request_cancel(State &state) {
    g_autoptr(GtkWindow) window = GTK_WINDOW(g_weak_ref_get(&state.window));
    if (!window || state.closed || !gtk_window_get_application(window)) return;
    if (state.error_displayed) { gtk_window_destroy(window); return; }
    TransferPhase phase;
    { std::lock_guard lock(state.mutex); phase = state.progress.phase; }
    if (phase == TransferPhase::Finalizing || phase == TransferPhase::Cleaning) return;
    g_cancellable_cancel(state.cancel);
    gtk_widget_set_sensitive(state.cancel_button, FALSE);
    gtk_label_set_text(GTK_LABEL(state.title), "正在取消传输…");
}
gboolean tick(gpointer data) {
    auto state = *static_cast<Shared *>(data);
    g_autoptr(GtkWindow) window = GTK_WINDOW(g_weak_ref_get(&state->window));
    TransferProgress progress;
    TransferResult result;
    bool done;
    { std::lock_guard lock(state->mutex); progress = state->progress; done = state->done; if (done) result = state->result; }
    if (!window || state->closed || !gtk_window_get_application(window)) {
        g_cancellable_cancel(state->cancel);
        if (!done) return G_SOURCE_CONTINUE;
        auto finished = std::move(state->finished);
        if (finished) finished(result);
        return G_SOURCE_REMOVE;
    }
    if (done) {
        auto finished = std::move(state->finished);
        if (finished) finished(result);
        if (state->closed || !gtk_window_get_application(window)) return G_SOURCE_REMOVE;
        if (!result.ok && !result.cancelled) {
            state->error_displayed = true;
            gtk_label_set_text(GTK_LABEL(state->title), state->copy ? "复制失败" : "移动失败");
            g_autofree char *path = g_filename_display_name(progress.current.c_str());
            gtk_label_set_text(GTK_LABEL(state->current), path);
            gtk_label_set_text(GTK_LABEL(state->amount), result.error.c_str());
            gtk_widget_set_visible(state->bar, FALSE);
            gtk_button_set_icon_name(GTK_BUTTON(state->cancel_button), "window-close-symbolic");
            gtk_image_set_pixel_size(GTK_IMAGE(gtk_button_get_child(GTK_BUTTON(state->cancel_button))), 24);
            gtk_widget_set_sensitive(state->cancel_button, TRUE);
            gtk_widget_set_tooltip_text(state->cancel_button, "关闭");
            gtk_accessible_update_property(GTK_ACCESSIBLE(state->cancel_button), GTK_ACCESSIBLE_PROPERTY_LABEL, "关闭", -1);
            gtk_window_present(window);
        } else gtk_window_destroy(window);
        return G_SOURCE_REMOVE;
    }
    const auto now = Clock::now();
    if (!state->presented && now - state->started >= std::chrono::milliseconds(250)) {
        gtk_window_present(window); state->presented = true;
    }
    const bool copying = progress.phase == TransferPhase::Transferring;
    const bool cancelling = g_cancellable_is_cancelled(state->cancel);
    const char *title = progress.phase == TransferPhase::Scanning ? "正在统计文件…"
        : progress.phase == TransferPhase::Cleaning ? "正在清理未完成的副本…"
        : progress.phase == TransferPhase::Finalizing ? "正在完成文件操作…"
        : cancelling ? "正在取消传输…" : state->copy ? "正在复制文件…" : "正在移动文件…";
    gtk_label_set_text(GTK_LABEL(state->title), title);
    gtk_widget_set_sensitive(state->cancel_button, !cancelling && progress.phase != TransferPhase::Finalizing && progress.phase != TransferPhase::Cleaning);
    g_autofree char *filename = g_filename_display_basename(progress.current.c_str());
    g_autofree char *path = g_filename_display_name(progress.current.c_str());
    gtk_label_set_text(GTK_LABEL(state->current), filename);
    gtk_widget_set_tooltip_text(state->current, path);
    std::string text;
    if (progress.phase == TransferPhase::Scanning) {
        text = "已发现 " + std::to_string(progress.total_items) + " 项 · " + format_size(progress.total_bytes);
    } else {
        text = std::to_string(progress.items_done) + " / " + std::to_string(progress.total_items) + " 项";
        if (progress.total_bytes) text += " · " + format_size(progress.bytes_done) + " / " + format_size(progress.total_bytes);
    }
    gtk_progress_bar_set_show_text(GTK_PROGRESS_BAR(state->bar), copying && !cancelling);
    if (copying && !cancelling) {
        if (state->transfer_started == Clock::time_point{}) state->transfer_started = now;
        const double elapsed = std::chrono::duration<double>(now - state->transfer_started).count();
        if (elapsed > 1 && progress.bytes_done && progress.total_bytes > progress.bytes_done) {
            const double speed = progress.bytes_done / elapsed;
            text += "\n" + format_size(static_cast<std::uintmax_t>(speed)) + "/s";
            const double seconds = (progress.total_bytes - progress.bytes_done) / speed;
            if (std::isfinite(seconds) && seconds < 86400) {
                const auto count = static_cast<unsigned>(std::ceil(seconds));
                text += count < 60 ? " · 约剩 " + std::to_string(count) + " 秒" : " · 约剩 " + std::to_string((count + 59) / 60) + " 分钟";
            }
        }
        double fraction = progress.total_bytes ? static_cast<double>(progress.bytes_done) / progress.total_bytes
            : progress.total_items ? static_cast<double>(progress.items_done) / progress.total_items : 0;
        gtk_progress_bar_set_fraction(GTK_PROGRESS_BAR(state->bar), std::clamp(fraction, 0., .99));
    } else gtk_progress_bar_pulse(GTK_PROGRESS_BAR(state->bar));
    gtk_label_set_text(GTK_LABEL(state->amount), text.c_str());
    return G_SOURCE_CONTINUE;
}
}
bool start_files_transfer(GtkApplication *app, GtkWindow *parent, std::vector<std::filesystem::path> sources,
                          std::filesystem::path target, bool copy,
                          std::function<void(const TransferResult &)> finished) {
    auto state = std::make_shared<State>(); state->copy = copy; state->finished = std::move(finished);
    if (!launch_async_task("files:xfer", [state, sources = std::move(sources), target = std::move(target), copy] {
        TransferResult result;
        try {
            TransferOptions options{state->cancel, [state](const TransferProgress &progress) {
                std::lock_guard lock(state->mutex); state->progress = progress;
            }};
            result.ok = move_or_copy_paths_to_dir(sources, target, copy, result.results, result.error, options);
        } catch (const std::exception &error) { result.error = error.what(); }
        catch (...) { result.error = "文件传输发生未知错误。"; }
        std::lock_guard lock(state->mutex);
        result.cancelled = !result.ok && state->progress.phase == TransferPhase::Cancelled;
        state->result = std::move(result); state->done = true;
    })) return false;
    auto *window = GTK_WINDOW(gtk_application_window_new(app));
    g_weak_ref_set(&state->window, window);
    gtk_window_set_title(window, copy ? "复制文件" : "移动文件");
    gtk_window_set_default_size(window, 480, 210);
    gtk_window_set_resizable(window, FALSE);
    gtk_window_set_transient_for(window, parent);
    gtk_window_set_destroy_with_parent(window, FALSE);
    gtk_widget_add_css_class(GTK_WIDGET(window), "sf-win");
    bind_files_window_theme(window);
    auto *body = gtk_box_new(GTK_ORIENTATION_VERTICAL, 12);
    gtk_widget_set_margin_start(body, 24); gtk_widget_set_margin_end(body, 24);
    gtk_widget_set_margin_top(body, 22); gtk_widget_set_margin_bottom(body, 22);
    gtk_window_set_child(window, body);
    auto *head = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
    state->title = gtk_label_new("正在准备文件传输…");
    gtk_widget_add_css_class(state->title, "sf-transfer-title");
    gtk_label_set_xalign(GTK_LABEL(state->title), 0); gtk_widget_set_hexpand(state->title, TRUE);
    gtk_box_append(GTK_BOX(head), state->title);
    state->cancel_button = gtk_button_new_from_icon_name("process-stop-symbolic");
    gtk_image_set_pixel_size(GTK_IMAGE(gtk_button_get_child(GTK_BUTTON(state->cancel_button))), 24);
    gtk_widget_add_css_class(state->cancel_button, "sf-tool-btn");
    gtk_widget_set_tooltip_text(state->cancel_button, "取消传输");
    gtk_accessible_update_property(GTK_ACCESSIBLE(state->cancel_button), GTK_ACCESSIBLE_PROPERTY_LABEL, "取消传输", -1);
    gtk_box_append(GTK_BOX(head), state->cancel_button); gtk_box_append(GTK_BOX(body), head);
    state->current = gtk_label_new(""); gtk_label_set_xalign(GTK_LABEL(state->current), 0);
    gtk_label_set_ellipsize(GTK_LABEL(state->current), PANGO_ELLIPSIZE_MIDDLE);
    gtk_label_set_single_line_mode(GTK_LABEL(state->current), TRUE);
    gtk_widget_add_css_class(state->current, "sf-muted"); gtk_box_append(GTK_BOX(body), state->current);
    state->bar = gtk_progress_bar_new();
    gtk_widget_add_css_class(state->bar, "sf-drive-prog");
    gtk_accessible_update_property(GTK_ACCESSIBLE(state->bar), GTK_ACCESSIBLE_PROPERTY_LABEL, "文件传输进度", -1);
    gtk_box_append(GTK_BOX(body), state->bar);
    state->amount = gtk_label_new(""); gtk_label_set_xalign(GTK_LABEL(state->amount), 0);
    gtk_label_set_wrap(GTK_LABEL(state->amount), TRUE);
    gtk_label_set_wrap_mode(GTK_LABEL(state->amount), PANGO_WRAP_WORD_CHAR); gtk_widget_add_css_class(state->amount, "sf-muted");
    gtk_box_append(GTK_BOX(body), state->amount);
    // Both widget signals and the main-loop timer own state independently of
    // the worker. No worker touches GTK or a destroyed folder window.
    auto *owner = new Shared(state);
    g_object_set_data_full(G_OBJECT(window), "transfer-state", owner, +[](gpointer data) { delete static_cast<Shared *>(data); });
    g_signal_connect(state->cancel_button, "clicked", G_CALLBACK(+[](GtkButton *, gpointer data) { request_cancel(**static_cast<Shared *>(data)); }), owner);
    g_signal_connect(window, "unrealize", G_CALLBACK(+[](GtkWidget *, gpointer data) {
        auto state = *static_cast<Shared *>(data);
        state->closed = true; g_cancellable_cancel(state->cancel);
    }), owner);
    g_signal_connect(window, "close-request", G_CALLBACK(+[](GtkWindow *, gpointer data) -> gboolean {
        auto state = *static_cast<Shared *>(data);
        if (state->error_displayed) return FALSE;
        request_cancel(*state); return TRUE;
    }), owner);
    g_timeout_add_full(G_PRIORITY_DEFAULT, 100, tick, new Shared(state), +[](gpointer data) { delete static_cast<Shared *>(data); });
    return true;
}
}
