#include "windows_runtime.hpp"
#include "common.hpp"
#include <memory>

bool windows_runtime_command(const std::vector<std::string> &args, std::string &output,
                             GError **error, GCancellable *cancel, unsigned timeout_ms) {
    output.clear();
    if (cancel && g_cancellable_set_error_if_cancelled(cancel, error)) return false;
    std::vector<const char *> command{"spinel-windows"};
    for (const auto &arg : args) command.push_back(arg.c_str());
    command.push_back(nullptr);
    const auto flags = static_cast<GSubprocessFlags>(G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_PIPE);
    g_autoptr(GSubprocess) process = g_subprocess_newv(command.data(), flags, error);
    if (!process) return false;
    // A private context lets worker/CLI queries enforce a deadline even when
    // the GTK main loop is not running. Stderr warnings never corrupt INI data.
    g_autoptr(GMainContext) context = g_main_context_new();
    g_main_context_push_thread_default(context);
    g_autoptr(GMainLoop) loop = g_main_loop_new(context, FALSE);
    g_autoptr(GCancellable) operation = g_cancellable_new();
    struct Reply { GMainLoop *loop; GCancellable *operation; char *out = nullptr, *err = nullptr; GError *error = nullptr; bool timed_out = false; } reply{loop, operation};
    g_autoptr(GSource) deadline = g_timeout_source_new(timeout_ms);
    g_source_set_callback(deadline, +[](gpointer data) -> gboolean {
        auto &reply = *static_cast<Reply *>(data); reply.timed_out = true;
        g_cancellable_cancel(reply.operation); return G_SOURCE_REMOVE;
    }, &reply, nullptr);
    g_source_attach(deadline, context);
    gulong signal = cancel ? g_cancellable_connect(cancel, G_CALLBACK(+[](GCancellable *, gpointer data) {
        g_cancellable_cancel(G_CANCELLABLE(data));
    }), g_object_ref(operation), g_object_unref) : 0;
    g_subprocess_communicate_utf8_async(process, nullptr, operation, +[](GObject *object, GAsyncResult *result, gpointer data) {
        auto &reply = *static_cast<Reply *>(data);
        g_subprocess_communicate_utf8_finish(G_SUBPROCESS(object), result, &reply.out, &reply.err, &reply.error);
        g_main_loop_quit(reply.loop);
    }, &reply);
    g_main_loop_run(loop);
    if (signal) g_cancellable_disconnect(cancel, signal);
    g_source_destroy(deadline); g_main_context_pop_thread_default(context);
    g_autofree char *out = reply.out;
    g_autofree char *diagnostic = reply.err;
    if (reply.error) {
        g_subprocess_force_exit(process);
        if (reply.timed_out) {
            g_error_free(reply.error);
            g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_TIMED_OUT, "兼容环境查询超时，请稍后重试。");
        } else g_propagate_error(error, reply.error);
        return false;
    }
    if (!g_subprocess_get_successful(process)) {
        g_set_error(error, G_IO_ERROR, G_IO_ERROR_FAILED, "%s", diagnostic && *diagnostic ? diagnostic : out && *out ? out : "无法查询兼容环境。");
        return false;
    }
    if (diagnostic && *diagnostic) append_app_log(std::string("[Windows Runtime] ") + diagnostic);
    output = out ? out : "";
    return true;
}
