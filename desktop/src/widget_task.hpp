#pragma once
#include <gtk/gtk.h>
#include <functional>
#include <exception>
#include <memory>
#include <type_traits>

namespace spinel::ui {
template<typename T> void release_task_result(T *value) {
    if constexpr (std::is_same_v<T, GSubprocess>) { if (value) g_object_unref(value); }
    else delete value;
}
// Read/query work belongs to its view: unrealize/finalize cancels it. Mutating
// process tasks use process_task instead, with the view only observing progress.
template<typename T> void widget_task(GtkWidget *view,
    std::function<T *(GCancellable *, GError **)> work,
    std::function<void(GtkWidget *, T *, const GError *)> done) {
    struct Job {
        GWeakRef view;
        GCancellable *cancel = g_cancellable_new();
        gulong closed = 0;
        decltype(work) run;
        decltype(done) deliver;
        static void finalized(gpointer data, GObject *) { g_cancellable_cancel(G_CANCELLABLE(data)); }
        ~Job() {
            g_autoptr(GObject) owner = G_OBJECT(g_weak_ref_get(&view));
            if (owner) {
                if (closed) g_signal_handler_disconnect(owner, closed);
                g_object_weak_unref(owner, finalized, cancel);
            }
            g_weak_ref_clear(&view); g_object_unref(cancel);
        }
    };
    auto *job = new Job{}; g_weak_ref_init(&job->view, view);
    job->run = std::move(work); job->deliver = std::move(done);
    job->closed = g_signal_connect_swapped(view, "unrealize", G_CALLBACK(g_cancellable_cancel), job->cancel);
    g_object_weak_ref(G_OBJECT(view), Job::finalized, job->cancel);
    g_autoptr(GTask) task = g_task_new(nullptr, job->cancel, +[](GObject *, GAsyncResult *result, gpointer) {
        auto *job = static_cast<Job *>(g_task_get_task_data(G_TASK(result)));
        g_autoptr(GError) error = nullptr;
        std::unique_ptr<T, decltype(&release_task_result<T>)> value(
            static_cast<T *>(g_task_propagate_pointer(G_TASK(result), &error)), release_task_result<T>);
        g_autoptr(GtkWidget) owner = GTK_WIDGET(g_weak_ref_get(&job->view));
        if (!owner || g_cancellable_is_cancelled(job->cancel)) return;
        job->deliver(owner, value.get(), error);
    }, nullptr);
    g_task_set_task_data(task, job, +[](gpointer data) { delete static_cast<Job *>(data); });
    g_task_run_in_thread(task, +[](GTask *task, gpointer, gpointer data, GCancellable *cancel) {
        auto &job = *static_cast<Job *>(data); GError *error = nullptr; T *value = nullptr;
        try { value = job.run(cancel, &error); }
        catch (const std::exception &failure) { g_set_error(&error, G_IO_ERROR, G_IO_ERROR_FAILED, "%s", failure.what()); }
        catch (...) { g_set_error_literal(&error, G_IO_ERROR, G_IO_ERROR_FAILED, "后台任务失败。 "); }
        if (value) {
            g_clear_error(&error);
            g_task_return_pointer(task, value, +[](gpointer data) { release_task_result(static_cast<T *>(data)); });
        } else g_task_return_error(task, error ? error : g_error_new_literal(G_IO_ERROR, G_IO_ERROR_FAILED, "后台任务失败。"));
    });
}
}
