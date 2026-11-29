#include "ime_editor_test_support.hpp"
#include "ime/user_dictionary.hpp"
#include "ime/control.hpp"
#include <tuple>

using namespace spinel::ime::testing;

#if defined(__has_feature)
#if __has_feature(address_sanitizer)
#define SPINEL_IME_ASAN_TEST 1
#endif
#endif
#if defined(__SANITIZE_ADDRESS__) || defined(SPINEL_IME_ASAN_TEST)
// Sanitizer instrumentation adds substantial cost to 9,600 synchronous XIM
// key events. Keep the same workload and assertions with a larger test budget.
constexpr auto burst_timeout = std::chrono::seconds(25);
#else
constexpr auto burst_timeout = std::chrono::seconds(10);
#endif

int main(int argc, char **argv) {
    if (argc != 4 && (argc != 5 || std::string_view(argv[4]) != "xim")) return 2;
    try {
        const char *runtime = std::getenv("XDG_RUNTIME_DIR"); require(runtime, "test runtime is missing");
        const bool xim = argc == 5;
        if (xim) {
            require(std::string_view(runtime).starts_with("/tmp/spinel-ime-wayland-") && std::getenv("DISPLAY"), "private XWayland display is missing");
            setenv("GDK_BACKEND", "x11", 1); setenv("GTK_IM_MODULE", "spinel", 1);
            setenv("XMODIFIERS", "@im=spinel", 1); setenv("SPINEL_IME_TEST_XIM", "1", 1);
        }
        const std::string socket = std::string(runtime) + "/gtk-control.sock";
        const std::string personal = std::string(runtime) + "/gtk-personal.log";
        Child service; service.start(argv[1], argv[2], personal, true, true, xim);
        Injector injector; injector.initialize();
        Child application; application.start_args({argv[3], "--socket", socket});
        expect(injector, socket, "ready", "1", "editor input field did not become active");
        // Widget focus precedes the toolkit's text-input activation. Inject
        // only once the actual IME is active, as the terminal driver does.
        if (!xim) {
            const auto activation_deadline = Clock::now() + std::chrono::seconds(3);
            while (!spinel::ime::query_native_input().active && Clock::now() < activation_deadline) pump(injector, 10);
            require(spinel::ime::query_native_input().active, "editor did not activate the input method");
            require(wl_display_roundtrip(injector.display) >= 0, "cannot synchronize editor input activation");
        }
        const auto toolkit = request(socket, "toolkit");
        std::cout << "Testing native editor toolkit: " << toolkit << '\n';
        injector.type("shurufa");
        expect(injector, socket, "preedit", "shurufa", "editor preedit dropped a pinyin letter");
        require(request(socket, "text").empty(), "raw pinyin leaked into GTK buffer");
        if (const char *capture = std::getenv("SPINEL_IME_GTK_SCREENSHOT")) {
            Child picture; picture.start_args({"/usr/bin/grim", capture});
            int status = 0; waitpid(picture.pid, &status, 0); picture.pid = -1;
            require(WIFEXITED(status) && WEXITSTATUS(status) == 0, "editor screenshot failed");
        }
        injector.tap(KEY_SPACE);
        expect(injector, socket, "text", "输入法", "editor did not receive Chinese commit");
        std::cout << "PASS native editor preedit and Chinese buffer commit\n";

        request(socket, "clear"); pump(injector, 30);
        std::string expected;
        for (int i = 0; i < 100; ++i) { injector.type("shurufa"); injector.tap(KEY_SPACE); expected += "输入法"; }
        expect(injector, socket, "text", expected, "native editor continuous input lost text");
        std::cout << "PASS native editor continuous 100-word input\n";

        request(socket, "clear"); pump(injector, 30);
        std::string large;
        if (toolkit == "GTK4") require(request(socket, "delay-burst") == "OK", "cannot delay private editor");
        for (int i = 0; i < 600; ++i) { injector.type("shurufa"); injector.tap(KEY_SPACE); large += "输入法"; }
        injector.tap(KEY_BACKSPACE); injector.type("shurufa"); injector.tap(KEY_SPACE);
        large.resize(large.size() - std::string("法").size()); large += "输入法";
        expect(injector, socket, "text", large, "editor multi-frame burst or subsequent editing lost text", burst_timeout);
        std::cout << "PASS native editor burst beyond the protocol context limit and immediate editing\n";

        request(socket, "clear"); pump(injector, 30);
        injector.toggle(); injector.type("abc");
        expect(injector, socket, "text", "abc", "editor English passthrough failed");
        injector.toggle(); injector.type("shurufa"); injector.tap(KEY_SPACE);
        expect(injector, socket, "text", "abc输入法", "editor mixed input lost text after switching mode");
        std::cout << "PASS native editor English and Chinese mode transitions\n";
        if (!xim) {
            request(socket, "clear"); pump(injector, 30);
            verify_mixed_english(injector, socket);
        }

        request(socket, "clear"); pump(injector, 30);
        injector.tap(KEY_3); injector.tap(KEY_DOT); injector.tap(KEY_1); injector.tap(KEY_4);
        expect(injector, socket, "text", "3.14", "editor decimal input failed");
        std::cout << "PASS native editor numeric decimal point\n";

        request(socket, "clear"); pump(injector, 30);
        injector.type("shurufa"); injector.tap(KEY_SPACE); injector.tap(KEY_BACKSPACE);
        injector.type("shurufa"); injector.tap(KEY_SPACE);
        expect(injector, socket, "text", "输入输入法", "editor rapid editing reordered text and Backspace");
        std::cout << "PASS native editor rapid editing\n";

        request(socket, "clear"); pump(injector, 30);
        injector.toggle(); injector.type("abc"); injector.toggle();
        injector.type("shurufa"); injector.tap(KEY_SPACE);
        expect(injector, socket, "text", "abc输入法", "editor rapid mode transition reordered raw and converted text");
        std::cout << "PASS native editor rapid mode transitions\n";

        request(socket, "clear"); pump(injector, 30);
        injector.toggle(); injector.type("abc");
        injector.key(KEY_LEFTSHIFT, true); injector.tap(KEY_LEFT); injector.tap(KEY_LEFT); injector.key(KEY_LEFTSHIFT, false);
        injector.type("x"); injector.toggle(); injector.type("shurufa"); injector.tap(KEY_SPACE);
        expect(injector, socket, "text", "ax输入法", "editor raw selection replacement crossed Chinese output");
        std::cout << "PASS native editor raw selection replacement and Chinese transition\n";

        request(socket, "clear"); pump(injector, 30);
        injector.toggle(); injector.type("ab");
        expect(injector, socket, "text", "ab", "editor did not receive baseline raw text");
        injector.tap(KEY_BACKSPACE); injector.type("b"); injector.toggle();
        injector.type("shurufa"); injector.tap(KEY_SPACE);
        expect(injector, socket, "text", "ab输入法", "editor state-restoring edits crossed Chinese output");
        std::cout << "PASS native editor state-restoring raw edits\n";

        request(socket, "clear"); pump(injector, 30);
        injector.type("shu"); expect(injector, socket, "preedit", "shu", "editor composition failed before focus change");
        request(socket, "focus2"); pump(injector, 30);
        injector.type("shurufa"); injector.tap(KEY_SPACE);
        expect(injector, socket, "text2", "输入法", "editor input failed after moving to another field");
        const auto old_field = request(socket, "text1");
        require(old_field.empty() || (toolkit == "Qt6" && old_field == "shu"), "old editor field received a stale converted commit");
        std::cout << "PASS native editor focus transition\n";

        for (const auto raw : {"shurf", "shuruf", "shurfa"}) {
            request(socket, "clear"); pump(injector, 30);
            injector.type(raw); injector.tap(KEY_SPACE);
            expect(injector, socket, "text", "输入法", "editor mixed spelling did not commit the expected word");
        }
        std::cout << "PASS native editor mixed full/initial spelling\n";

        for (int i = 0; i < 10; ++i) {
            request(socket, "clear"); pump(injector, 30);
            injector.type("shu"); expect(injector, socket, "preedit", "shu", "editor did not start repeated focus composition");
            request(socket, i % 2 == 0 ? "focus1" : "focus2");
            request(socket, "clear"); pump(injector, 30);
            injector.type("shurufa"); injector.tap(KEY_SPACE);
            expect(injector, socket, "text", "输入法", "editor lost input during repeated focus changes");
            const auto previous = request(socket, i % 2 == 0 ? "text2" : "text1");
            require(previous.empty() || (toolkit == "Qt6" && previous == "shu"), "repeated focus changes committed to an old editor field");
        }
        std::cout << "PASS native editor 10 consecutive composition focus changes\n";

        if (xim) { injector.type("shu"); expect(injector, socket, "preedit", "shu", "XIM composition failed before changing field purpose"); }
        request(socket, "password"); pump(injector, 30); injector.type("mimaceshi");
        expect(injector, socket, "text", "mimaceshi", "editor password field did not receive raw text");
        require(request(socket, "preedit").empty(), "editor password field has a composition");
        std::cout << "PASS native editor password input\n";
        if (xim) {
            request(socket, "normal"); pump(injector, 30); injector.type("shurufa"); injector.tap(KEY_SPACE);
            expect(injector, socket, "text", "输入法", "XIM input did not recover after leaving a password field");
        }
        request(socket, "quit");
        const auto application_status = application.stop(0), service_status = service.stop();
        require(WIFEXITED(application_status) && WEXITSTATUS(application_status) == 0, "editor probe did not exit cleanly");
        require(WIFEXITED(service_status) && WEXITSTATUS(service_status) == 0, "input service did not exit cleanly");
        if (xim) {
            spinel::ime::UserDictionary learned;
            require(learned.open(personal).ok && learned.lookup("shurufa").empty() && learned.lookup("mimaceshi").empty(),
                    "XIM editor input unexpectedly learned converted or password text");
            std::cout << "XIM native editor input integration tests passed\n";
            return 0;
        }
        spinel::ime::UserDictionary learned;
        require(learned.open(personal).ok, "cannot reopen GTK learning log");
        const auto words = learned.lookup("shurufa");
        require(words.size() == 1 && words[0].text == "输入法" && words[0].count == 721,
                "editor confirmed input was lost or duplicated in persistent learning");
        for (const auto &[raw, text, count] : std::vector<std::tuple<std::string, std::string, unsigned>>{
                 {"nvidia", "Nvidia", 1}, {"amd", "AMD", 2}, {"intel", "Intel", 1},
                 {"token", "token", 1}, {"toke", "token", 1}, {"qsp", "QSP", 1}}) {
            const auto entries = learned.lookup(raw);
            require(entries.size() == 1 && entries[0].text == text && entries[0].count == count,
                    "mixed English confirmation, cancellation or literal Enter polluted learning");
        }
        require(learned.lookup("mimaceshi").empty(), "editor password input entered personal learning data");
        for (const auto raw : {"shurf", "shuruf", "shurfa"}) {
            const auto entries = learned.lookup(raw);
            require(entries.size() == 1 && entries[0].text == "输入法" && entries[0].count == 1,
                    "mixed spelling did not preserve its original learning query");
        }
        std::cout << "Native editor input integration tests passed\n";
        return 0;
    } catch (const std::exception &error) { std::cerr << "[FAIL] " << error.what() << '\n'; return 1; }
}
