#include "store_task.hpp"
#include <cstdio>
#include <csignal>
#include <iostream>
#include <stdexcept>
#include <unistd.h>

using spinel::store::Task;
using spinel::process::Options;
using spinel::process::Outcome;
int failures = 0;
#define CHECK(v) do { if (!(v)) { std::cerr << "FAIL " << __LINE__ << ": " #v "\n"; ++failures; } } while (0)
template<class F> bool until(F done) {
    const auto deadline = g_get_monotonic_time() + 5000000;
    while (!done() && g_get_monotonic_time() < deadline) {
        while (g_main_context_iteration(nullptr, FALSE)) {}
        g_usleep(1000);
    }
    return done();
}
int main(int argc, char **argv) {
    if (argc == 2) {
        std::printf("%d\n", getpid()); std::fflush(stdout);
        if (std::string(argv[1]) == "--slow") sleep(10);
        else { g_usleep(200000); std::fputs("transaction-finished", stdout); }
        return 0;
    }
    const std::string executable = argv[0];
    auto protected_job = std::make_shared<Task>("fixture", "install");
    int notifications = 0;
    protected_job->start(nullptr, [executable](Task &task) {
        for (int i = 0; i < 5000; ++i) { task.log(std::string(100, 'x') + "中文"); task.progress(i % 101, "working"); }
        Options options; options.argv = {executable, "--transaction"};
        auto result = task.command(options, [&](bool, const std::string &line) { task.log(line); });
        if (!result.ok() || result.out.find("transaction-finished") == std::string::npos)
            throw std::runtime_error("cancel killed a protected transaction");
        options.argv = {"/must-not-run-after-cancellation"};
        if (task.command(options).outcome != Outcome::Cancelled)
            throw std::runtime_error("cancel did not prevent next step");
        task.result(130, "cancel");
    }, [&](const auto &) { ++notifications; });
    CHECK(until([&] { return protected_job->snapshot().protected_step; }));
    protected_job->request_cancel();
    CHECK(until([&] { return !protected_job->busy(); }));
    auto snapshot = protected_job->snapshot();
    CHECK(snapshot.cancel_requested && snapshot.exit_code == 130 && snapshot.action == "cancel");
    CHECK(snapshot.log.size() <= 65536 && g_utf8_validate(snapshot.log.c_str(), -1, nullptr));
    CHECK(snapshot.log.find("transaction-finished") != std::string::npos);
    CHECK(notifications < 20);
    std::weak_ptr<Task> weak = protected_job; protected_job.reset();
    CHECK(until([&] { return weak.expired(); }));

    auto query = std::make_shared<Task>("fixture", "query");
    pid_t child = 0; notifications = 0;
    query->start(nullptr, [executable](Task &task) {
        Options options; options.argv = {executable, "--slow"};
        auto result = task.command(options, [&](bool, const std::string &line) {
            task.log(line); // Query output goes through the same bounded snapshot.
        }, true);
        task.result(result.outcome == Outcome::Cancelled ? 130 : 1, "cancel");
    }, [&](const auto &) { ++notifications; });
    CHECK(until([&] { return !query->snapshot().log.empty(); }));
    child = static_cast<pid_t>(std::stoi(query->snapshot().log));
    query->detach(); const int delivered = notifications;
    query->request_cancel();
    CHECK(until([&] { return !query->busy(); }));
    CHECK(query->snapshot().exit_code == 130 && kill(child, 0) == -1);
    CHECK(notifications == delivered);

    auto broken = std::make_shared<Task>("fixture", "install");
    broken->start(nullptr, [](Task &) { throw std::runtime_error("fixture exception"); }, {});
    CHECK(until([&] { return !broken->busy(); }));
    CHECK(broken->snapshot().exit_code == 1 && broken->snapshot().log.find("fixture exception") != std::string::npos);

    // No windows: the workflow's GApplication hold must keep the loop alive.
    g_autoptr(GApplication) app = g_application_new("org.spinelos.StoreTaskFixture", G_APPLICATION_NON_UNIQUE);
    std::shared_ptr<Task> held; bool completed = false;
    struct Fixture { std::shared_ptr<Task> *held; bool *completed; std::string executable; } fixture{&held, &completed, executable};
    g_signal_connect(app, "activate", G_CALLBACK(+[](GApplication *app, gpointer data) {
        auto &fixture = *static_cast<Fixture *>(data);
        *fixture.held = std::make_shared<Task>("fixture", "install");
        (*fixture.held)->start(app, [executable = fixture.executable](Task &task) {
            Options options; options.argv = {executable, "--transaction"};
            task.result(task.command(options).ok() ? 0 : 1, "install");
        }, [&fixture](const auto &snapshot) { if (!snapshot.busy) *fixture.completed = snapshot.exit_code == 0; });
    }), &fixture);
    CHECK(g_application_run(app, 1, argv) == 0);
    CHECK(completed && held && !held->busy());
    weak = held; held.reset(); CHECK(weak.expired());
    if (!failures) std::cout << "PASS store task: protected cancellation, interrupted query, bounded/coalesced logs, detach, exceptions and last-window hold\n";
    return failures ? 1 : 0;
}
