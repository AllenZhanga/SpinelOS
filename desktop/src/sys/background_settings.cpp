#include "background_services.hpp"
#include "system_control.hpp"
#include "common.hpp"
#include <memory>

namespace {
#if SPINEL_HAS_WEBKIT
void cancel_query(gpointer data, GObject *) { g_cancellable_cancel(G_CANCELLABLE(data)); }
struct Job {
    GWeakRef view;
    GCancellable *cancel = g_cancellable_new();
    gulong closed = 0;
    std::string kind, scope, id, action;
    ~Job() {
        g_autoptr(GObject) owner = G_OBJECT(g_weak_ref_get(&view));
        if (owner) {
            if (closed) g_signal_handler_disconnect(owner, closed);
            g_object_weak_unref(owner, cancel_query, cancel);
        }
        g_weak_ref_clear(&view); g_object_unref(cancel);
    }
};
void submit(AppState *state, const std::string &kind, const std::string &scope, const std::string &id, const std::string &action) {
    if (!state || !state->settings_view || state->shutting_down.load()) return;
    auto *view = state->settings_view;
    if (g_object_get_data(G_OBJECT(view), "background-query")) return;
    g_object_set_data(G_OBJECT(view), "background-query", GINT_TO_POINTER(1));
    auto *job = new Job; g_weak_ref_init(&job->view, view);
    job->kind = kind; job->scope = scope; job->id = id; job->action = action;
    job->closed = g_signal_connect_swapped(view, "unrealize", G_CALLBACK(g_cancellable_cancel), job->cancel);
    g_object_weak_ref(G_OBJECT(view), cancel_query, job->cancel);
    g_autoptr(GTask) task = g_task_new(nullptr, job->cancel, +[](GObject *, GAsyncResult *result, gpointer) {
        auto *job = static_cast<Job *>(g_task_get_task_data(G_TASK(result)));
        g_autoptr(GObject) owner = G_OBJECT(g_weak_ref_get(&job->view));
        if (!owner) return;
        g_object_set_data(owner, "background-query", nullptr);
        g_autoptr(GError) error = nullptr;
        std::unique_ptr<std::string> json(static_cast<std::string *>(g_task_propagate_pointer(G_TASK(result), &error)));
        if (g_cancellable_is_cancelled(job->cancel)) return;
        eval_js(reinterpret_cast<WebKitWebView *>(owner), "window.__spinelBackground?.(" +
            (json ? *json : spinel::background::to_json({}, false, error ? error->message : "读取失败，请重试。")) + ");");
    }, nullptr);
    g_task_set_task_data(task, job, +[](gpointer data) { delete static_cast<Job *>(data); });
    g_task_run_in_thread(task, +[](GTask *task, gpointer, gpointer data, GCancellable *cancel) {
        auto &job = *static_cast<Job *>(data); bool ok = true; std::string message;
        try {
            if (!job.action.empty()) {
                if (job.kind == "autostart" && job.scope == "user" && (job.action == "enable" || job.action == "disable")) {
                    ok = spinel::background::set_autostart(job.id, job.action == "enable", message);
                    if (ok) message = "登录启动设置已保存，下次登录生效；当前运行状态保持不变。";
                } else if (job.kind == "service" || job.kind == "autostart") {
                    if (job.scope != "system" && job.scope != "user") { ok = false; message = "无效的服务范围。"; }
                    else {
                        g_autoptr(GDBusConnection) bus = g_bus_get_sync(job.scope == "system" ? G_BUS_TYPE_SYSTEM : G_BUS_TYPE_SESSION, cancel, nullptr);
                        ok = spinel::background::change_service(bus, job.scope,
                            job.kind == "autostart" ? spinel::background::autostart_unit(job.id) : job.id,
                            job.action, message, cancel, job.kind == "autostart" ? job.id : "");
                        if (ok) message = job.action == "enable" || job.action == "disable"
                            ? "自动启动设置已保存，当前运行状态保持不变。" : "运行操作已提交，自动启动设置保持不变。";
                    }
                } else { ok = false; message = "此组件受到系统保护。"; }
            }
            auto snapshot = spinel::background::collect(cancel);
            g_task_return_pointer(task, new std::string(spinel::background::to_json(snapshot, ok, message)), +[](gpointer data) { delete static_cast<std::string *>(data); });
        } catch (const std::exception &error) {
            g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_FAILED, "%s", error.what());
        } catch (...) { g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_FAILED, "后台服务操作失败。 "); }
    });
}
#endif
}
void push_background_settings(AppState *state) {
#if SPINEL_HAS_WEBKIT
    submit(state, {}, {}, {}, {});
#else
    (void)state;
#endif
}
void change_background_setting(AppState *state, const std::string &kind, const std::string &scope, const std::string &id, const std::string &action) {
#if SPINEL_HAS_WEBKIT
    submit(state, kind, scope, id, action);
#else
    (void)state; (void)kind; (void)scope; (void)id; (void)action;
#endif
}
