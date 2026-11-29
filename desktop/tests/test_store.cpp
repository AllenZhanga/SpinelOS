#include "test_harness.hpp"

namespace spinel_test {
void run_store_tests() {
    const fs::path root = fs::path(home_dir()) / "store-task-fixture";
    fs::create_directories(root);
    const auto sudo = root / "sudo";
    // Never delegates to real sudo/pacman. Only the Node.js recipe is accepted.
    EXPECT(write_text_file(sudo.string(), R"PY(#!/usr/bin/python3
import os,sys,time
from pathlib import Path
root=Path(__file__).parent
if sys.argv[1:]==['-n','true']:sys.exit(1)
args=sys.argv[1:]
if args[:3]!=['-S','-p','']:sys.exit(91)
args=args[3:]
if args and args[0]=='env':
    args=args[1:]
    while args and '=' in args[0]:args=args[1:]
if args!=['pacman','-Sy','--noconfirm','--needed','nodejs','npm']:
    (root/'unexpected').write_text(repr(args));sys.exit(92)
password=sys.stdin.readline().strip()
if password!='fixture-password':sys.exit(93)
(root/'started').write_text('yes')
for i in range(500):
    print('stdout '+('x'*200),flush=True)
    print('stderr '+('y'*100),file=sys.stderr,flush=True)
print(password,flush=True)
print('__SPINEL_PROG__:65:fixture progress',flush=True)
time.sleep(.25)
(root/'finished').write_text('yes')
print('fixture transaction finished',flush=True)
sys.exit(7 if (root/'fail').exists() else 0)
)PY"));
    fs::permissions(sudo, fs::perms::owner_all);
    const std::string saved_path = std::getenv("PATH") ? std::getenv("PATH") : "";
    setenv("PATH", root.c_str(), 1);
    const auto wait = [](auto done) {
        const auto deadline = g_get_monotonic_time() + 8000000;
        while (!done() && g_get_monotonic_time() < deadline) {
            while (g_main_context_iteration(nullptr, FALSE)) {}
            g_usleep(1000);
        }
        return done();
    };
    // This target has no WebKit: an opaque non-null view tests subscription
    // decisions; eval_js is a no-op and must never dereference this sentinel.
    AppState state;
    state.store_view = reinterpret_cast<WebKitWebView *>(1);
    const std::string payload = "id=nodejs\nbackend=native\npkg=nodejs\npassword=fixture-password";
    start_store_action(&state, "install", payload);
    EXPECT(store_is_busy(&state));
    EXPECT(wait([&] { return fs::exists(root / "started"); }));
    // Losing the view must not stop or join the transaction on the GUI thread.
    state.store_view = nullptr;
    store_views_changed(&state);
    state.store_view = reinterpret_cast<WebKitWebView *>(1);
    push_store_catalog(&state);
    state.store_view = nullptr;
    store_views_changed(&state);
    start_store_action(&state, "remove", payload);
    EXPECT(store_task_snapshot(&state)->action == "install");
    cancel_store_action(&state);
    EXPECT(wait([&] { return !store_is_busy(&state); }));
    auto result = store_task_snapshot(&state);
    EXPECT(result && result->action == "cancel" && result->exit_code == 130);
    EXPECT(fs::exists(root / "finished") && !fs::exists(root / "unexpected"));
    EXPECT(result && result->log.size() <= 65536 && result->log.find("fixture-password") == std::string::npos);
    EXPECT(result && result->log.find("fixture transaction finished") != std::string::npos && result->percent == 65);

    // Completion must permit a new operation, with failures retained for reopening.
    EXPECT(write_text_file((root / "fail").string(), "yes"));
    start_store_action(&state, "install", payload);
    EXPECT(wait([&] { return !store_is_busy(&state); }));
    result = store_task_snapshot(&state);
    EXPECT(result && result->exit_code == 7 && result->action == "install");

    // The AppState can be destroyed only after observers detach and tasks drain.
    start_store_action(&state, "install", payload);
    state.store_view = nullptr;
    state.shutting_down.store(true);
    shutdown_store_tasks(&state);
    EXPECT(!state.store && !store_is_busy(&state));
    setenv("PATH", saved_path.c_str(), 1);
    fs::remove_all(root);
}
}
