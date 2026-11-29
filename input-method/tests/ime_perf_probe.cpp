#include "ime_editor_test_support.hpp"
#include "ime/control.hpp"
#include <iostream>

using namespace spinel::ime::testing;

namespace {
void checkpoint(const char *name) {
    std::cout << name << std::endl;
    pollfd input{STDIN_FILENO, POLLIN, 0};
    char token;
    require(poll(&input, 1, 180000) > 0 && read(STDIN_FILENO, &token, 1) == 1,
            "performance observer did not release checkpoint");
}
}

int main(int argc, char **argv) {
    if (argc != 3) return 2;
    try {
        const char *runtime = std::getenv("XDG_RUNTIME_DIR");
        require(runtime && std::string_view(runtime).starts_with("/tmp/spinel-ime-perf-"), "private performance session is required");
        Injector injector; injector.initialize();
        Child application; application.start_args({argv[1], "--socket", argv[2]});
        expect(injector, argv[2], "ready", "1", "performance editor did not become active");
        const auto deadline = Clock::now() + std::chrono::seconds(3);
        while (!spinel::ime::query_native_input().active && Clock::now() < deadline) pump(injector, 10);
        require(spinel::ime::query_native_input().active, "performance editor did not activate input");
        require(wl_display_roundtrip(injector.display) >= 0, "performance injector sync failed");
        injector.type("shurufa");
        expect(injector, argv[2], "preedit", "shurufa", "performance preedit failed");
        checkpoint("preedit");
        injector.tap(KEY_SPACE);
        expect(injector, argv[2], "text", "输入法", "performance Chinese commit failed");
        checkpoint("idle"); // Keep the real field focused during the idle sample.
        request(argv[2], "quit");
        const auto status = application.stop(0);
        require(WIFEXITED(status) && WEXITSTATUS(status) == 0, "performance editor did not exit cleanly");
        return 0;
    } catch (const std::exception &error) { std::cerr << error.what() << '\n'; return 1; }
}
