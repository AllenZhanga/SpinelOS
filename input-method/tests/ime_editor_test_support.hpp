#pragma once

#include "ime_wayland_test_support.hpp"
#include <poll.h>
#include <iostream>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/time.h>

namespace spinel::ime::testing {

inline void pump(Injector &injector, int milliseconds) {
    wl_display_dispatch_pending(injector.display);
    wl_display_flush(injector.display);
    pollfd fd{wl_display_get_fd(injector.display), POLLIN, 0};
    if (poll(&fd, 1, milliseconds) > 0) require(wl_display_dispatch(injector.display) >= 0, "injector connection closed");
}

// A cold Electron launch can take longer than an editor interaction under
// parallel CTest. Only wait for the private socket here, not for input focus.
inline void wait_probe_socket(Injector &injector, Child &probe, const std::string &path) {
    const auto start = Clock::now();
    while (access(path.c_str(), F_OK) != 0) {
        require(errno == ENOENT, "cannot inspect editor probe socket");
        int status = 0;
        const auto result = waitpid(probe.pid, &status, WNOHANG);
        if (result > 0) {
            probe.pid = -1;
            std::cerr << "Editor probe " << (WIFEXITED(status) ? "exit code " : "signal ")
                      << (WIFEXITED(status) ? WEXITSTATUS(status) : WTERMSIG(status)) << '\n';
            throw std::runtime_error("editor probe exited before creating its socket");
        }
        require(result == 0 || errno == EINTR, "cannot check editor probe process");
        require(Clock::now() - start < std::chrono::seconds(10), "editor probe did not create its socket within 10s");
        pump(injector, 10);
    }
    std::cout << "Editor probe socket ready after "
              << std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - start).count() << " ms\n";
}

inline std::string request(const std::string &path, std::string_view command) {
    const int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    require(fd >= 0, "cannot create editor probe connection");
    sockaddr_un address{}; address.sun_family = AF_UNIX;
    require(path.size() < sizeof(address.sun_path), "editor probe socket path is too long");
    std::memcpy(address.sun_path, path.c_str(), path.size() + 1);
    if (connect(fd, reinterpret_cast<sockaddr *>(&address), sizeof(address)) != 0) { close(fd); return {}; }
    timeval timeout{1, 0}; setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
    const std::string line = std::string(command) + '\n';
    require(write(fd, line.data(), line.size()) == static_cast<ssize_t>(line.size()), "cannot write editor probe command");
    std::string response;
    char buffer[1024];
    for (;;) {
        const auto size = read(fd, buffer, sizeof(buffer));
        if (size <= 0) break;
        response.append(buffer, static_cast<std::size_t>(size));
        if (response.ends_with('\n')) break;
        require(response.size() <= 16384, "editor probe response is too large");
    }
    close(fd);
    if (response.ends_with('\n')) response.pop_back();
    return response;
}

inline void expect(Injector &injector, const std::string &path, const char *command, const std::string &value, const char *message,
                   std::chrono::milliseconds timeout = std::chrono::seconds(4)) {
    const auto deadline = Clock::now() + timeout;
    std::string actual;
    while (Clock::now() < deadline) {
        pump(injector, 10);
        actual = request(path, command);
        if (actual == value) return;
    }
    std::cerr << "Editor " << command << " expected='" << value << "' actual='" << actual << "'\n";
    std::cerr << "Recent editor events: " << request(path, "events") << '\n';
    throw std::runtime_error(message);
}

inline void verify_mixed_english(Injector &injector, const std::string &socket) {
    std::string text;
    for (const auto &[raw, expected] : std::vector<std::pair<std::string, std::string>>{
             {"shurufa", "输入法"}, {"nvidia", "Nvidia"}, {"amd", "AMD"}, {"intel", "Intel"}, {"token", "token"}, {"toke", "token"}}) {
        injector.type(raw); injector.tap(KEY_SPACE); text += expected;
    }
    expect(injector, socket, "text", text, "mixed Chinese/English candidates lost text or casing");
    injector.type("toke"); injector.tap(KEY_ENTER); text += "toke";
    expect(injector, socket, "text", text, "Enter unexpectedly accepted an English completion");
    injector.type("toke"); injector.tap(KEY_DOT); text += "toke.";
    expect(injector, socket, "text", text, "punctuation silently expanded an English prefix");
    injector.key(KEY_LEFTSHIFT, true); injector.type("amd"); injector.key(KEY_LEFTSHIFT, false); injector.tap(KEY_SPACE); text += "AMD";
    injector.key(KEY_LEFTSHIFT, true); injector.type("qsp"); injector.key(KEY_LEFTSHIFT, false); injector.tap(KEY_SPACE); text += "QSP";
    injector.type("shurufa"); injector.tap(KEY_SPACE); text += "输入法";
    expect(injector, socket, "text", text, "Shift capitals changed language mode or unknown code casing");
    injector.type("token"); injector.tap(KEY_ESC);
    injector.toggle(); injector.type("token"); injector.toggle(); text += "token";
    expect(injector, socket, "text", text, "mixed candidate cancellation or English passthrough changed");
    std::cout << "PASS Chinese/English candidates, names, completion, Enter, Shift capitals and cancellation\n";
}

}  // namespace spinel::ime::testing
