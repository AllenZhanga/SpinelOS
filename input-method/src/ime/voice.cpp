#include "voice.hpp"
#include <gio/gio.h>
#include <csignal>
#include <cstring>
#include <pthread.h>
#include <unistd.h>

namespace spinel::ime {
struct VoiceInput::Impl {
    GSubprocess *process = nullptr;
    GDataInputStream *output = nullptr;
    Result result;
    Progress progress;
    std::string last_status;
    std::string last_preview;
    bool finished = false;
    guint deadline = 0;
    ~Impl() { if (deadline) g_source_remove(deadline); if (output) g_object_unref(output); if (process) g_object_unref(process); }
    void stop_deadline() { if (deadline) g_source_remove(deadline); deadline = 0; }
    static void read_next_line(const std::shared_ptr<Impl> &state) {
        auto *context = new std::shared_ptr<Impl>(state);
        g_data_input_stream_read_line_async(state->output, G_PRIORITY_DEFAULT, nullptr,
            +[](GObject *object, GAsyncResult *res, gpointer data) {
                std::unique_ptr<std::shared_ptr<Impl>> context(static_cast<std::shared_ptr<Impl> *>(data));
                auto state = *context;
                gsize length = 0;
                g_autofree char *line = g_data_input_stream_read_line_finish(G_DATA_INPUT_STREAM(object), res, &length, nullptr);
                if (state->finished) return;
                if (line && length <= 16384 && g_str_has_prefix(line, "PARTIAL:")) {
                    gsize bytes = 0;
                    g_autofree guchar *decoded = g_base64_decode(line + 8, &bytes);
                    if (bytes <= 4000 && (!bytes || (g_utf8_validate(reinterpret_cast<char *>(decoded), bytes, nullptr) &&
                        !memchr(decoded, 0, bytes)))) {
                        state->last_preview.assign(bytes ? reinterpret_cast<char *>(decoded) : "", bytes);
                        if (state->progress) state->progress(state->last_status, state->last_preview);
                    }
                    read_next_line(state);
                    return;
                }
                if (line && length < 256 && g_str_has_prefix(line, "STATUS:")) {
                    const char *status_str = line + 7;
                    const gsize status_len = length - 7;
                    if (g_utf8_validate(status_str, status_len, nullptr) && !memchr(status_str, 0, status_len)) {
                        state->last_status.assign(status_str, status_len);
                        if (state->progress) state->progress(state->last_status, state->last_preview);
                    }
                    read_next_line(state);
                    return;
                }
                state->finished = true;
                state->stop_deadline();
                std::string text, error;
                if (line && length <= 16384 && g_str_has_prefix(line, "TEXT:")) {
                    gsize bytes = 0;
                    g_autofree guchar *decoded = g_base64_decode(line + 5, &bytes);
                    if (!bytes) text.clear();
                    else if (bytes <= 4000 && g_utf8_validate(reinterpret_cast<char *>(decoded), bytes, nullptr) &&
                        !memchr(decoded, 0, bytes)) text.assign(reinterpret_cast<char *>(decoded), bytes);
                    else error = "识别结果过长或格式无效";
                } else if (line && g_str_has_prefix(line, "ERROR:") && length < 512) error = line + 6;
                else error = "语音服务未正常完成，请检查 Python、PipeWire 和服务配置";
                auto callback = std::move(state->result);
                state->progress = {};
                if (callback) callback(std::move(text), std::move(error));
            }, context);
    }
    static void arm_deadline(const std::shared_ptr<Impl> &state, unsigned milliseconds) {
        state->stop_deadline();
        state->deadline = g_timeout_add_full(G_PRIORITY_DEFAULT, milliseconds, +[](gpointer data) -> gboolean {
            auto state = *static_cast<std::shared_ptr<Impl> *>(data);
            state->deadline = 0;
            if (state->finished) return G_SOURCE_REMOVE;
            state->finished = true;
            g_subprocess_force_exit(state->process);
            auto callback = std::move(state->result);
            state->progress = {};
            if (callback) callback({}, "语音识别超时，请重试");
            return G_SOURCE_REMOVE;
        }, new std::shared_ptr<Impl>(state), +[](gpointer data) { delete static_cast<std::shared_ptr<Impl> *>(data); });
    }
};
VoiceInput::VoiceInput() = default;
VoiceInput::~VoiceInput() { cancel(); }
bool VoiceInput::busy() const { return impl_ && !impl_->finished; }
bool VoiceInput::start(const std::filesystem::path &config, Result result, Progress progress) {
    cancel();
    auto state = std::make_shared<Impl>();
    state->result = std::move(result);
    state->progress = std::move(progress);
    // Resolve alongside the executable, also supporting relocatable packages.
    char executable[4096]{};
    const auto size = readlink("/proc/self/exe", executable, sizeof(executable) - 1);
    const auto helper = size > 0 ? (std::filesystem::path(std::string(executable, size)).parent_path() / "spinel-ime-speech").string() : "spinel-ime-speech";
    state->process = g_subprocess_new(static_cast<GSubprocessFlags>(G_SUBPROCESS_FLAGS_STDIN_PIPE |
        G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_SILENCE), nullptr,
        helper.c_str(), "--config", config.c_str(), nullptr);
    if (!state->process) return false;
    impl_ = state;
    Impl::arm_deadline(state, 180000);
    state->output = g_data_input_stream_new(g_subprocess_get_stdout_pipe(state->process));
    g_subprocess_wait_async(state->process, nullptr, +[](GObject *object, GAsyncResult *res, gpointer) {
        g_subprocess_wait_finish(G_SUBPROCESS(object), res, nullptr);
    }, nullptr);
    Impl::read_next_line(state);
    return true;
}
bool VoiceInput::finish() {
    if (!busy()) return false;
    Impl::arm_deadline(impl_, 60000);
    auto *input = g_subprocess_get_stdin_pipe(impl_->process);
    gsize written = 0;
    // Older GLib versions do not suppress SIGPIPE on a helper that exits just
    // before release. Block/drain only this thread's newly generated signal.
    sigset_t block, previous, pending;
    sigemptyset(&block); sigaddset(&block, SIGPIPE);
    if (pthread_sigmask(SIG_BLOCK, &block, &previous) != 0) { cancel(); return false; }
    sigpending(&pending);
    const bool had_pending = sigismember(&pending, SIGPIPE);
    const bool ok = g_output_stream_write_all(input, "stop\n", 5, &written, nullptr, nullptr);
    if (!ok && !had_pending) { timespec now{}; sigtimedwait(&block, nullptr, &now); }
    pthread_sigmask(SIG_SETMASK, &previous, nullptr);
    if (!ok) { cancel(); return false; }
    g_output_stream_close(input, nullptr, nullptr);
    return true;
}
void VoiceInput::cancel() {
    if (!impl_) return;
    auto state = std::move(impl_);
    state->result = {};
    state->progress = {};
    state->stop_deadline();
    if (state->finished) return;
    state->finished = true;
    g_subprocess_send_signal(state->process, SIGTERM);
    // A network request may be blocked in TLS; reap and bound cancellation.
    auto *process = G_SUBPROCESS(g_object_ref(state->process));
    g_timeout_add_full(G_PRIORITY_DEFAULT, 1000, +[](gpointer data) -> gboolean {
        g_subprocess_force_exit(G_SUBPROCESS(data)); return G_SOURCE_REMOVE;
    }, process, g_object_unref);
}
} // namespace spinel::ime
