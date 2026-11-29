#include "supervisor.hpp"
#include "runtime_support.hpp"

#include <gio/gio.h>
#include <gio/gunixinputstream.h>
#include <glib-unix.h>
#include <cerrno>
#include <csignal>
#include <deque>
#include <fcntl.h>
#include <iostream>
#include <memory>
#include <limits>
#include <algorithm>
#include <sys/prctl.h>
#include <unistd.h>

namespace spinel::ime {
namespace {

struct Supervisor {
    const std::vector<std::string> &command;
    const SupervisorOptions options;
    std::unique_ptr<SessionLog> file_log;
    std::ostream diagnostic;
    GMainLoop *loop = g_main_loop_new(nullptr, FALSE);
    GSubprocess *child = nullptr;
    int notify_fd, pipe_fd = -1;
    guint pipe_source = 0, deadline = 0, retry = 0, kill_deadline = 0;
    guint term_source = 0, interrupt_source = 0;
    guint output_source = 0;
    int output_fd = -1;
    bool ready = false, ever_ready = false, startup_timeout = false, stopping = false;
    int result = 1;
    gint64 startup_end = 0;
    unsigned startup_failures = 0;
    std::deque<gint64> failures;

    Supervisor(const std::vector<std::string> &command, int notify_fd, const SupervisorOptions &options)
        : command(command), options(options), file_log(options.log_file.empty() ? nullptr : std::make_unique<SessionLog>(options.log_file)),
          diagnostic(file_log ? static_cast<std::streambuf *>(file_log.get()) : std::cerr.rdbuf()), notify_fd(notify_fd) {}

    ~Supervisor() {
        for (auto source : {pipe_source, deadline, retry, kill_deadline, term_source, interrupt_source, output_source})
            if (source) g_source_remove(source);
        if (pipe_fd >= 0) close(pipe_fd);
        if (notify_fd >= 0) close(notify_fd);
        g_clear_object(&child);
        g_main_loop_unref(loop);
    }

    bool drain_output(std::size_t budget = 65536) {
        if (output_fd < 0) return false;
        char bytes[4096];
        std::size_t total = 0;
        while (total < budget) {
            const auto size = read(output_fd, bytes, sizeof(bytes));
            if (size > 0) { diagnostic.write(bytes, size); total += static_cast<std::size_t>(size); continue; }
            if (size < 0 && errno == EINTR) continue;
            return size < 0 && (errno == EAGAIN || errno == EWOULDBLOCK);
        }
        return true;
    }

    void close_pipe(bool cancel_deadline = true) {
        if (pipe_source) { g_source_remove(pipe_source); pipe_source = 0; }
        if (cancel_deadline && deadline) { g_source_remove(deadline); deadline = 0; }
        if (pipe_fd >= 0) { close(pipe_fd); pipe_fd = -1; }
    }

    void stop() {
        stopping = true;
        result = 0;
        if (retry) { g_source_remove(retry); retry = 0; }
        if (!child) { g_main_loop_quit(loop); return; }
        g_subprocess_send_signal(child, SIGTERM);
        if (!kill_deadline) kill_deadline = g_timeout_add(1500, +[](void *data) -> gboolean {
            auto &self = *static_cast<Supervisor *>(data);
            self.kill_deadline = 0;
            if (self.child) g_subprocess_force_exit(self.child);
            return G_SOURCE_REMOVE;
        }, this);
    }

    void read_ready() {
        if (pipe_fd < 0) return;
        char value = 0;
        ssize_t count;
        do { count = read(pipe_fd, &value, 1); } while (count < 0 && errno == EINTR);
        if (count < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return;
        if (count == 1 && value == 'R') {
            ready = true;
            ever_ready = true;
            if (notify_fd >= 0) {
                do { count = write(notify_fd, "R", 1); } while (count < 0 && errno == EINTR);
                close(notify_fd); notify_fd = -1;
                if (count != 1) stop();
            }
        }
        // EOF alone is not readiness or proof that the child has exited.
        // Retain the startup deadline until its wait callback actually runs.
        close_pipe(ready);
    }

    bool launch() {
        ready = false;
        startup_timeout = false;
        if (!ever_ready) {
            if (!startup_end) startup_end = g_get_monotonic_time() + 10 * G_USEC_PER_SEC;
            if (g_get_monotonic_time() >= startup_end) {
                diagnostic << "Input worker startup time budget exhausted\n";
                return false;
            }
        }
        int descriptors[2];
        if (pipe2(descriptors, O_CLOEXEC | O_NONBLOCK) != 0) return false;
        pipe_fd = descriptors[0];
        const auto flags = file_log ? static_cast<GSubprocessFlags>(G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_MERGE)
                                    : G_SUBPROCESS_FLAGS_NONE;
        g_autoptr(GSubprocessLauncher) launcher = g_subprocess_launcher_new(flags);
        g_subprocess_launcher_take_fd(launcher, descriptors[1], 3);
        const auto parent = getpid();
        g_subprocess_launcher_set_child_setup(launcher, +[](void *data) {
            const auto parent = static_cast<pid_t>(GPOINTER_TO_INT(data));
            // Do not leave a keyboard-grabbing worker behind if its owner dies.
            if (prctl(PR_SET_PDEATHSIG, SIGTERM) != 0 || getppid() != parent) _exit(1);
        }, GINT_TO_POINTER(parent), nullptr);
        auto values = command;
        if (ever_ready) values.push_back("--recover-preedit");
        values.insert(values.end(), {"--ready-fd", "3"});
        std::vector<const char *> arguments;
        for (const auto &value : values) arguments.push_back(value.c_str());
        arguments.push_back(nullptr);
        g_autoptr(GError) error = nullptr;
        child = g_subprocess_launcher_spawnv(launcher, arguments.data(), &error);
        if (!child) {
            diagnostic << "Cannot start input worker: " << error->message << '\n';
            close_pipe(); return false;
        }
        if (file_log) {
            output_fd = g_unix_input_stream_get_fd(G_UNIX_INPUT_STREAM(g_subprocess_get_stdout_pipe(child)));
            const auto current = fcntl(output_fd, F_GETFL);
            if (current < 0 || fcntl(output_fd, F_SETFL, current | O_NONBLOCK) != 0) {
                diagnostic << "Cannot capture input worker diagnostics\n";
                g_subprocess_force_exit(child);
                g_subprocess_wait(child, nullptr, nullptr);
                output_fd = -1; close_pipe(); g_clear_object(&child);
                return false;
            }
            output_source = g_unix_fd_add(output_fd, static_cast<GIOCondition>(G_IO_IN | G_IO_HUP | G_IO_ERR),
                +[](int, GIOCondition, void *data) -> gboolean {
                    auto &self = *static_cast<Supervisor *>(data);
                    if (self.drain_output()) return G_SOURCE_CONTINUE;
                    self.output_source = 0;
                    return G_SOURCE_REMOVE;
                }, this);
        }
        pipe_source = g_unix_fd_add(pipe_fd, static_cast<GIOCondition>(G_IO_IN | G_IO_HUP | G_IO_ERR),
            +[](int, GIOCondition, void *data) -> gboolean {
                auto &self = *static_cast<Supervisor *>(data);
                self.read_ready();
                return self.pipe_source ? G_SOURCE_CONTINUE : G_SOURCE_REMOVE;
            }, this);
        const auto readiness_ms = ever_ready ? 5000u : static_cast<guint>(std::clamp<gint64>(
            (startup_end - g_get_monotonic_time() + 999) / 1000, 1, 5000));
        deadline = g_timeout_add(readiness_ms, +[](void *data) -> gboolean {
            auto &self = *static_cast<Supervisor *>(data);
            self.deadline = 0;
            self.startup_timeout = true;
            self.diagnostic << "Input worker readiness deadline expired\n";
            g_subprocess_force_exit(self.child);
            return G_SOURCE_REMOVE;
        }, this);
        g_subprocess_wait_async(child, nullptr, +[](GObject *process, GAsyncResult *completion, void *data) {
            auto &self = *static_cast<Supervisor *>(data);
            g_subprocess_wait_finish(G_SUBPROCESS(process), completion, nullptr);
            self.read_ready();
            self.close_pipe();
            self.drain_output(std::numeric_limits<std::size_t>::max());
            if (self.output_source) { g_source_remove(self.output_source); self.output_source = 0; }
            self.output_fd = -1;
            if (self.kill_deadline) { g_source_remove(self.kill_deadline); self.kill_deadline = 0; }
            const bool clean = g_subprocess_get_if_exited(self.child) && g_subprocess_get_exit_status(self.child) == 0;
            const bool temporary = g_subprocess_get_if_exited(self.child) &&
                g_subprocess_get_exit_status(self.child) == temporary_start_failure;
            g_clear_object(&self.child);
            if (self.stopping || clean || (!self.ready && !temporary && !self.startup_timeout)) {
                if (!self.stopping) self.result = clean ? 0 : 1;
                g_main_loop_quit(self.loop); return;
            }
            const auto now = g_get_monotonic_time();
            unsigned delay;
            if (!self.ever_ready) {
                if (++self.startup_failures > 5 || now >= self.startup_end) {
                    self.diagnostic << "Input worker startup retry limit reached; leaving input released\n";
                    g_main_loop_quit(self.loop); return;
                }
                const auto remaining = static_cast<unsigned>((self.startup_end - now + 999) / 1000);
                delay = std::min(200u << (self.startup_failures - 1), remaining);
            } else {
                while (!self.failures.empty() && now - self.failures.front() > 30 * G_USEC_PER_SEC) self.failures.pop_front();
                self.failures.push_back(now);
                if (self.failures.size() > 3) {
                    self.diagnostic << "Input worker restart limit reached; leaving input released\n";
                    g_main_loop_quit(self.loop); return;
                }
                delay = 200u << (self.failures.size() - 1);
            }
            self.diagnostic << "Input worker failed; restarting in " << delay << " ms\n";
            self.retry = g_timeout_add(delay, +[](void *data) -> gboolean {
                auto &self = *static_cast<Supervisor *>(data);
                self.retry = 0;
                if (!self.launch()) g_main_loop_quit(self.loop);
                return G_SOURCE_REMOVE;
            }, &self);
        }, this);
        return true;
    }

    int run() {
        signal(SIGPIPE, SIG_IGN);
        term_source = g_unix_signal_add(SIGTERM, +[](void *data) -> gboolean {
            auto &self = *static_cast<Supervisor *>(data);
            self.term_source = 0; self.stop(); return G_SOURCE_REMOVE;
        }, this);
        interrupt_source = g_unix_signal_add(SIGINT, +[](void *data) -> gboolean {
            auto &self = *static_cast<Supervisor *>(data);
            self.interrupt_source = 0; self.stop(); return G_SOURCE_REMOVE;
        }, this);
        if (launch()) g_main_loop_run(loop);
        if (result != 0 && options.notify_failure) notify_input_failure();
        return result;
    }
};

}  // namespace

int supervise_service(const std::vector<std::string> &command, int ready_fd, const SupervisorOptions &options) {
    if (command.empty()) return 2;
    try {
        Supervisor supervisor(command, ready_fd, options);
        return supervisor.run();
    } catch (const std::exception &error) {
        std::cerr << "Cannot supervise input: " << error.what() << '\n';
        if (options.notify_failure) notify_input_failure();
        return 1;
    }
}

}  // namespace spinel::ime
