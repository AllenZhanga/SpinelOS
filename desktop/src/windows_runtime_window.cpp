#include "windows_runtime_window.hpp"
#include "windows_runtime.hpp"
#include "wine_launcher.hpp"
#include "files_theme.hpp"
#include "spinel_dialog.hpp"
#include "common.hpp"

#include <memory>
#include <type_traits>

namespace {
void cancel_finalized_query(gpointer data, GObject *) { g_cancellable_cancel(G_CANCELLABLE(data)); }
template<typename T> void release_result(T *value) {
    if constexpr (std::is_same_v<T, GSubprocess>) { if (value) g_object_unref(value); }
    else delete value;
}
template<typename T>
void window_task(GtkWindow *window, std::function<T *(GCancellable *, GError **)> work,
                 std::function<void(GtkWindow *, T *, const GError *)> done) {
    struct Job {
        GWeakRef window;
        GCancellable *cancel = g_cancellable_new();
        gulong closed = 0;
        std::function<T *(GCancellable *, GError **)> work;
        std::function<void(GtkWindow *, T *, const GError *)> done;
        ~Job() {
            g_autoptr(GtkWindow) owner = GTK_WINDOW(g_weak_ref_get(&window));
            if (owner) {
                if (closed) g_signal_handler_disconnect(owner, closed);
                g_object_weak_unref(G_OBJECT(owner), cancel_finalized_query, cancel);
            }
            g_weak_ref_clear(&window); g_object_unref(cancel);
        }
    };
    auto *job = new Job{}; g_weak_ref_init(&job->window, window);
    job->work = std::move(work); job->done = std::move(done);
    job->closed = g_signal_connect_swapped(window, "unrealize", G_CALLBACK(g_cancellable_cancel), job->cancel);
    g_object_weak_ref(G_OBJECT(window), cancel_finalized_query, job->cancel);
    g_autoptr(GTask) task = g_task_new(nullptr, job->cancel, +[](GObject *, GAsyncResult *result, gpointer) {
        auto *job = static_cast<Job *>(g_task_get_task_data(G_TASK(result)));
        g_autoptr(GError) error = nullptr;
        std::unique_ptr<T, decltype(&release_result<T>)> value(static_cast<T *>(g_task_propagate_pointer(G_TASK(result), &error)), release_result<T>);
        g_autoptr(GtkWindow) window = GTK_WINDOW(g_weak_ref_get(&job->window));
        if (!window || g_cancellable_is_cancelled(job->cancel)) return;
        job->done(window, value.get(), error);
    }, nullptr);
    g_task_set_task_data(task, job, +[](gpointer data) { delete static_cast<Job *>(data); });
    g_task_run_in_thread(task, +[](GTask *task, gpointer, gpointer data, GCancellable *cancel) {
        auto &job = *static_cast<Job *>(data); GError *error = nullptr;
        T *value = nullptr;
        try { value = job.work(cancel, &error); }
        catch (const std::exception &failure) { g_set_error(&error, G_IO_ERROR, G_IO_ERROR_FAILED, "%s", failure.what()); }
        catch (...) { g_set_error_literal(&error, G_IO_ERROR, G_IO_ERROR_FAILED, "兼容环境操作发生未知错误。"); }
        if (value) g_task_return_pointer(task, value, +[](gpointer data) { release_result(static_cast<T *>(data)); });
        else g_task_return_error(task, error ? error : g_error_new_literal(G_IO_ERROR, G_IO_ERROR_FAILED, "兼容环境操作失败。"));
    });
}
struct RuntimeDialog {
    GtkWindow *window;
    GtkDropDown *engine;
    GtkLabel *status;
    GtkTextBuffer *output;
    GtkWidget *apply;
    std::filesystem::path target;
    bool run_after;
    bool busy = false, profile_loaded = false;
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

constexpr const char *engines[] = {"umu", "ge", "dw", "we"};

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

void load_profile(RuntimeDialog &state);

void apply(RuntimeDialog &state) {
    if (state.busy) return;
    if (!state.profile_loaded) { load_profile(state); return; }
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
                const auto target = state.target;
                state.busy = true; gtk_widget_set_sensitive(state.apply, FALSE);
                gtk_widget_set_sensitive(GTK_WIDGET(state.engine), FALSE);
                gtk_label_set_text(state.status, "兼容环境已准备，正在启动程序…");
                run_windows_action(window, [target](GCancellable *cancel, GError **error) {
                    if (g_ascii_strcasecmp(target.extension().c_str(), ".lnk") == 0) {
                        WineShortcut shortcut; shortcut.link = target;
                        return launch_wine_shortcut(shortcut, error, cancel);
                    }
                    return launch_windows_executable(target, error, cancel);
                }, [](GtkWindow *window, GSubprocess *process, const GError *error) {
                    auto &state = *static_cast<RuntimeDialog *>(g_object_get_data(G_OBJECT(window), "runtime-dialog"));
                    state.busy = false; gtk_widget_set_sensitive(state.apply, TRUE);
                    gtk_widget_set_sensitive(GTK_WIDGET(state.engine), TRUE);
                    if (!process) {
                        gtk_label_set_text(state.status, "环境已准备，但启动失败。可重试。");
                        spinel_show_alert(window, "无法启动 Windows 程序", error->message);
                    } else gtk_window_destroy(window);
                });
            }
        }, new DialogRef(state.window));
}
void load_profile(RuntimeDialog &state) {
    state.busy = true; gtk_widget_set_sensitive(state.apply, FALSE);
    gtk_widget_set_sensitive(GTK_WIDGET(state.engine), FALSE);
    gtk_label_set_text(state.status, "正在读取此应用的兼容环境…");
    query_windows_profile(state.window, state.target, [](GtkWindow *window, const WindowsRuntimeProfile *profile, const GError *error) {
        auto &state = *static_cast<RuntimeDialog *>(g_object_get_data(G_OBJECT(window), "runtime-dialog"));
        state.busy = false;
        if (error) {
            gtk_label_set_text(state.status, error->message);
            gtk_button_set_label(GTK_BUTTON(state.apply), "重试读取");
            gtk_widget_set_sensitive(state.apply, TRUE);
            return;
        }
        state.profile_loaded = true;
        gtk_button_set_label(GTK_BUTTON(state.apply), state.run_after ? "准备并运行" : "准备并保存");
        for (guint i = 0; i < std::size(engines); ++i)
            if (profile->engine == engines[i]) gtk_drop_down_set_selected(state.engine, i);
        gtk_widget_set_sensitive(state.apply, TRUE); gtk_widget_set_sensitive(GTK_WIDGET(state.engine), TRUE);
        gtk_label_set_text(state.status, profile->ready ? "兼容环境已就绪。" : "首次准备需要联网下载运行器及配套组件。");
    });
}
} // namespace

void query_windows_profile(GtkWindow *window, const std::filesystem::path &target,
                          std::function<void(GtkWindow *, const WindowsRuntimeProfile *, const GError *)> done) {
    window_task<WindowsRuntimeProfile>(window, [target](GCancellable *cancel, GError **error) -> WindowsRuntimeProfile * {
        auto result = std::make_unique<WindowsRuntimeProfile>();
        if (!windows_runtime_profile(target, *result, error, cancel)) return nullptr;
        return result.release();
    }, std::move(done));
}
void run_windows_action(GtkWindow *window, std::function<GSubprocess *(GCancellable *, GError **)> work,
                        std::function<void(GtkWindow *, GSubprocess *, const GError *)> done) {
    window_task<GSubprocess>(window, std::move(work), std::move(done));
}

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
    const char *choices[] = {"UMU-Proton（系统默认）", "GE-Proton", "DW-Proton", "WE-Proton", nullptr};
    auto *engine = GTK_DROP_DOWN(gtk_drop_down_new_from_strings(choices));
    gtk_widget_set_tooltip_text(GTK_WIDGET(engine), "选择此应用使用的兼容引擎；未安装的组件将在准备时下载");
    gtk_accessible_update_property(GTK_ACCESSIBLE(engine), GTK_ACCESSIBLE_PROPERTY_LABEL, "兼容引擎", -1);
    gtk_box_append(GTK_BOX(content), GTK_WIDGET(engine));
    auto *status = GTK_LABEL(gtk_label_new("正在读取此应用的兼容环境…"));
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
    state->busy = true; gtk_widget_set_sensitive(button, FALSE); gtk_widget_set_sensitive(GTK_WIDGET(engine), FALSE);
    g_object_set_data_full(G_OBJECT(window), "runtime-dialog", state, +[](gpointer p) { delete static_cast<RuntimeDialog *>(p); });
    g_signal_connect(button, "clicked", G_CALLBACK(+[](GtkButton *, gpointer p) { apply(*static_cast<RuntimeDialog *>(p)); }), state);
    g_signal_connect(engine, "notify::selected", G_CALLBACK(+[](GObject *, GParamSpec *, gpointer p) {
        auto &state = *static_cast<RuntimeDialog *>(p);
        gtk_label_set_text(state.status, "点击准备后保存所选引擎；缺少的组件会按需下载。");
    }), state);
    bind_files_window_theme(window);
    gtk_window_present(window);
    load_profile(*state);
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
