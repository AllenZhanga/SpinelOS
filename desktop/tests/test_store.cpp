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
if args!=['pacman','-Sy','--noconfirm','--needed','nodejs','npm'] and args!=['pacman','-Sy','--noconfirm','--needed','vlc','vlc-plugin-ffmpeg']:
    (root/'unexpected').write_text(repr(args));sys.exit(92)
password=sys.stdin.readline().strip()
if password!='fixture-password':sys.exit(93)
(root/'started').write_text('yes')
for i in range(500):
    print('stdout '+('x'*200),flush=True)
    print('stderr '+('y'*100),file=sys.stderr,flush=True)
print(password,flush=True)
print('__SPINEL_PROG__:65:fixture progress',flush=True)
print('#### 12.3%\r#### 99.6%',flush=True)
print('######################################################################## 100.0%',flush=True)
print('substep downloading 98%',flush=True)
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
    EXPECT(result && result->log.find("####") == std::string::npos);
    EXPECT(result && result->log.find("fixture transaction finished") != std::string::npos && result->percent == 65);

    // Decimal percentage extraction & ASCII progress bar suppression must never jitter on curl --progress-bar output.
    int pct = -1;
    EXPECT(extract_percent_hint("0.4%", pct) && pct == 0);
    EXPECT(extract_percent_hint("12.3%", pct) && pct == 12);
    EXPECT(extract_percent_hint("12.9%", pct) && pct == 13);
    EXPECT(extract_percent_hint("99.6%", pct) && pct == 100);
    EXPECT(extract_percent_hint("######################################################################## 100.0%", pct) && pct == 100);
    EXPECT(extract_percent_hint("[####----] 45%", pct) && pct == 45);
    EXPECT(!extract_percent_hint("plain status line without percent", pct));
    EXPECT(is_progress_bar_redraw("######################################################################## 100.0%"));
    EXPECT(is_progress_bar_redraw("=O=-  #  #"));
    EXPECT(is_progress_bar_redraw("% Total    % Received % Xferd"));
    EXPECT(!is_progress_bar_redraw("==> [1/4] 正在下载更新包 (50%)"));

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

    // VLC install must include vlc-plugin-ffmpeg for H.264/HEVC decoding on Arch Linux.
    fs::remove(root / "fail");
    fs::remove(root / "finished");
    fs::remove(root / "unexpected");
    AppState vlc_state;
    vlc_state.store_view = reinterpret_cast<WebKitWebView *>(1);
    start_store_action(&vlc_state, "install", "id=vlc\nbackend=pacman\npkg=vlc\npassword=fixture-password");
    EXPECT(wait([&] { return !store_is_busy(&vlc_state); }));
    auto vlc_res = store_task_snapshot(&vlc_state);
    EXPECT(vlc_res && vlc_res->exit_code == 0 && fs::exists(root / "finished") && !fs::exists(root / "unexpected"));
    vlc_state.store_view = nullptr;
    shutdown_store_tasks(&vlc_state);

    // Query-only substitutes. The service query is a barrier after the hardware
    // phase so the test does not rely on a sleep to assert a query never ran.
    const auto pacman = root / "pacman";
    EXPECT(write_text_file(pacman.string(), R"PY(#!/usr/bin/python3
from pathlib import Path
import sys
root=Path(__file__).parent
if sys.argv[1]=='-Qq':print('fixture-package');sys.exit(0)
if sys.argv[1] not in ('-Q','-Qu'):sys.exit(92)
with (root/'hardware-queries').open('a') as out:out.write(sys.argv[1]+'\n')
if sys.argv[1]=='-Q':
    print('linux fixture-kernel\nmesa fixture-mesa');sys.exit(1)
mode=(root/'query-mode').read_text()
if mode=='updates':print('linux 1 -> 2\nfixture 1 -> 2');sys.exit(0)
if mode=='none':sys.exit(1)
if mode=='empty-success':sys.exit(0)
if mode=='error-one':print('fixture database read error',file=sys.stderr);sys.exit(1)
if mode=='partial':print('linux 1 -> 2');sys.exit(1)
print('fixture query failed',file=sys.stderr);sys.exit(2)
)PY"));
    fs::permissions(pacman, fs::perms::owner_all);
    const auto systemctl = root / "systemctl";
    EXPECT(write_text_file(systemctl.string(), R"PY(#!/usr/bin/python3
from pathlib import Path
import sys
if 'is-active' not in sys.argv:sys.exit(92)
(Path(__file__).parent/'services-queried').touch()
sys.exit(3)
)PY"));
    fs::permissions(systemctl, fs::perms::owner_all);
    EXPECT(write_text_file((root / "query-mode").string(), "error"));
    AppState catalog;
    catalog.store_view = reinterpret_cast<WebKitWebView *>(1);
    push_store_catalog(&catalog);
    EXPECT(wait([&] { return fs::exists(root / "services-queried"); }));
    EXPECT(!fs::exists(root / "hardware-queries"));
    catalog.store_view = nullptr;
    shutdown_store_tasks(&catalog);

    fs::remove(root / "services-queried");
    AppState settings;
    settings.settings_view = reinterpret_cast<WebKitWebView *>(1);
    push_store_catalog(&settings);
    EXPECT(wait([&] { return fs::exists(root / "services-queried"); }));
    EXPECT(read_first_line((root / "hardware-queries").string(), "") == "-Q");
    settings.settings_view = nullptr;
    shutdown_store_tasks(&settings);

    // Read errors, partial failures and cancellation cannot report "up to date".
    for (const auto &mode : {"error", "error-one", "partial", "none", "empty-success", "updates"}) {
        EXPECT(write_text_file((root / "query-mode").string(), mode));
        auto info = collect_gpu_driver_update_info();
        const std::string value = mode;
        const int expected = value == "updates" ? 2 : (value == "none" || value == "empty-success") ? 0 : -1;
        EXPECT(info.updates_total == expected);
        EXPECT(info.kernel_installed == "fixture-kernel");
        if (value == "updates") EXPECT(info.gpu_updates.size() == 1);
    }
    g_autoptr(GCancellable) cancelled = g_cancellable_new();
    g_cancellable_cancel(cancelled);
    EXPECT(collect_gpu_driver_update_info(cancelled).updates_total == -1);
    fs::remove(pacman);
    EXPECT(collect_gpu_driver_update_info().updates_total == -1);
    setenv("PATH", saved_path.c_str(), 1);
    fs::remove_all(root);
}
}
