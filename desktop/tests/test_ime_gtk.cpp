#include "ime_editor_test_support.hpp"
#include "ime/user_dictionary.hpp"

using namespace spinel::ime::testing;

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
        std::string large;
        for (int i = 0; i < 600; ++i) { injector.type("shurufa"); injector.tap(KEY_SPACE); large += "输入法"; }
        injector.tap(KEY_BACKSPACE); injector.type("shurufa"); injector.tap(KEY_SPACE);
        large.resize(large.size() - std::string("法").size()); large += "输入法";
        expect(injector, socket, "text", large, "GTK multi-frame burst or subsequent editing lost text");
        std::cout << "PASS real GTK4 burst beyond the protocol context limit and immediate editing\n";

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
        injector.toggle(); injector.type("abc");
        injector.key(KEY_LEFTSHIFT, true); injector.tap(KEY_LEFT); injector.tap(KEY_LEFT); injector.key(KEY_LEFTSHIFT, false);
        injector.type("x"); injector.toggle(); injector.type("shurufa"); injector.tap(KEY_SPACE);
        expect(injector, socket, "text", "ax输入法", "GTK raw selection replacement crossed Chinese output");
        std::cout << "PASS real GTK4 raw selection replacement and Chinese transition\n";

        request(socket, "clear"); pump(injector, 30);
        injector.toggle(); injector.type("ab");
        expect(injector, socket, "text", "ab", "GTK did not receive baseline raw text");
        injector.tap(KEY_BACKSPACE); injector.type("b"); injector.toggle();
        injector.type("shurufa"); injector.tap(KEY_SPACE);
        expect(injector, socket, "text", "ab输入法", "GTK state-restoring edits crossed Chinese output");
        std::cout << "PASS real GTK4 state-restoring raw edits\n";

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
        spinel::ime::UserDictionary learned;
        require(learned.open(personal).ok, "cannot reopen GTK learning log");
        const auto words = learned.lookup("shurufa");
        require(words.size() == 1 && words[0].text == "输入法" && words[0].count == 709,
                "GTK confirmed input was lost or duplicated in persistent learning");
        require(learned.lookup("mimaceshi").empty(), "GTK password input entered personal learning data");
        std::cout << "Real GTK4 input integration tests passed\n";
        return 0;
    } catch (const std::exception &error) { std::cerr << "[FAIL] " << error.what() << '\n'; return 1; }
}
