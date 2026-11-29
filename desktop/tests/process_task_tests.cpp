#include "process_task.hpp"
#include <csignal>
#include <cstdio>
#include <iostream>
#include <thread>
#include <sys/prctl.h>
#include <sys/wait.h>
#include <unistd.h>

using namespace spinel::process;
int failures = 0;
#define CHECK(v) do { if (!(v)) { std::cerr << "FAIL " << __LINE__ << ": " #v "\n"; ++failures; } } while (0)
int main(int argc, char **argv) {
    if (argc == 2) {
        const std::string mode = argv[1];
        if (mode == "--sleep") { std::printf("%d\n", getpid()); std::fflush(stdout); sleep(10); return 0; }
        if (mode == "--fail") { std::fputs("diagnostic", stderr); return 7; }
        if (mode == "--signal") { raise(SIGTERM); return 0; }
        if (mode == "--descendant") {
            const pid_t child = fork();
            if (child == 0) { for (;;) pause(); }
            std::printf("%d\n", child); std::fflush(stdout);
            for (;;) pause();
        }
        if (mode == "--stdin") {
            // Fill stdout before reading stdin: a sequential write/read runner deadlocks.
            std::cout << std::string(256 * 1024, 'o') << std::flush;
            std::string input((std::istreambuf_iterator<char>(std::cin)), {});
            std::cerr << input.size(); return input == std::string(512 * 1024, 'i') ? 0 : 6;
        }
        if (mode == "--flood") {
            const std::string block(4096, 'x');
            for (int i = 0; i < 512; ++i) { std::fputs(block.c_str(), stdout); std::fputs(block.c_str(), stderr); }
            return 0;
        }
        std::fputs("stdout", stdout); std::fputs("stderr", stderr); return 0;
    }
    Options options; options.argv = {argv[0], "--success"};
    auto result = run(options);
    CHECK(result.ok() && result.out == "stdout" && result.err == "stderr" && result.exit_code == 0);
    options.argv[1] = "--fail"; result = run(options);
    CHECK(result.outcome == Outcome::Failed && result.exit_code == 7 && result.err == "diagnostic");
    options.argv[1] = "--signal"; result = run(options);
    CHECK(result.outcome == Outcome::Failed && result.signal == SIGTERM);
    options.argv[1] = "--sleep"; options.timeout_ms = 100;
    result = run(options);
    CHECK(result.outcome == Outcome::TimedOut && !result.out.empty());
    if (!result.out.empty()) CHECK(kill(std::stoi(result.out), 0) == -1);
    options.timeout_ms = 2000;
    g_autoptr(GCancellable) cancel = g_cancellable_new(); options.cancel = cancel;
    std::thread cancellation([cancel] { g_usleep(50000); g_cancellable_cancel(cancel); });
    result = run(options); cancellation.join();
    CHECK(result.outcome == Outcome::Cancelled);
    if (!result.out.empty()) CHECK(kill(std::stoi(result.out), 0) == -1);
    CHECK(run(options).outcome == Outcome::Cancelled);
    options.cancel = nullptr; options.argv[1] = "--flood"; options.output_limit = 8192;
    result = run(options);
    CHECK(result.outcome == Outcome::OutputLimit && result.out.size() <= 8192 && result.err.size() <= 8192);
    options.keep_output_tail = true;
    result = run(options);
    CHECK(result.ok() && result.out.size() == 8192 && result.err.size() == 8192);
    CHECK(prctl(PR_SET_CHILD_SUBREAPER, 1) == 0);
    options.argv[1] = "--descendant"; options.timeout_ms = 100; options.own_process_group = true;
    result = run(options);
    CHECK(result.outcome == Outcome::TimedOut && !result.out.empty());
    if (!result.out.empty()) {
        const auto child = static_cast<pid_t>(std::stoi(result.out));
        int status = 0; pid_t reaped = 0;
        for (int i = 0; i < 100 && reaped == 0; ++i) { reaped = waitpid(child, &status, WNOHANG); if (!reaped) g_usleep(5000); }
        CHECK(reaped == child && WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL);
        if (!reaped) { kill(child, SIGKILL); waitpid(child, &status, 0); }
    }
    options.argv[1] = "--stdin"; options.input.assign(512 * 1024, 'i');
    options.timeout_ms = 5000; options.output_limit = 1024 * 1024;
    size_t streamed = 0;
    result = run(options, [&](bool err, const std::string &chunk) { if (!err) streamed += chunk.size(); });
    CHECK(result.ok() && result.err == "524288" && streamed == 256 * 1024);
    options.argv[1] = "--sleep"; options.timeout_ms = 50;
    result = run(options); CHECK(result.outcome == Outcome::TimedOut);
    options.input.clear();
    options.argv[1] = "--success"; options.timeout_ms = 0;
    CHECK(run(options).ok());
    options.argv = {"/spinel-private-missing-executable"};
    CHECK(run(options).outcome == Outcome::SpawnFailed);
    if (!failures) std::cout << "PASS output bounds/tails, split streams, nonzero/signal, timeout, cancel and child reaping\n";
    return failures ? 1 : 0;
}
