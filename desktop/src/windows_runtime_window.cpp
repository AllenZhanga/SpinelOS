#include "windows_runtime_window.hpp"
#include "windows_runtime.hpp"
#include "wine_launcher.hpp"
#include "files_theme.hpp"
#include "spinel_dialog.hpp"

#include <memory>

namespace {
struct RuntimeDialog {
    GtkWindow *window;
    GtkDropDown *engine;
    GtkLabel *status;
    GtkTextBuffer *output;
    GtkWidget *apply;
    std::filesystem::path target;
    bool run_after;
    bool busy = false;
    GSubprocess *process = nullptr;
    GCancellable *cancel = g_cancellable_new();
    ~RuntimeDialog() {
        // Closing progress does not interrupt extraction halfway through or
        // terminate Windows applications. The helper completes atomically.
        g_cancellable_cancel(cancel);
        g_clear_object(&cancel);
        g_clear_object(&process);
    }
};

struct DialogRef {
    GWeakRef window;
    explicit DialogRef(GtkWindow *value) { g_weak_ref_init(&window, value); }
    ~DialogRef() { g_weak_ref_clear(&window); }
};

constexpr const char *engines[] = {"umu", "ge", "dw"};

void stream_line(GDataInputStream *stream, RuntimeDialog &state) {
    g_data_input_stream_read_line_async(stream, G_PRIORITY_DEFAULT, state.cancel,
        +[](GObject *object, GAsyncResult *result, gpointer data) {
            std::unique_ptr<DialogRef> ref(static_cast<DialogRef *>(data));
            g_autoptr(GError) error = nullptr;
            gsize size = 0;
            g_autofree char *line = g_data_input_stream_read_line_finish(G_DATA_INPUT_STREAM(object), result, &size, &error);
            g_autoptr(GtkWindow) window = GTK_WINDOW(g_weak_ref_get(&ref->window));
            if (!window || !line) return;
            auto &state = *static_cast<RuntimeDialog *>(g_object_get_data(G_OBJECT(window), "runtime-dialog"));
            g_autofree char *valid = g_utf8_make_valid(line, size);
            GtkTextIter end;
            gtk_text_buffer_get_end_iter(state.output, &end);
            gtk_text_buffer_insert(state.output, &end, valid, -1);
            gtk_text_buffer_insert(state.output, &end, "\n", 1);
            if (gtk_text_buffer_get_char_count(state.output) > 24000) {
                GtkTextIter start, cut;
                gtk_text_buffer_get_start_iter(state.output, &start);
                gtk_text_buffer_get_iter_at_offset(state.output, &cut, 12000);
                gtk_text_buffer_delete(state.output, &start, &cut);
            }
            stream_line(G_DATA_INPUT_STREAM(object), state);
        }, new DialogRef(state.window));
}

void apply(RuntimeDialog &state) {
    if (state.busy) return;
    const guint selected = gtk_drop_down_get_selected(state.engine);
    if (selected >= std::size(engines)) return;
    g_autoptr(GError) error = nullptr;
    const auto flags = static_cast<GSubprocessFlags>(G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_MERGE);
    g_autoptr(GSubprocessLauncher) launcher = g_subprocess_launcher_new(flags);
    // Fresh system proxy snapshot, rather than the file manager's startup env.
    for (const char *key : {"http_proxy", "https_proxy", "HTTP_PROXY", "HTTPS_PROXY", "all_proxy", "ALL_PROXY", "no_proxy", "NO_PROXY"})
        g_subprocess_launcher_unsetenv(launcher, key);
    for (const auto &[key, value] : collect_active_proxy_envs())
        g_subprocess_launcher_setenv(launcher, key.c_str(), value.c_str(), TRUE);
    state.process = g_subprocess_launcher_spawn(launcher, &error, "spinel-windows", "prepare", "--target",
                                               state.target.c_str(), "--engine", engines[selected], nullptr);
    if (!state.process) {
        spinel_show_alert(state.window, "无法准备兼容环境", error->message);
        return;
    }
    state.busy = true;
    gtk_widget_set_sensitive(state.apply, FALSE);
    gtk_widget_set_sensitive(GTK_WIDGET(state.engine), FALSE);
    gtk_label_set_text(state.status, "正在准备兼容环境；首次使用需要下载组件，请稍候…");
    g_autoptr(GDataInputStream) stream = g_data_input_stream_new(g_subprocess_get_stdout_pipe(state.process));
    stream_line(stream, state);
    g_subprocess_wait_check_async(state.process, state.cancel,
        +[](GObject *object, GAsyncResult *result, gpointer data) {
            std::unique_ptr<DialogRef> ref(static_cast<DialogRef *>(data));
            g_autoptr(GError) error = nullptr;
            const bool success = g_subprocess_wait_check_finish(G_SUBPROCESS(object), result, &error);
            g_autoptr(GtkWindow) window = GTK_WINDOW(g_weak_ref_get(&ref->window));
            if (!window) return;
            auto &state = *static_cast<RuntimeDialog *>(g_object_get_data(G_OBJECT(window), "runtime-dialog"));
            state.busy = false;
            g_clear_object(&state.process);
            gtk_widget_set_sensitive(state.apply, TRUE);
            gtk_widget_set_sensitive(GTK_WIDGET(state.engine), TRUE);
            gtk_label_set_text(state.status, success ? "已保存。此应用以后使用所选兼容引擎。" :
                               "准备失败，原选择已保留。请查看下方信息后重试。");
            if (success && state.run_after && !state.target.empty()) {
                g_autoptr(GSubprocess) process = nullptr;
                if (state.target.extension() == ".lnk") {
                    WineShortcut shortcut;
                    shortcut.link = state.target;
                    process = launch_wine_shortcut(shortcut, &error);
                } else process = launch_windows_executable(state.target, &error);
                if (!process) spinel_show_alert(window, "无法启动 Windows 程序", error->message);
                else gtk_window_destroy(window);
            }
        }, new DialogRef(state.window));
}
} // namespace

void show_windows_runtime_dialog(GtkWindow *parent, const std::filesystem::path &target, bool run_after) {
    auto *window = GTK_WINDOW(gtk_window_new());
    if (parent) {
        gtk_window_set_transient_for(window, parent);
        gtk_window_set_application(window, gtk_window_get_application(parent));
    }
    gtk_window_set_title(window, "Windows 兼容设置");
    gtk_window_set_default_size(window, 540, 430);
    gtk_widget_add_css_class(GTK_WIDGET(window), "sf-win");
    GtkWidget *content = gtk_box_new(GTK_ORIENTATION_VERTICAL, 18);
    gtk_widget_set_margin_start(content, 26);
    gtk_widget_set_margin_end(content, 26);
    gtk_widget_set_margin_top(content, 22);
    gtk_widget_set_margin_bottom(content, 22);
    gtk_window_set_child(window, content);
    const std::string title = target.empty() ? "准备原有 Windows 应用环境" : target.filename().string();
    GtkWidget *name = gtk_label_new(title.c_str());
    gtk_label_set_xalign(GTK_LABEL(name), 0);
    gtk_label_set_ellipsize(GTK_LABEL(name), PANGO_ELLIPSIZE_MIDDLE);
    gtk_box_append(GTK_BOX(content), name);
    GtkWidget *description = gtk_label_new("默认使用 UMU-Proton，无需 Steam。其他引擎按需下载并共享；选择只作用于此应用环境。");
    gtk_label_set_wrap(GTK_LABEL(description), TRUE);
    gtk_label_set_xalign(GTK_LABEL(description), 0);
    gtk_widget_add_css_class(description, "sf-muted");
    gtk_box_append(GTK_BOX(content), description);
    const char *choices[] = {"UMU-Proton（系统默认）", "GE-Proton", "DW-Proton", nullptr};
    auto *engine = GTK_DROP_DOWN(gtk_drop_down_new_from_strings(choices));
    gtk_widget_set_tooltip_text(GTK_WIDGET(engine), "选择此应用使用的兼容引擎；未安装的组件将在准备时下载");
    gtk_accessible_update_property(GTK_ACCESSIBLE(engine), GTK_ACCESSIBLE_PROPERTY_LABEL, "兼容引擎", -1);
    gtk_box_append(GTK_BOX(content), GTK_WIDGET(engine));
    WindowsRuntimeProfile profile;
    windows_runtime_profile(target, profile);
    for (guint i = 0; i < std::size(engines); ++i)
        if (profile.engine == engines[i]) gtk_drop_down_set_selected(engine, i);
    auto *status = GTK_LABEL(gtk_label_new(profile.ready ? "兼容环境已就绪。" : "首次准备需要联网下载运行器及配套组件。"));
    gtk_label_set_wrap(status, TRUE);
    gtk_label_set_xalign(status, 0);
    gtk_box_append(GTK_BOX(content), GTK_WIDGET(status));
    GtkWidget *scroll = gtk_scrolled_window_new();
    gtk_widget_set_vexpand(scroll, TRUE);
    GtkWidget *log = gtk_text_view_new();
    gtk_text_view_set_editable(GTK_TEXT_VIEW(log), FALSE);
    gtk_text_view_set_cursor_visible(GTK_TEXT_VIEW(log), FALSE);
    gtk_text_view_set_wrap_mode(GTK_TEXT_VIEW(log), GTK_WRAP_WORD_CHAR);
    gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scroll), log);
    gtk_box_append(GTK_BOX(content), scroll);
    GtkWidget *button = gtk_button_new_with_label(run_after ? "准备并运行" : "准备并保存");
    gtk_widget_add_css_class(button, "sf-tool-btn");
    gtk_widget_set_halign(button, GTK_ALIGN_END);
    gtk_box_append(GTK_BOX(content), button);
    auto *state = new RuntimeDialog{window, engine, status, gtk_text_view_get_buffer(GTK_TEXT_VIEW(log)), button, target, run_after};
    g_object_set_data_full(G_OBJECT(window), "runtime-dialog", state, +[](gpointer p) { delete static_cast<RuntimeDialog *>(p); });
    g_signal_connect(button, "clicked", G_CALLBACK(+[](GtkButton *, gpointer p) { apply(*static_cast<RuntimeDialog *>(p)); }), state);
    g_signal_connect(engine, "notify::selected", G_CALLBACK(+[](GObject *, GParamSpec *, gpointer p) {
        auto &state = *static_cast<RuntimeDialog *>(p);
        gtk_label_set_text(state.status, "点击准备后保存所选引擎；缺少的组件会按需下载。");
    }), state);
    bind_files_window_theme(window);
    gtk_window_present(window);
}

int run_windows_runtime_dialog(const std::filesystem::path &target, bool run_after) {
    g_autoptr(GtkApplication) app = gtk_application_new("org.spinelos.WindowsRuntime", G_APPLICATION_NON_UNIQUE);
    struct Arguments { std::filesystem::path target; bool run_after; } args{target, run_after};
    g_signal_connect(app, "activate", G_CALLBACK(+[](GtkApplication *application, gpointer data) {
        const auto &args = *static_cast<Arguments *>(data);
        show_windows_runtime_dialog(nullptr, args.target, args.run_after);
        // A standalone settings window must keep the application loop alive.
        auto windows = gtk_window_get_toplevels();
        const guint count = g_list_model_get_n_items(windows);
        for (guint i = 0; i < count; ++i) {
            g_autoptr(GtkWindow) window = GTK_WINDOW(g_list_model_get_item(windows, i));
            if (g_object_get_data(G_OBJECT(window), "runtime-dialog")) gtk_window_set_application(window, application);
        }
    }), &args);
    return g_application_run(G_APPLICATION(app), 0, nullptr);
}
