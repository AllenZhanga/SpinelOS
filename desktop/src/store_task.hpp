#pragma once
#include "process_task.hpp"
#include <atomic>
#include <memory>
#include <mutex>

namespace spinel::store {
struct Snapshot {
    bool busy = true, cancel_requested = false, protected_step = false;
    int percent = 0, exit_code = 1;
    std::string id, action, label, log;
};
// One workflow owns its subprocesses and bounded progress independently of UI.
class Task : public std::enable_shared_from_this<Task> {
public:
    using Work = std::function<void(Task &)>;
    using Observer = std::function<void(const Snapshot &)>;
    Task(std::string id, std::string action);
    ~Task();
    void start(GApplication *application, Work work, Observer observer);
    void detach(); // Main context only: stop delivering to an exiting UI.
    Snapshot snapshot() const;
    bool busy() const;
    bool cancelled() const { return cancel_requested_.load(); }
    bool has_structured_progress() const { return structured_progress_.load(); }
    void request_cancel();
    void log(const std::string &line);
    void progress(int percent, const std::string &label, bool structured = false);
    void result(int code, const std::string &action);
    process::Result command(process::Options options, process::Output output = {}, bool interruptible = false);
private:
    void schedule_locked();
    void deliver();
    mutable std::mutex mutex_;
    Snapshot snapshot_;
    std::atomic<bool> cancel_requested_{false};
    std::atomic<bool> structured_progress_{false};
    GCancellable *cancel_ = g_cancellable_new();
    GMainContext *context_ = g_main_context_ref_thread_default();
    GSource *notification_ = nullptr;
    GApplication *application_ = nullptr;
    Observer observer_;
};
}
