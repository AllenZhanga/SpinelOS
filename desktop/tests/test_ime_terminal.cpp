#include "ime_editor_test_support.hpp"
#include "ime/control.hpp"
#include "ime/user_dictionary.hpp"

using namespace spinel::ime::testing;

namespace {
std::string hex(std::string_view bytes) {
    std::string result;
    for (const unsigned char byte : bytes) {
        result += "0123456789abcdef"[byte >> 4]; result += "0123456789abcdef"[byte & 15];
    }
    return result;
}
}

int main(int argc, char **argv) {
    if (argc != 4) return 2;
    try {
        const char *runtime = std::getenv("XDG_RUNTIME_DIR"); require(runtime, "terminal test runtime is missing");
        const std::string socket = std::string(runtime) + "/terminal-control.sock";
        const std::string personal = std::string(runtime) + "/terminal-personal.log";
        Child service; service.start(argv[1], argv[2], personal);
        Injector injector; injector.initialize();
        Child application; application.start_args({argv[3], "-d", runtime, "-e", "/usr/bin/python3", SPINEL_IME_TERMINAL_CHILD, "--socket", socket});
        expect(injector, socket, "ready", "1", "Spinel Terminal did not start its PTY child");
        const auto deadline = Clock::now() + std::chrono::seconds(3);
        while (!spinel::ime::query_native_input().active && Clock::now() < deadline) pump(injector, 10);
        require(spinel::ime::query_native_input().active, "Spinel Terminal did not activate native text input");
        injector.type("shurufa"); pump(injector, 50);
        require(request(socket, "text").empty(), "pinyin leaked into the terminal PTY before confirmation");
        injector.tap(KEY_SPACE);
        expect(injector, socket, "text", hex("输入法"), "Spinel Terminal did not receive the confirmed Chinese bytes");
        std::cout << "PASS actual Spinel Terminal preedit isolation and Chinese PTY commit\n";

        request(socket, "clear");
        std::string expected;
        for (int i = 0; i < 600; ++i) { injector.type("shurufa"); injector.tap(KEY_SPACE); expected += "输入法"; }
        injector.tap(KEY_BACKSPACE); injector.type("shurufa"); injector.tap(KEY_SPACE);
        expected += "\x7f输入法";
        expect(injector, socket, "text", hex(expected), "terminal burst reordered converted text and Backspace", std::chrono::seconds(10));
        std::cout << "PASS actual Spinel Terminal 600-word burst and raw Backspace ordering\n";

        request(socket, "clear");
        injector.toggle();
        const std::string english = "thequickbrownfoxjumpsoverthelazydog";
        const auto start = Clock::now(); injector.type(english);
        expect(injector, socket, "text", hex(english), "terminal English passthrough dropped bytes");
        const auto milliseconds = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - start).count();
        require(milliseconds < 500, "terminal English burst regressed to per-key waits");
        injector.key(KEY_LEFTCTRL, true); injector.tap(KEY_C); injector.key(KEY_LEFTCTRL, false);
        expected = english + "\x03";
        expect(injector, socket, "text", hex(expected), "terminal Ctrl+C was consumed by the input method");
        injector.toggle(); injector.type("shurufa"); injector.tap(KEY_SPACE); expected += "输入法";
        expect(injector, socket, "text", hex(expected), "terminal mode switch crossed raw and Chinese bytes");
        std::cout << "PASS actual Spinel Terminal English burst " << milliseconds << " ms, Ctrl+C and mode switch\n";

        request(socket, "clear"); injector.type("shurufa"); injector.tap(KEY_ENTER);
        expect(injector, socket, "text", hex("shurufa"), "terminal Enter did not preserve original pinyin");
        request(socket, "clear"); injector.type("shu"); injector.tap(KEY_ESC); injector.tap(KEY_ENTER);
        expect(injector, socket, "text", hex("\r"), "terminal canceled composition leaked letters or consumed Enter");

        request(socket, "canonical");
        injector.type("shurufa"); injector.tap(KEY_SPACE); injector.tap(KEY_BACKSPACE);
        injector.type("shurufa"); injector.tap(KEY_SPACE); injector.tap(KEY_ENTER);
        expect(injector, socket, "text", hex("输入输入法\n"), "terminal canonical UTF-8 erase corrupted the Chinese line");
        std::cout << "PASS actual Spinel Terminal Enter, cancel and canonical Chinese line editing\n";
        request(socket, "quit");
        const auto application_status = application.stop(0), service_status = service.stop();
        require(WIFEXITED(application_status) && WEXITSTATUS(application_status) == 0, "Spinel Terminal did not exit cleanly");
        require(WIFEXITED(service_status) && WEXITSTATUS(service_status) == 0, "terminal input service did not exit cleanly");
        spinel::ime::UserDictionary learned;
        require(learned.open(personal).ok, "cannot reopen terminal learning log");
        const auto words = learned.lookup("shurufa");
        require(words.size() == 1 && words[0].text == "输入法" && words[0].count == 605, "terminal learning lost or duplicated confirmed words");
        std::cout << "Actual Spinel Terminal input integration tests passed\n";
        return 0;
    } catch (const std::exception &error) { std::cerr << "[FAIL] " << error.what() << '\n'; return 1; }
}
