#include "ime_editor_test_support.hpp"
#include "ime/control.hpp"
#include "ime/user_dictionary.hpp"

#include <filesystem>
#include <fstream>
#include <thread>

namespace {
using namespace spinel::ime;
using namespace spinel::ime::testing;

pid_t worker(pid_t supervisor) {
    std::ifstream input("/proc/" + std::to_string(supervisor) + "/task/" + std::to_string(supervisor) + "/children");
    pid_t pid = -1;
    input >> pid;
    return pid;
}

template<typename Condition>
void until(Injector &injector, Condition condition, const char *message) {
    const auto deadline = Clock::now() + std::chrono::seconds(5);
    do {
        pump(injector, 10);
        if (condition()) return;
    } while (Clock::now() < deadline);
    throw std::runtime_error(message);
}

bool reaped(Child &process, int &status) {
    if (waitpid(process.pid, &status, WNOHANG) != process.pid) return false;
    process.pid = -1;
    return true;
}
}

int main(int argc, char **argv) {
    if (argc != 4 && (argc != 5 || std::string_view(argv[4]) != "xim")) return 2;
    try {
        const char *runtime = std::getenv("XDG_RUNTIME_DIR");
        require(runtime && std::string_view(runtime).starts_with("/tmp/spinel-ime-wayland-"), "private recovery test runtime is missing");
        // Delay only this test compositor's socket, never the desktop socket.
        const char *name = std::getenv("WAYLAND_DISPLAY");
        require(name && !std::filesystem::path(name).is_absolute(), "private Wayland socket name is missing");
        const auto socket_path = std::filesystem::path(runtime) / name;
        require(socket_path.parent_path() == std::filesystem::path(runtime), "Wayland socket is outside the private runtime");
        const auto delayed = socket_path.string() + ".delayed";
        std::filesystem::rename(socket_path, delayed);
        std::error_code restored;
        std::jthread restore([&] {
            std::this_thread::sleep_for(std::chrono::milliseconds(2000));
            std::filesystem::rename(delayed, socket_path, restored);
        });
        Child startup;
        startup.start(argv[1], argv[2], std::string(runtime) + "/startup-personal.log", true, true, false, true);
        restore.join();
        require(!restored, "cannot restore private compositor socket");
        const auto startup_status = startup.stop();
        require(WIFEXITED(startup_status) && WEXITSTATUS(startup_status) == 0, "temporary compositor startup recovery failed");
        std::cout << "PASS actual service retries while private Wayland endpoint is temporarily unavailable\n";
        const bool xim = argc == 5;
        if (xim) {
            setenv("GDK_BACKEND", "x11", 1); setenv("GTK_IM_MODULE", "spinel", 1);
            setenv("XMODIFIERS", "@im=spinel", 1);
        }
        const std::string socket = std::string(runtime) + "/recovery.sock";
        const std::string personal = std::string(runtime) + "/recovery-personal.log";
        Injector injector; injector.initialize();
        Child service; service.start(argv[1], argv[2], personal, true, true, xim, true);
        auto pid = worker(service.pid);
        require(pid > 0 && pid != service.pid, "supervisor did not spawn an input worker");
        Child application; application.start_args({argv[3], "--socket", socket});
        wait_probe_socket(injector, application, socket);
        expect(injector, socket, "ready", "1", "recovery editor did not become active");
        // Window focus can precede the toolkit's text-input activation.
        // Match the GTK/terminal probes: never inject before the IME owns input.
        if (!xim) {
            until(injector, [] { return query_native_input().active; }, "recovery editor did not activate the input method");
            require(wl_display_roundtrip(injector.display) >= 0, "cannot synchronize recovery input activation");
        }
        injector.type("shurufa"); injector.tap(KEY_SPACE);
        expect(injector, socket, "text", "输入法", "initial recovery input failed");
        if (!xim) until(injector, [&] {
            return std::filesystem::file_size(personal) > 24;
        }, "confirmed learning was not persisted before the crash");
        std::string error;
        PreferencePatch patch; patch.page_size = 5; patch.light = false;
        require(set_native_input_preferences(patch, error), "cannot save recovery preferences");
        const auto preferences = query_native_input().preferences;
        request(socket, "clear"); pump(injector, 30);
        injector.type("shu");
        expect(injector, socket, "preedit", "shu", "composition did not start before worker crash");
        require(kill(pid, SIGKILL) == 0, "cannot crash the private worker");
        until(injector, [&] {
            const auto next = worker(service.pid);
            if (next <= 0 || next == pid || !query_native_input().running) return false;
            pid = next; return true;
        }, "input service did not restart after worker crash");
        require(query_native_input().preferences == preferences, "worker restart lost saved preferences");
        expect(injector, socket, "preedit", "", "old composition remained after service recovery");
        request(socket, "clear"); pump(injector, 100);
        injector.type("shurufa"); injector.tap(KEY_SPACE);
        expect(injector, socket, "text", "输入法", "open editor did not reconnect to the recovered service");
        std::cout << "PASS crash during composition, same-window reconnect and preferences\n";

        require(stop_native_input(error), "cannot stop supervised input through standalone control");
        int status = 0;
        until(injector, [&] { return reaped(service, status); }, "clean stop restarted the supervised worker");
        require(WIFEXITED(status) && WEXITSTATUS(status) == 0, "supervised clean stop failed");
        {
            UserDictionary learned;
            require(learned.open(personal).ok, "cannot reopen stopped personal dictionary");
            const auto words = learned.lookup("shurufa");
            require(xim ? words.empty() : words.size() == 1 && words[0].count == 2,
                "worker crash damaged learning policy or confirmed learning");
            require(learned.lookup("shu").empty(), "unconfirmed preedit was learned after worker crash");
        }
        request(socket, "clear"); pump(injector, 100);
        injector.type("abc");
        expect(injector, socket, "text", "abc", "keyboard input remained captured after stopping the service");
        std::cout << "PASS clean stop releases keyboard without automatic restart\n";
        if (!xim) {
            injector.key(KEY_LEFTSHIFT, true);
            injector.tap(KEY_LEFT); injector.tap(KEY_LEFT);
            injector.key(KEY_LEFTSHIFT, false); pump(injector, 50);
            service.start(argv[1], argv[2], personal, true, true, false, true);
            pump(injector, 200);
            expect(injector, socket, "text", "abc", "starting input service deleted an existing selection");
            injector.type("x"); injector.tap(KEY_ENTER);
            expect(injector, socket, "text", "ax", "service startup did not preserve the selected range");
            require(stop_native_input(error), "cannot stop selection recovery service");
            until(injector, [&] { return reaped(service, status); }, "selection recovery service did not stop");
            std::cout << "PASS service startup preserves an existing text selection\n";
        }

        // Legacy Xlib may synchronously reopen an IM during directory changes.
        // A server killed inside that handshake can block the GTK main loop.
        // Keep rate-limit policy separate from that unresolved XIM limitation;
        // the native Wayland editor stays open throughout the crash-loop test.
        if (xim) {
            request(socket, "quit");
            const auto application_status = application.stop(0);
            require(WIFEXITED(application_status) && WEXITSTATUS(application_status) == 0, "recovered XIM editor did not exit cleanly");
        }

        service.start(argv[1], argv[2], personal, true, true, xim, true);
        for (int crash = 0; crash < 4; ++crash) {
            const auto previous = worker(service.pid);
            require(previous > 0 && kill(previous, SIGKILL) == 0, "cannot crash supervised worker for rate-limit test");
            if (crash < 3) until(injector, [&] {
                const auto next = worker(service.pid);
                return next > 0 && next != previous && query_native_input().running;
            }, "supervisor did not restart within its allowed retry budget");
        }
        until(injector, [&] { return reaped(service, status); }, "worker crash loop did not stop at the retry limit");
        require(WIFEXITED(status) && WEXITSTATUS(status) == 1, "worker restart limit was not reported as failure");
        if (!xim) {
            request(socket, "clear"); pump(injector, 200);
            expect(injector, socket, "ready", "1", "editor lost keyboard focus at the restart limit");
            injector.type("xyz");
            expect(injector, socket, "text", "xyz", "keyboard input remained captured after reaching the restart limit");
        }
        std::cout << "PASS bounded crash retries\n";
        if (!xim) {
            request(socket, "quit");
            status = application.stop(0);
            require(WIFEXITED(status) && WEXITSTATUS(status) == 0, "recovery editor did not exit cleanly");
        }
        return 0;
    } catch (const std::exception &error) {
        std::cerr << "[FAIL] " << error.what() << '\n'; return 1;
    }
}
