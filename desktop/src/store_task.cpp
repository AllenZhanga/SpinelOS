#include "store_task.hpp"
#include <algorithm>
#include <exception>

namespace spinel::store {
Task::Task(std::string id, std::string action) { snapshot_.id = std::move(id); snapshot_.action = std::move(action); }
Task::~Task() {
    if (notification_) { g_source_destroy(notification_); g_source_unref(notification_); }
    if (application_) { g_application_release(application_); g_object_unref(application_); }
    g_object_unref(cancel_); g_main_context_unref(context_);
}
Snapshot Task::snapshot() const { std::lock_guard lock(mutex_); return snapshot_; }
bool Task::busy() const { std::lock_guard lock(mutex_); return snapshot_.busy; }
void Task::detach() { observer_ = {}; }
void Task::schedule_locked() {
    if (notification_) return;
    notification_ = g_timeout_source_new(100);
    g_source_set_callback(notification_, +[](gpointer data) -> gboolean {
        auto self = *static_cast<std::shared_ptr<Task> *>(data); self->deliver(); return G_SOURCE_REMOVE;
    }, new std::shared_ptr<Task>(shared_from_this()), +[](gpointer data) { delete static_cast<std::shared_ptr<Task> *>(data); });
    g_source_attach(notification_, context_);
}
void Task::deliver() {
    Snapshot state;
    {
        std::lock_guard lock(mutex_);
        if (notification_) { g_source_destroy(notification_); g_source_unref(notification_); notification_ = nullptr; }
        state = snapshot_;
    }
    auto observer = observer_; if (observer) observer(state);
}
void Task::log(const std::string &line) {
    g_autofree char *valid = g_utf8_make_valid(line.data(), line.size());
    std::lock_guard lock(mutex_);
    snapshot_.log += valid; snapshot_.log += '\n';
    if (snapshot_.log.size() > 65536) {
        snapshot_.log.erase(0, snapshot_.log.size() - 65536);
        while (!snapshot_.log.empty() && (static_cast<unsigned char>(snapshot_.log.front()) & 0xc0) == 0x80) snapshot_.log.erase(0, 1);
    }
    schedule_locked();
}
void Task::progress(int percent, const std::string &label, bool structured) {
    if (structured) structured_progress_.store(true);
    std::lock_guard lock(mutex_); snapshot_.percent = std::clamp(percent, 0, 100); snapshot_.label = label; schedule_locked();
}
void Task::result(int code, const std::string &action) { std::lock_guard lock(mutex_); snapshot_.exit_code = code; snapshot_.action = action; }
void Task::request_cancel() {
    {
        std::lock_guard lock(mutex_);
        if (!snapshot_.busy || cancel_requested_.exchange(true)) return;
        snapshot_.cancel_requested = true; schedule_locked();
    }
    g_cancellable_cancel(cancel_);
}
process::Result Task::command(process::Options options, process::Output output, bool interruptible) {
    if (cancelled()) { process::Result result; result.outcome = process::Outcome::Cancelled; return result; }
    options.own_process_group = true;
    options.cancel = interruptible ? cancel_ : nullptr;
    if (!interruptible) options.timeout_ms = 0; // Do not kill a package transaction halfway through.
    {
        std::lock_guard lock(mutex_); snapshot_.protected_step = !interruptible; schedule_locked();
    }
    auto result = process::run(options, std::move(output));
    {
        std::lock_guard lock(mutex_); snapshot_.protected_step = false; schedule_locked();
    }
    return result;
}
void Task::start(GApplication *application, Work work, Observer observer) {
    observer_ = std::move(observer);
    if (application) { application_ = G_APPLICATION(g_object_ref(application)); g_application_hold(application_); }
    auto *owner = new std::shared_ptr<Task>(shared_from_this());
    g_autoptr(GTask) task = g_task_new(nullptr, nullptr, +[](GObject *, GAsyncResult *result, gpointer data) {
        std::unique_ptr<std::shared_ptr<Task>> owner(static_cast<std::shared_ptr<Task> *>(data)); auto self = *owner;
        g_task_propagate_boolean(G_TASK(result), nullptr);
        { std::lock_guard lock(self->mutex_); self->snapshot_.busy = false; self->snapshot_.protected_step = false; }
        self->deliver();
        self->observer_ = {}; // Break the observer/controller ownership cycle after completion.
        if (self->application_) { g_application_release(self->application_); g_clear_object(&self->application_); }
    }, owner);
    g_task_set_task_data(task, new Work(std::move(work)), +[](gpointer data) { delete static_cast<Work *>(data); });
    g_task_run_in_thread(task, +[](GTask *task, gpointer, gpointer data, GCancellable *) {
        auto self = *static_cast<std::shared_ptr<Task> *>(g_async_result_get_user_data(G_ASYNC_RESULT(task)));
        try { (*static_cast<Work *>(data))(*self); }
        catch (const std::exception &error) { self->log(std::string("操作失败：") + error.what()); self->result(1, self->snapshot().action); }
        catch (...) { self->log("操作失败，请查看日志后重试。"); self->result(1, self->snapshot().action); }
        g_task_return_boolean(task, TRUE);
    });
}
}
