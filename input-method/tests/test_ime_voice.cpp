#include "ime_editor_test_support.hpp"
#include "ime/control.hpp"
#include <filesystem>
#include <fstream>
#include <sys/stat.h>
#include <thread>

using namespace spinel::ime;
using namespace spinel::ime::testing;
namespace fs = std::filesystem;

namespace {
void wait(Injector &injector, int milliseconds) {
    const auto until = Clock::now() + std::chrono::milliseconds(milliseconds);
    while (Clock::now() < until) pump(injector, 10);
}
}
int main(int argc, char **argv) {
    try {
        require(argc >= 4, "voice regression requires service, dictionary and GTK probe");
        const fs::path root = std::getenv("XDG_RUNTIME_DIR");
        const auto bin = root / "voice-bin";
        fs::create_directory(bin);
        const auto service_binary = bin / "spinel-ime";
        fs::copy_file(argv[1], service_binary);
        const auto worker = bin / "spinel-ime-speech";
        // No microphone, network or real key is used by these keyboard tests.
        std::ofstream(worker) << "#!/bin/sh\nprintf started >> \"$2.started\"\n"
                                  "printf 'PARTIAL:6K+t6Z+z\\n'\n"
                                  "IFS= read -r action || exit 0\n"
                                  "[ \"$action\" = stop ] || exit 1\n"
                                  "printf 'STATUS:正在大模型整理…\\n'\n"
                                  "sleep 0.25\nprintf 'TEXT:6K+t6Z+z6L6T5YWl\\n'\n";
        chmod(worker.c_str(), 0700);
        const auto config = fs::path(std::getenv("XDG_CONFIG_HOME")) / "spinel-ime/config.conf";
        const auto marker = config.string() + ".started";
        Child service;
        service.start(service_binary.c_str(), argv[2], (root / "voice-personal").string());
        std::string error;
        PreferencePatch patch; patch.voice_enabled = true; patch.voice_polish = false;
        require(set_native_input_preferences(patch, error), "cannot enable voice");
        require(!query_native_input().preferences.voice.polish, "voice polish disable failed");
        patch = {}; patch.voice_polish = true;
        require(set_native_input_preferences(patch, error) && query_native_input().preferences.voice.polish, "voice polish enable failed");
        require(set_native_voice_key("test-only-key", error), "cannot save test key");
        require(query_native_input().voice_ready, "saved key not ready");
        struct stat info{};
        require(stat((config.string() + ".voice-secret").c_str(), &info) == 0 && !(info.st_mode & 0077), "credential is not private");
        patch = {}; patch.voice_endpoint = "https://example.org/asr";
        require(set_native_input_preferences(patch, error) && !query_native_input().voice_ready, "credential followed a different endpoint");
        patch.voice_endpoint = "https://api.deepseek.com/v1/tools/asr";
        require(set_native_input_preferences(patch, error) && query_native_input().voice_ready, "original endpoint credential lost");
        patch = {}; patch.voice_endpoint = "http://example.org/asr";
        require(!set_native_input_preferences(patch, error), "unencrypted endpoint accepted");
        require(!set_native_voice_key("bad\nkey", error), "multiline secret accepted");

        Injector injector; injector.initialize();
        const auto socket = (root / "voice-editor.sock").string();
        Child application; application.start_args({argv[3], "--socket", socket});
        expect(injector, socket, "ready", "1", "voice editor not ready");
        require(set_native_input_mode(false, error), "cannot select English");
        injector.tap(KEY_RIGHTCTRL); wait(injector, 450);
        require(!fs::exists(marker), "short Ctrl press captured audio");
        injector.type("abc");
        injector.key(KEY_RIGHTCTRL, true); injector.tap(KEY_A); injector.key(KEY_RIGHTCTRL, false);
        injector.type("x");
        expect(injector, socket, "text", "x", "right Ctrl+A did not select text");
        require(!fs::exists(marker), "Ctrl shortcut started capture");
        request(socket, "clear"); wait(injector, 40);
        injector.key(KEY_RIGHTCTRL, true); wait(injector, 500);
        require(fs::exists(marker), "long right Ctrl did not start capture");
        injector.key(KEY_RIGHTCTRL, false);
        expect(injector, socket, "text", "语音输入", "released Ctrl did not commit speech in English mode");
        std::cout << "PASS short hold, original Ctrl+A, long hold and Unicode commit\n";

        request(socket, "clear"); wait(injector, 40);
        injector.type("abc");
        injector.key(KEY_RIGHTCTRL, true); wait(injector, 500);
        injector.tap(KEY_A); injector.key(KEY_RIGHTCTRL, false); injector.type("x"); wait(injector, 400);
        expect(injector, socket, "text", "x", "late Ctrl chord was intercepted or committed canceled speech");
        request(socket, "clear"); wait(injector, 40);
        injector.key(KEY_RIGHTCTRL, true); wait(injector, 500); injector.key(KEY_RIGHTCTRL, false);
        request(socket, "focus2"); wait(injector, 500);
        expect(injector, socket, "text2", "", "late transcript followed focus");
        request(socket, "focus1"); wait(injector, 40);
        injector.key(KEY_RIGHTCTRL, true); wait(injector, 500); injector.tap(KEY_ESC); injector.key(KEY_RIGHTCTRL, false); wait(injector, 400);
        expect(injector, socket, "text", "", "Esc failed to cancel recording");
        std::cout << "PASS late Ctrl chord, focus cancellation and Esc\n";

        patch = {}; patch.voice_key = "F8";
        require(set_native_input_preferences(patch, error), "cannot configure voice key");
        const auto before = fs::file_size(marker);
        injector.key(KEY_RIGHTCTRL, true); wait(injector, 450); injector.key(KEY_RIGHTCTRL, false);
        require(fs::file_size(marker) == before, "old shortcut still captured audio");
        injector.key(KEY_F8, true); wait(injector, 500); injector.key(KEY_F8, false);
        expect(injector, socket, "text", "语音输入", "configured F8 failed");
        request(socket, "password"); wait(injector, 80);
        const auto private_before = fs::file_size(marker);
        injector.key(KEY_F8, true); wait(injector, 450); injector.key(KEY_F8, false);
        require(fs::file_size(marker) == private_before, "password field captured audio");
        request(socket, "normal"); wait(injector, 60);
        require(set_native_voice_key("", error) && !query_native_input().voice_ready, "clear key did not revoke readiness");
        require(set_native_input_mode(false, error), "cannot restore English mode");
        injector.type("abc"); expect(injector, socket, "text", "abc", "modifier stuck after speech");
        request(socket, "quit");
        application.stop(0); service.stop();
        std::cout << "PASS configurable key, sensitive input exclusion and credential clearing\n";
        return 0;
    } catch (const std::exception &error) { std::cerr << "[FAIL] " << error.what() << '\n'; return 1; }
}
