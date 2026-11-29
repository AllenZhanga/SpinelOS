#include "files_properties_window.hpp"
#include "files_ops.hpp"
#include "files_theme.hpp"
#include "path_statistics.hpp"
#include <sys/stat.h>
#include <memory>
#include <mutex>

namespace spinel::files {
namespace {
struct State {
    GCancellable *cancel = g_cancellable_new();
    GWeakRef window;
    std::mutex mutex;
    PathStatistics stats;
    bool done = false, closed = false;
    GtkLabel *size = nullptr, *allocated = nullptr, *counts = nullptr, *status = nullptr;
    GtkWidget *spinner = nullptr;
    State() { g_weak_ref_init(&window, nullptr); }
    ~State() { g_weak_ref_clear(&window); g_object_unref(cancel); }
};
using Shared = std::shared_ptr<State>;
std::string bytes(std::uintmax_t value) { return format_size(value) + "（" + std::to_string(value) + " 字节）"; }
gboolean tick(gpointer data) {
    auto state = *static_cast<Shared *>(data);
    g_autoptr(GtkWindow) window = GTK_WINDOW(g_weak_ref_get(&state->window));
    if (!window || state->closed) { g_cancellable_cancel(state->cancel); return G_SOURCE_REMOVE; }
    PathStatistics stats; bool done;
    { std::lock_guard lock(state->mutex); stats = state->stats; done = state->done; }
    gtk_label_set_text(state->size, bytes(stats.bytes).c_str());
    gtk_label_set_text(state->allocated, bytes(stats.allocated).c_str());
    std::string counts = std::to_string(stats.files) + " 个文件、" + std::to_string(stats.directories) + " 个文件夹";
    if (stats.links) counts += "、" + std::to_string(stats.links) + " 个符号链接";
    if (stats.other) counts += "、" + std::to_string(stats.other) + " 个其他项目";
    gtk_label_set_text(state->counts, counts.c_str());
    std::string status = !done ? "正在统计，当前结果仍在增长…" : stats.cancelled ? "统计已取消。" : "统计完成。";
    if (stats.unreadable) status = "统计不完整：" + std::to_string(stats.unreadable) + " 项无法读取。\n" + stats.error;
    g_autofree char *valid = g_utf8_make_valid(status.c_str(), -1);
    gtk_label_set_text(state->status, valid);
    if (done) { gtk_spinner_stop(GTK_SPINNER(state->spinner)); gtk_widget_set_visible(state->spinner, FALSE); }
    return done ? G_SOURCE_REMOVE : G_SOURCE_CONTINUE;
}
GtkLabel *row(GtkGrid *grid, int index, const char *title, const std::string &value) {
    auto *name = gtk_label_new(title); gtk_label_set_xalign(GTK_LABEL(name), 0);
    gtk_widget_set_valign(name, GTK_ALIGN_START); gtk_widget_add_css_class(name, "sf-muted");
    gtk_grid_attach(grid, name, 0, index, 1, 1);
    auto *label = GTK_LABEL(gtk_label_new(value.c_str())); gtk_label_set_xalign(label, 0);
    gtk_label_set_selectable(label, TRUE); gtk_label_set_wrap(label, TRUE);
    gtk_label_set_wrap_mode(label, PANGO_WRAP_WORD_CHAR); gtk_label_set_max_width_chars(label, 54);
    gtk_label_set_width_chars(label, 28);
    gtk_widget_set_hexpand(GTK_WIDGET(label), TRUE); gtk_grid_attach(grid, GTK_WIDGET(label), 1, index, 1, 1);
    return label;
}
}
void show_file_properties(GtkApplication *app, GtkWindow *parent, const std::filesystem::path &path) {
    auto state = std::make_shared<State>();
    auto *window = GTK_WINDOW(gtk_application_window_new(app));
    gtk_window_set_title(window, "属性"); gtk_window_set_default_size(window, 560, 480);
    gtk_window_set_transient_for(window, parent); gtk_window_set_destroy_with_parent(window, TRUE);
    gtk_widget_add_css_class(GTK_WIDGET(window), "sf-win"); bind_files_window_theme(window);
    g_weak_ref_set(&state->window, window);
    auto *root = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_window_set_child(window, root);
    auto *scroll = gtk_scrolled_window_new(); gtk_widget_set_vexpand(scroll, TRUE);
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroll), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
    gtk_box_append(GTK_BOX(root), scroll);
    auto *body = gtk_box_new(GTK_ORIENTATION_VERTICAL, 18);
    gtk_widget_set_margin_start(body, 26); gtk_widget_set_margin_end(body, 26);
    gtk_widget_set_margin_top(body, 22);
    gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scroll), body);
    g_autofree char *name = g_filename_display_basename(path.c_str());
    auto *heading = gtk_label_new(name); gtk_label_set_xalign(GTK_LABEL(heading), 0);
    gtk_label_set_ellipsize(GTK_LABEL(heading), PANGO_ELLIPSIZE_MIDDLE);
    gtk_widget_add_css_class(heading, "sf-properties-title"); gtk_box_append(GTK_BOX(body), heading);
    auto *grid = GTK_GRID(gtk_grid_new()); gtk_grid_set_row_spacing(grid, 12); gtk_grid_set_column_spacing(grid, 18);
    gtk_box_append(GTK_BOX(body), GTK_WIDGET(grid));
    struct stat info{}; const bool known = lstat(path.c_str(), &info) == 0;
    row(grid, 0, "类型", !known ? "无法读取" : S_ISDIR(info.st_mode) ? "文件夹" : S_ISLNK(info.st_mode) ? "符号链接" : S_ISREG(info.st_mode) ? "文件" : "其他");
    g_autofree char *display = g_filename_display_name(path.c_str()); row(grid, 1, "完整路径", display);
    state->size = row(grid, 2, "内容大小", "正在统计…");
    state->allocated = row(grid, 3, "占用空间", "正在统计…");
    state->counts = row(grid, 4, "包含", "正在统计…");
    if (known) {
        std::error_code ec; auto permissions = std::filesystem::symlink_status(path, ec).permissions();
        row(grid, 5, "权限", ec ? "无法读取" : format_perms(permissions));
        row(grid, 6, "修改时间", format_time(info.st_mtime));
    }
    auto *detail = gtk_label_new("不跟随符号链接；硬链接仅累计一次大小。统计期间文件变化会影响结果。");
    gtk_label_set_wrap(GTK_LABEL(detail), TRUE); gtk_label_set_xalign(GTK_LABEL(detail), 0);
    gtk_widget_add_css_class(detail, "sf-muted"); gtk_box_append(GTK_BOX(body), detail);
    auto *status_box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    state->spinner = gtk_spinner_new(); gtk_spinner_start(GTK_SPINNER(state->spinner));
    gtk_box_append(GTK_BOX(status_box), state->spinner);
    state->status = GTK_LABEL(gtk_label_new("正在统计…")); gtk_label_set_xalign(state->status, 0);
    gtk_label_set_wrap(state->status, TRUE); gtk_label_set_wrap_mode(state->status, PANGO_WRAP_WORD_CHAR);
    gtk_label_set_max_width_chars(state->status, 58); gtk_widget_add_css_class(GTK_WIDGET(state->status), "sf-muted");
    gtk_box_append(GTK_BOX(status_box), GTK_WIDGET(state->status)); gtk_box_append(GTK_BOX(body), status_box);
    auto *close = gtk_button_new_with_label("关闭"); gtk_widget_add_css_class(close, "sf-tool-btn");
    gtk_widget_add_css_class(close, "sf-properties-close");
    gtk_widget_set_margin_start(close, 26); gtk_widget_set_margin_end(close, 26);
    gtk_widget_set_margin_top(close, 18); gtk_widget_set_margin_bottom(close, 22);
    gtk_widget_set_halign(close, GTK_ALIGN_END); gtk_box_append(GTK_BOX(root), close);
    g_signal_connect_swapped(close, "clicked", G_CALLBACK(gtk_window_close), window);
    auto *owner = new Shared(state);
    g_object_set_data_full(G_OBJECT(window), "properties-state", owner, +[](gpointer data) { delete static_cast<Shared *>(data); });
    g_signal_connect(window, "unrealize", G_CALLBACK(+[](GtkWidget *, gpointer data) {
        auto state = *static_cast<Shared *>(data); state->closed = true; g_cancellable_cancel(state->cancel);
    }), owner);
    g_timeout_add_full(G_PRIORITY_DEFAULT, 100, tick, new Shared(state), +[](gpointer data) { delete static_cast<Shared *>(data); });
    g_autoptr(GTask) task = g_task_new(nullptr, state->cancel, nullptr, nullptr);
    struct Work { Shared state; std::filesystem::path path; };
    g_task_set_task_data(task, new Work{state, path}, +[](gpointer data) { delete static_cast<Work *>(data); });
    g_task_run_in_thread(task, +[](GTask *task, gpointer, gpointer data, GCancellable *cancel) {
        auto &work = *static_cast<Work *>(data); PathStatistics stats;
        try { stats = path_statistics(work.path, cancel, [&](const PathStatistics &value) {
            std::lock_guard lock(work.state->mutex); work.state->stats = value;
        }); }
        catch (const std::exception &error) { stats.unreadable = 1; stats.error = error.what(); }
        catch (...) { stats.unreadable = 1; stats.error = "统计发生未知错误。"; }
        { std::lock_guard lock(work.state->mutex); work.state->stats = stats; work.state->done = true; }
        g_task_return_boolean(task, TRUE);
    });
    gtk_window_set_focus(window, close); gtk_window_present(window);
}
}
