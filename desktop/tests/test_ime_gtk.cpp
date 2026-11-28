#include "ime_wayland_test_support.hpp"

#include <poll.h>
#include <iostream>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/time.h>

namespace {
using namespace spinel::ime::testing;

void pump(Injector &injector, int milliseconds) {
    wl_display_dispatch_pending(injector.display);
    wl_display_flush(injector.display);
    pollfd fd{wl_display_get_fd(injector.display), POLLIN, 0};
    if (poll(&fd, 1, milliseconds) > 0) require(wl_display_dispatch(injector.display) >= 0, "injector connection closed");
}

std::string request(const std::string &path, std::string_view command) {
    const int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    require(fd >= 0, "cannot create GTK probe connection");
    sockaddr_un address{}; address.sun_family = AF_UNIX;
    require(path.size() < sizeof(address.sun_path), "GTK probe socket path is too long");
    std::memcpy(address.sun_path, path.c_str(), path.size() + 1);
    if (connect(fd, reinterpret_cast<sockaddr *>(&address), sizeof(address)) != 0) { close(fd); return {}; }
    timeval timeout{1, 0}; setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
    const std::string line = std::string(command) + '\n';
    require(write(fd, line.data(), line.size()) == static_cast<ssize_t>(line.size()), "cannot write GTK probe command");
    std::string response;
    char buffer[1024];
    for (;;) {
        const auto size = read(fd, buffer, sizeof(buffer));
        if (size <= 0) break;
        response.append(buffer, static_cast<std::size_t>(size));
        if (response.ends_with('\n')) break;
        require(response.size() <= 8192, "GTK probe response is too large");
    }
    close(fd);
    if (response.ends_with('\n')) response.pop_back();
    return response;
}

void expect(Injector &injector, const std::string &path, const char *command, const std::string &value, const char *message) {
    const auto deadline = Clock::now() + std::chrono::seconds(4);
    std::string actual;
    while (Clock::now() < deadline) {
        pump(injector, 10);
        actual = request(path, command);
        if (actual == value) return;
    }
    std::cerr << "GTK " << command << " expected='" << value << "' actual='" << actual << "'\n";
    throw std::runtime_error(message);
}
}

int main(int argc, char **argv) {
    if (argc != 4) return 2;
    try {
        const char *runtime = std::getenv("XDG_RUNTIME_DIR"); require(runtime, "test runtime is missing");
        const std::string socket = std::string(runtime) + "/gtk-control.sock";
        const std::string personal = std::string(runtime) + "/gtk-personal.log";
        Child service; service.start(argv[1], argv[2], personal);
        Injector injector; injector.initialize();
        Child application; application.start_args({argv[3], "--socket", socket});
        expect(injector, socket, "ready", "1", "GTK input field did not become active");
        injector.type("shurufa");
        expect(injector, socket, "preedit", "shurufa", "GTK preedit dropped a pinyin letter");
        require(request(socket, "text").empty(), "raw pinyin leaked into GTK buffer");
        if (const char *capture = std::getenv("SPINEL_IME_GTK_SCREENSHOT")) {
            Child picture; picture.start_args({"/usr/bin/grim", capture});
            int status = 0; waitpid(picture.pid, &status, 0); picture.pid = -1;
            require(WIFEXITED(status) && WEXITSTATUS(status) == 0, "GTK screenshot failed");
        }
        injector.tap(KEY_SPACE);
        expect(injector, socket, "text", "输入法", "GTK did not receive Chinese commit");
        std::cout << "PASS real GTK4 preedit and Chinese buffer commit\n";

        request(socket, "clear"); pump(injector, 30);
        std::string expected;
        for (int i = 0; i < 100; ++i) { injector.type("shurufa"); injector.tap(KEY_SPACE); expected += "输入法"; }
        expect(injector, socket, "text", expected, "real GTK continuous input lost text");
        std::cout << "PASS real GTK4 continuous 100-word input\n";

        request(socket, "clear"); pump(injector, 30);
        injector.toggle(); injector.type("abc");
        expect(injector, socket, "text", "abc", "GTK English passthrough failed");
        injector.toggle(); injector.type("shurufa"); injector.tap(KEY_SPACE);
        expect(injector, socket, "text", "abc输入法", "GTK mixed input lost text after switching mode");
        std::cout << "PASS real GTK4 English and Chinese mode transitions\n";

        request(socket, "clear"); pump(injector, 30);
        injector.tap(KEY_3); injector.tap(KEY_DOT); injector.tap(KEY_1); injector.tap(KEY_4);
        expect(injector, socket, "text", "3.14", "GTK decimal input failed");
        std::cout << "PASS real GTK4 numeric decimal point\n";

        request(socket, "clear"); pump(injector, 30);
        injector.type("shurufa"); injector.tap(KEY_SPACE); injector.tap(KEY_BACKSPACE);
        injector.type("shurufa"); injector.tap(KEY_SPACE);
        expect(injector, socket, "text", "输入输入法", "GTK rapid editing reordered text and Backspace");
        std::cout << "PASS real GTK4 rapid editing\n";

        request(socket, "clear"); pump(injector, 30);
        injector.toggle(); injector.type("abc"); injector.toggle();
        injector.type("shurufa"); injector.tap(KEY_SPACE);
        expect(injector, socket, "text", "abc输入法", "GTK rapid mode transition reordered raw and converted text");
        std::cout << "PASS real GTK4 rapid mode transitions\n";

        request(socket, "clear"); pump(injector, 30);
        injector.type("shu"); expect(injector, socket, "preedit", "shu", "GTK composition failed before focus change");
        request(socket, "focus2"); pump(injector, 30);
        injector.type("shurufa"); injector.tap(KEY_SPACE);
        expect(injector, socket, "text2", "输入法", "GTK input failed after moving to another field");
        require(request(socket, "text1").empty(), "old GTK field received a stale commit");
        std::cout << "PASS real GTK4 focus transition\n";

        request(socket, "password"); pump(injector, 30); injector.type("mimaceshi");
        expect(injector, socket, "text", "mimaceshi", "GTK password field did not receive raw text");
        require(request(socket, "preedit").empty(), "GTK password field has a composition");
        std::cout << "PASS real GTK4 password input\n";
        request(socket, "quit");
        const auto application_status = application.stop(0), service_status = service.stop();
        require(WIFEXITED(application_status) && WEXITSTATUS(application_status) == 0, "GTK probe did not exit cleanly");
        require(WIFEXITED(service_status) && WEXITSTATUS(service_status) == 0, "input service did not exit cleanly");
        std::cout << "Real GTK4 input integration tests passed\n";
        return 0;
    } catch (const std::exception &error) { std::cerr << "[FAIL] " << error.what() << '\n'; return 1; }
}
