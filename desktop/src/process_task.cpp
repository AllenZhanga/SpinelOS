#include "process_task.hpp"
#include <gio/gunixoutputstream.h>
#include <fcntl.h>
#include <algorithm>
#include <cstdlib>
#include <csignal>
#include <memory>
#include <unistd.h>

namespace spinel::process {
namespace {
struct Task : std::enable_shared_from_this<Task> {
    Options options;
    Result result;
    Output output;
    Done done;
    GSubprocess *child = nullptr;
    GMainContext *context = g_main_context_ref_thread_default();
    GCancellable *reads = g_cancellable_new(), *cancel = nullptr;
    GApplication *application = nullptr;
    GSource *deadline = nullptr;
    gulong cancel_handler = 0;
    pid_t pid = 0;
    bool exited = false, ended[2]{false, false}, input_done = true, finished = false, stopped = false;
    ~Task() {
        if (cancel_handler) g_cancellable_disconnect(cancel, cancel_handler);
        if (deadline) { g_source_destroy(deadline); g_source_unref(deadline); }
        if (application) { g_application_release(application); g_object_unref(application); }
        g_clear_object(&cancel); g_clear_object(&reads); g_clear_object(&child);
        g_main_context_unref(context);
    }
    void stop(Outcome reason, const std::string &message) {
        if (finished || stopped) return;
        stopped = true; result.outcome = reason; result.message = message;
        g_cancellable_cancel(reads);
        if (options.own_process_group && pid > 1) kill(-pid, SIGKILL);
        if (!exited) g_subprocess_force_exit(child);
    }
    void complete() {
        if (finished || !exited || !ended[0] || !ended[1] || !input_done) return;
        finished = true;
        if (deadline) { g_source_destroy(deadline); g_source_unref(deadline); deadline = nullptr; }
        if (cancel_handler) { g_cancellable_disconnect(cancel, cancel_handler); cancel_handler = 0; }
        if (!stopped) {
            result.outcome = g_subprocess_get_successful(child) ? Outcome::Success : Outcome::Failed;
            if (result.outcome == Outcome::Failed) result.message = "Process exited unsuccessfully";
        }
        if (g_subprocess_get_if_exited(child)) result.exit_code = g_subprocess_get_exit_status(child);
        else if (g_subprocess_get_if_signaled(child)) result.signal = g_subprocess_get_term_sig(child);
        // Keep the application alive while the consumer handles completion.
        auto callback = std::move(done);
        if (callback) callback(std::move(result));
        output = {};
        if (application) { g_application_release(application); g_clear_object(&application); }
    }
    struct Read { std::shared_ptr<Task> task; unsigned stream; };
    void read(unsigned stream) {
        auto *pipe = stream ? g_subprocess_get_stderr_pipe(child) : g_subprocess_get_stdout_pipe(child);
        g_input_stream_read_bytes_async(pipe, 4096, G_PRIORITY_DEFAULT, reads,
            +[](GObject *object, GAsyncResult *async, gpointer data) {
                std::unique_ptr<Read> request(static_cast<Read *>(data));
                auto self = request->task; const auto stream = request->stream;
                g_autoptr(GError) error = nullptr;
                g_autoptr(GBytes) bytes = g_input_stream_read_bytes_finish(G_INPUT_STREAM(object), async, &error);
                gsize size = 0;
                const auto *text = bytes ? static_cast<const char *>(g_bytes_get_data(bytes, &size)) : nullptr;
                if (!bytes || !size) {
                    self->ended[stream] = true;
                    if (error && !self->stopped) self->stop(Outcome::IoError, error->message);
                    self->complete(); return;
                }
                auto &target = stream ? self->result.err : self->result.out;
                if (target.size() + size > self->options.output_limit && !self->options.keep_output_tail) {
                    self->stop(Outcome::OutputLimit, "Process output limit exceeded");
                } else {
                    target.append(text, size);
                    if (target.size() > self->options.output_limit) target.erase(0, target.size() - self->options.output_limit);
                    if (!self->stopped && self->output) self->output(stream != 0, std::string(text, size));
                }
                self->read(stream);
            }, new Read{shared_from_this(), stream});
    }
};
}
bool start(const Options &options, Output output, Done done, GError **error) {
    if (options.argv.empty() || !options.output_limit) {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT, "Invalid process task options"); return false;
    }
    if (options.cancel && g_cancellable_set_error_if_cancelled(options.cancel, error)) return false;
    g_autoptr(GSubprocessLauncher) launcher = g_subprocess_launcher_new(
        static_cast<GSubprocessFlags>(G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_PIPE |
            (options.input.empty() ? 0 : G_SUBPROCESS_FLAGS_STDIN_PIPE)));
    if (options.own_process_group) g_subprocess_launcher_set_child_setup(launcher, +[](gpointer) {
        if (setpgid(0, 0) != 0) _exit(127);
    }, nullptr, nullptr);
    if (!options.directory.empty()) g_subprocess_launcher_set_cwd(launcher, options.directory.c_str());
    for (const auto &name : options.unset_environment) g_subprocess_launcher_unsetenv(launcher, name.c_str());
    for (const auto &[name, value] : options.environment) g_subprocess_launcher_setenv(launcher, name.c_str(), value.c_str(), TRUE);
    std::vector<const char *> argv;
    for (const auto &arg : options.argv) argv.push_back(arg.c_str());
    argv.push_back(nullptr);
    auto task = std::make_shared<Task>();
    task->child = g_subprocess_launcher_spawnv(launcher, argv.data(), error);
    if (!task->child) return false;
    if (const char *identifier = g_subprocess_get_identifier(task->child))
        task->pid = static_cast<pid_t>(std::strtol(identifier, nullptr, 10));
    task->options = options; task->output = std::move(output); task->done = std::move(done);
    if (options.application) {
        task->application = G_APPLICATION(g_object_ref(options.application)); g_application_hold(task->application);
    }
    if (options.timeout_ms) {
        task->deadline = g_timeout_source_new(options.timeout_ms);
        g_source_set_callback(task->deadline, +[](gpointer data) -> gboolean {
            (*static_cast<std::shared_ptr<Task> *>(data))->stop(Outcome::TimedOut, "Process deadline exceeded");
            return G_SOURCE_REMOVE;
        }, new std::shared_ptr<Task>(task), +[](gpointer data) { delete static_cast<std::shared_ptr<Task> *>(data); });
        g_source_attach(task->deadline, task->context);
    }
    if (options.cancel) {
        task->cancel = G_CANCELLABLE(g_object_ref(options.cancel));
        task->cancel_handler = g_cancellable_connect(task->cancel, G_CALLBACK(+[](GCancellable *, gpointer data) {
            auto self = static_cast<std::weak_ptr<Task> *>(data)->lock();
            if (!self) return;
            g_main_context_invoke_full(self->context, G_PRIORITY_DEFAULT, +[](gpointer data) -> gboolean {
                (*static_cast<std::shared_ptr<Task> *>(data))->stop(Outcome::Cancelled, "Process cancelled");
                return G_SOURCE_REMOVE;
            }, new std::shared_ptr<Task>(self), +[](gpointer data) { delete static_cast<std::shared_ptr<Task> *>(data); });
        }), new std::weak_ptr<Task>(task), +[](gpointer data) { delete static_cast<std::weak_ptr<Task> *>(data); });
    }
    if (!options.input.empty()) {
        task->input_done = false;
        // Pollable GIO writes can attempt the whole remaining buffer after POLLOUT.
        // A blocking pipe may then stall this context before stdout can drain.
        const int fd = g_unix_output_stream_get_fd(G_UNIX_OUTPUT_STREAM(g_subprocess_get_stdin_pipe(task->child)));
        const int flags = fcntl(fd, F_GETFL);
        if (flags < 0 || fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0) {
            task->input_done = true;
            task->stop(Outcome::IoError, "Cannot make process stdin nonblocking");
        } else g_output_stream_write_all_async(g_subprocess_get_stdin_pipe(task->child),
            task->options.input.data(), task->options.input.size(), G_PRIORITY_DEFAULT, task->reads,
            +[](GObject *object, GAsyncResult *async, gpointer data) {
                std::unique_ptr<std::shared_ptr<Task>> owner(static_cast<std::shared_ptr<Task> *>(data));
                auto self = *owner; g_autoptr(GError) error = nullptr; gsize written = 0;
                const bool ok = g_output_stream_write_all_finish(G_OUTPUT_STREAM(object), async, &written, &error);
                g_output_stream_close(G_OUTPUT_STREAM(object), nullptr, nullptr);
                std::fill(self->options.input.begin(), self->options.input.end(), '\0'); self->options.input.clear();
                self->input_done = true;
                if (!ok && !self->stopped) self->stop(Outcome::IoError, error->message);
                self->complete();
            }, new std::shared_ptr<Task>(task));
    }
    task->read(0); task->read(1);
    g_subprocess_wait_async(task->child, nullptr, +[](GObject *object, GAsyncResult *async, gpointer data) {
        std::unique_ptr<std::shared_ptr<Task>> owner(static_cast<std::shared_ptr<Task> *>(data));
        auto self = *owner;
        g_autoptr(GError) error = nullptr;
        if (!g_subprocess_wait_finish(G_SUBPROCESS(object), async, &error)) self->stop(Outcome::IoError, error->message);
        self->exited = true; self->complete();
    }, new std::shared_ptr<Task>(task));
    return true;
}
Result run(const Options &options, Output output) {
    g_autoptr(GMainContext) context = g_main_context_new();
    g_main_context_push_thread_default(context);
    g_autoptr(GMainLoop) loop = g_main_loop_new(context, FALSE);
    Result result;
    g_autoptr(GError) error = nullptr;
    if (start(options, std::move(output), [&](Result value) { result = std::move(value); g_main_loop_quit(loop); }, &error)) g_main_loop_run(loop);
    else {
        result.outcome = g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED) ? Outcome::Cancelled : Outcome::SpawnFailed;
        if (error && error->domain == G_IO_ERROR) result.error_code = error->code;
        result.message = error ? error->message : "Cannot start process";
    }
    g_main_context_pop_thread_default(context);
    return result;
}
}
