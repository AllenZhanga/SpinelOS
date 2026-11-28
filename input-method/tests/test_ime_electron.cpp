#include "ime_editor_test_support.hpp"
#include "ime/control.hpp"
#include "ime/user_dictionary.hpp"
#include "ime/decoder.hpp"

namespace {
using namespace spinel::ime::testing;

void clear(Injector &injector, const std::string &socket) {
    require(request(socket, "clear") == "OK", "cannot clear editor");
    pump(injector, 30);
}

void field(Injector &injector, const std::string &socket, const std::string &name) {
    require(request(socket, "field:" + name) == "OK", "cannot focus editor");
    expect(injector, socket, "ready", "1", "editor did not become active");
    clear(injector, socket);
}

void verify_editor(Injector &injector, const std::string &socket, const std::string &name) {
    field(injector, socket, name);
    injector.type("shurufa");
    expect(injector, socket, "preedit", "shurufa", "Electron composition dropped a pinyin letter");
    expect(injector, socket, "text", "shurufa", "Electron preedit contains extra or missing raw characters");
    require(request(socket, "leaked") == "0", "raw pinyin leaked as non-composing input events");
    if (name == "plain") if (const char *capture = std::getenv("SPINEL_IME_ELECTRON_SCREENSHOT")) {
        Child picture; picture.start_args({"/usr/bin/grim", capture});
        const auto status = picture.stop(0);
        require(WIFEXITED(status) && WEXITSTATUS(status) == 0, "Electron screenshot failed");
    }
    injector.tap(KEY_SPACE);
    expect(injector, socket, "text", "输入法", "Electron did not replace preedit with Chinese");
    expect(injector, socket, "preedit", "", "Electron composition did not end");
    require(request(socket, "leaked") == "0", "Chinese confirmation emitted raw Latin text");
    expect(injector, socket, "cycles", "1", "Electron did not emit one composition end event");
    std::cout << "PASS " << name << " composition, DOM value and input events\n";

    clear(injector, socket);
    injector.toggle(); injector.type("abc"); injector.toggle();
    injector.type("shurufa"); injector.tap(KEY_SPACE);
    expect(injector, socket, "text", "abc输入法", "Electron rapid mode switch reordered text");
    std::cout << "PASS " << name << " rapid mode transitions\n";

    clear(injector, socket);
    injector.tap(KEY_LEFTSHIFT); injector.type("abc"); injector.tap(KEY_LEFTSHIFT);
    expect(injector, socket, "text", "abc", "Electron Shift switch did not preserve English text");
    require(spinel::ime::query_native_input().chinese, "Electron Shift switch did not restore Chinese mode");
    std::string preference_error;
    spinel::ime::PreferencePatch patch; patch.shift_switch = false;
    require(spinel::ime::set_native_input_preferences(patch, preference_error), "cannot disable Shift switch");
    injector.tap(KEY_LEFTSHIFT); pump(injector, 30);
    require(spinel::ime::query_native_input().chinese, "disabled Shift switch changed the language");
    patch.shift_switch = true;
    require(spinel::ime::set_native_input_preferences(patch, preference_error), "cannot enable Shift switch");
    std::cout << "PASS " << name << " Shift switching and preference\n";

    clear(injector, socket);
    std::string expected;
    for (int i = 0; i < 100; ++i) { injector.type("shurufa"); injector.tap(KEY_SPACE); expected += "输入法"; }
    expect(injector, socket, "text", expected, "Electron continuous input lost or duplicated text");
    require(request(socket, "leaked") == "0", "continuous Chinese input leaked raw Latin text");
    std::cout << "PASS " << name << " continuous 100-word input\n";

    clear(injector, socket);
    injector.type("shurufa"); injector.tap(KEY_SPACE); injector.tap(KEY_BACKSPACE);
    injector.type("shurufa"); injector.tap(KEY_SPACE);
    expect(injector, socket, "text", "输入输入法", "Electron rapid editing reordered Backspace");
    std::cout << "PASS " << name << " rapid editing\n";

    if (name == "plain") {
        clear(injector, socket);
        std::string large;
        for (int i = 0; i < 600; ++i) { injector.type("shurufa"); injector.tap(KEY_SPACE); large += "输入法"; }
        injector.tap(KEY_BACKSPACE); injector.type("shurufa"); injector.tap(KEY_SPACE);
        require(spinel::ime::query_native_input().running, "input service stopped answering control requests during the 600-word burst");
        large.resize(large.size() - std::string("法").size()); large += "输入法";
        expect(injector, socket, "text", large, "Electron multi-frame burst or subsequent editing lost text", std::chrono::seconds(10));
        std::cout << "PASS Electron burst beyond the protocol context limit and immediate editing\n";
    }

    clear(injector, socket);
    injector.toggle();
    const std::string english = "thequickbrownfoxjumpsoverthelazydog";
    const auto start = Clock::now();
    injector.type(english);
    expect(injector, socket, "text", english, "Electron English burst did not arrive");
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - start).count();
    std::cout << "English burst latency " << name << ": " << elapsed << " ms\n";
    require(elapsed < 500, "Electron English burst was serialized through per-key timeouts");
    injector.toggle();
    std::cout << "PASS " << name << " English burst latency\n";

    clear(injector, socket);
    injector.toggle(); injector.type("abc");
    injector.key(KEY_LEFTSHIFT, true); injector.tap(KEY_LEFT); injector.tap(KEY_LEFT); injector.key(KEY_LEFTSHIFT, false);
    injector.type("x"); injector.toggle();
    injector.type("shurufa"); injector.tap(KEY_SPACE);
    expect(injector, socket, "text", "ax输入法", "Electron raw selection replacement crossed Chinese output");
    std::cout << "PASS " << name << " raw selection replacement and Chinese transition\n";

    clear(injector, socket);
    injector.toggle(); injector.type("ab");
    expect(injector, socket, "text", "ab", "Electron did not receive baseline raw text");
    injector.tap(KEY_BACKSPACE); injector.type("b"); injector.toggle();
    injector.type("shurufa"); injector.tap(KEY_SPACE);
    expect(injector, socket, "text", "ab输入法", "Electron state-restoring edits crossed Chinese output");
    std::cout << "PASS " << name << " state-restoring raw edits\n";

    clear(injector, socket);
    injector.tap(KEY_3); injector.tap(KEY_DOT); injector.tap(KEY_1); injector.tap(KEY_4); injector.tap(KEY_COMMA);
    injector.type("shurufa"); injector.tap(KEY_DOT);
    expect(injector, socket, "text", "3.14，输入法。", "Electron decimal or Chinese punctuation failed");
    std::cout << "PASS " << name << " numeric text and punctuation\n";

    clear(injector, socket);
    injector.type("shurufa"); expect(injector, socket, "preedit", "shurufa", "Electron composition failed before cancel");
    injector.tap(KEY_ESC);
    expect(injector, socket, "text", "", "Electron canceled composition left committed text");
    std::cout << "PASS " << name << " composition cancellation\n";
}
}

int main(int argc, char **argv) {
    if (argc != 4 && (argc != 5 || std::string_view(argv[4]) != "xim")) return 2;
    std::string socket;
    try {
        const char *runtime = std::getenv("XDG_RUNTIME_DIR"); require(runtime, "test runtime is missing");
        const bool xim = argc == 5;
        if (xim) require(std::string_view(runtime).starts_with("/tmp/spinel-ime-wayland-") && std::getenv("DISPLAY"), "private XWayland display is missing");
        socket = std::string(runtime) + "/electron-control.sock";
        const std::string personal = std::string(runtime) + "/electron-personal.log";
        Child service; service.start(argv[1], argv[2], personal, true, true, xim);
        Injector injector; injector.initialize();
        Child application; application.start_args({argv[3], "--socket", socket});
        expect(injector, socket, "ready", "1", "Electron input field did not become active");
        for (const auto *name : {"plain", "rich", "controlled"}) verify_editor(injector, socket, name);

        field(injector, socket, "plain");
        spinel::ime::Dictionary dictionary;
        require(dictionary.load_binary(argv[2]).ok, "cannot inspect paging dictionary");
        const spinel::ime::Decoder decoder(dictionary);
        for (const auto &[raw, text] : std::vector<std::pair<std::string, std::string>>{
                 {"nh", "你好"}, {"srf", "输入法"}, {"zg", "中国"},
                 {"shurf", "输入法"}, {"shurfa", "输入法"}, {"zhg", "中国"}}) {
            const auto candidates = decoder.candidates(raw);
            const auto found = std::find_if(candidates.begin(), candidates.end(), [&](const auto &c) { return c.text == text; });
            require(found != candidates.end(), "initial spelling candidate is missing");
            const auto index = static_cast<std::size_t>(found - candidates.begin());
            injector.type(raw);
            for (std::size_t page = 0; page < index / 7; ++page) injector.tap(KEY_EQUAL);
            injector.tap(KEY_1 + index % 7);
        }
        expect(injector, socket, "text", "你好输入法中国输入法输入法中国", "Electron initial/mixed spelling did not commit Chinese words");
        clear(injector, socket);
        const auto choices = spinel::ime::Decoder(dictionary).candidates("shi");
        require(choices.size() > 7, "paging fixture needs a second page");
        injector.type("shi"); injector.tap(KEY_EQUAL); injector.tap(KEY_MINUS); injector.tap(KEY_EQUAL); injector.tap(KEY_1);
        expect(injector, socket, "text", choices[7].text, "Electron -/= page navigation failed");
        clear(injector, socket);
        injector.tap(KEY_MINUS); injector.tap(KEY_EQUAL);
        expect(injector, socket, "text", "-=", "non-composing paging keys were swallowed");
        injector.toggle(); injector.tap(KEY_MINUS); injector.tap(KEY_EQUAL); injector.toggle();
        expect(injector, socket, "text", "-=-=", "English paging keys were swallowed");
        std::cout << "PASS Electron initials, -/= paging and literal punctuation\n";

        for (int i = 0; i < 10; ++i) {
            field(injector, socket, "rich"); field(injector, socket, "plain");
            injector.type("shu"); expect(injector, socket, "preedit", "shu", "Electron composition failed before focus change");
            request(socket, "field:rich"); pump(injector, 30);
            injector.type("shurufa"); injector.tap(KEY_SPACE);
            expect(injector, socket, "text", "输入法", "Electron focus transition sent text to wrong field");
            // Chromium confirms its own unconverted preedit when a field blurs.
            // Subsequent IM text must only reach the newly focused field.
            require(request(socket, "value:plain") == "shu", "Electron old field received text from a new composition");
        }
        std::cout << "PASS Electron 10 consecutive focus transitions\n";

        field(injector, socket, "password");
        injector.type("mimaceshi");
        expect(injector, socket, "text", "mimaceshi", "Electron password field did not receive raw text");
        require(request(socket, "preedit").empty(), "Electron password field has a composition");
        std::cout << "PASS Electron password input\n";
        request(socket, "quit");
        const auto application_status = application.stop(0), service_status = service.stop();
        require(WIFEXITED(application_status) && WEXITSTATUS(application_status) == 0, "Electron probe did not exit cleanly");
        require(WIFEXITED(service_status) && WEXITSTATUS(service_status) == 0, "input service did not exit cleanly");
        spinel::ime::UserDictionary learned;
        require(learned.open(personal).ok, "cannot reopen Electron learning log");
        const auto words = learned.lookup("shurufa");
        require(xim ? words.empty() : words.size() == 1 && words[0].text == "输入法" && words[0].count == 932,
                "Electron confirmed input was lost or duplicated in persistent learning");
        for (const auto raw : {"nh", "srf", "zg", "shurf", "shurfa", "zhg"}) {
            const auto initials = learned.lookup(raw);
            require(xim ? initials.empty() : initials.size() == 1 && initials[0].count == 1,
                    "confirmed initials were not learned exactly once");
        }
        require(learned.lookup("mimaceshi").empty(), "Electron password input entered personal learning data");
        std::cout << "Real Electron editor input integration tests passed\n";
        return 0;
    } catch (const std::exception &error) {
        std::cerr << "[FAIL] " << error.what() << '\n';
        return 1;
    }
}
