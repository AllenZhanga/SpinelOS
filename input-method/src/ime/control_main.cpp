#include "control.hpp"
#include "application_launcher.hpp"
#include <charconv>
#include <iostream>
#include <string_view>

using namespace spinel::ime;
int main(int argc, char **argv) {
    const std::string_view command = argc > 1 ? argv[1] : "help";
    if (command == "launch") return launch_application(argc, argv);
    if (command == "voice-key" && argc == 2) {
        // Read from stdin so the credential never appears in shell history or argv.
        std::string key, error;
        char c;
        while (std::cin.get(c) && c != '\n') {
            if (key.size() >= 512) { std::cerr << "API Key is too long\n"; return 2; }
            key += c;
        }
        if (!set_native_voice_key(key, error)) { std::cerr << "Cannot save voice credential\n"; return 1; }
        return 0;
    }
    if (command == "help" || command == "--help") {
        std::cout << "Usage: spinel-ime-ctl status|chinese|english|toggle|stop|clear-personal\n"
                     "       spinel-ime-ctl reload-dictionary [PATH.spindict]\n"
                     "       spinel-ime-ctl set page-size 3..9\n"
                     "       spinel-ime-ctl set shift-switch on|off\n"
                     "       spinel-ime-ctl set fuzzy-pinyin on|off\n"
                     "       spinel-ime-ctl set theme light|dark\n"
                     "       spinel-ime-ctl set voice-enabled on|off\n"
                     "       spinel-ime-ctl set voice-polish on|off\n"
                     "       spinel-ime-ctl set voice-key Control_R|Control_L|F8|F9|F10|F12\n"
                     "       spinel-ime-ctl set voice-provider deepseek|openai\n"
                     "       spinel-ime-ctl set voice-endpoint HTTPS_URL\n"
                     "       spinel-ime-ctl set voice-model MODEL\n"
                     "       spinel-ime-ctl voice-key  (read API Key from stdin; empty clears it)\n"
                     "       spinel-ime-ctl launch gtk-wayland|electron-wayland|electron-x11 [--gtk-cache FILE] -- PROGRAM [ARGS...]\n"
                     "Requires the user's session D-Bus. Never auto-starts an input backend.\n";
        return 0;
    }
    if (argc == 2 && command == "status") {
        const auto state = query_native_input();
        if (!state.running) { std::cout << (state.present ? "unresponsive\n" : "not running\n"); return 1; }
        std::cout << "running\nlanguage=" << (state.chinese ? "chinese" : "english")
            << "\nactive=" << state.active << "\nlearning=" << state.learning << "\nxim=" << state.xim
            << "\ndictionary_entries=" << state.dictionary_entries << "\npersonal_entries=" << state.personal_entries
            << "\npage_size=" << state.preferences.page_size << "\nshift_switch=" << state.preferences.shift_switch
            << "\nfuzzy_pinyin=" << state.preferences.fuzzy_pinyin
            << "\nvoice_enabled=" << state.preferences.voice.enabled << "\nvoice_polish=" << state.preferences.voice.polish
            << "\nvoice_key=" << state.preferences.voice.key
            << "\nvoice_provider=" << state.preferences.voice.provider << "\nvoice_endpoint=" << state.preferences.voice.endpoint
            << "\nvoice_model=" << state.preferences.voice.model << "\nvoice_ready=" << state.voice_ready
            << "\ntheme=" << (state.preferences.light ? "light" : "dark") << '\n';
        return 0;
    }
    std::string error;
    if (argc == 2 && command == "stop") {
        if (stop_native_input(error)) return 0;
    } else if (argc == 2 && command == "clear-personal") {
        if (clear_native_personal_learning(error)) return 0;
    } else if ((argc == 2 || argc == 3) && command == "reload-dictionary") {
        if (reload_native_dictionary(argc == 3 ? argv[2] : "", error)) return 0;
    } else if (argc == 2 && (command == "chinese" || command == "english" || command == "toggle")) {
        const auto state = command == "toggle" ? query_native_input() : ControlState{};
        if (command == "toggle" && !state.running) { std::cerr << "Input service is not responding\n"; return 1; }
        if (set_native_input_mode(command == "toggle" ? !state.chinese : command == "chinese", error)) return 0;
    } else if (argc == 4 && command == "set") {
        const std::string_view name = argv[2], value = argv[3];
        PreferencePatch patch;
        if (name == "page-size") {
            unsigned size = 0; const auto result = std::from_chars(value.data(), value.data() + value.size(), size);
            if (result.ec == std::errc{} && result.ptr == value.data() + value.size() && size >= 3 && size <= 9) patch.page_size = size;
        } else if (name == "shift-switch" && (value == "on" || value == "off")) patch.shift_switch = value == "on";
        else if (name == "fuzzy-pinyin" && (value == "on" || value == "off")) patch.fuzzy_pinyin = value == "on";
        else if (name == "theme" && (value == "light" || value == "dark")) patch.light = value == "light";
        else if (name == "voice-enabled" && (value == "on" || value == "off")) patch.voice_enabled = value == "on";
        else if (name == "voice-polish" && (value == "on" || value == "off")) patch.voice_polish = value == "on";
        else if (name == "voice-key") patch.voice_key = value;
        else if (name == "voice-provider") patch.voice_provider = value;
        else if (name == "voice-endpoint") patch.voice_endpoint = value;
        else if (name == "voice-model") patch.voice_model = value;
        if (!patch.page_size && !patch.shift_switch && !patch.light && !patch.fuzzy_pinyin && !patch.voice_enabled &&
            !patch.voice_polish && !patch.voice_key && !patch.voice_provider && !patch.voice_endpoint && !patch.voice_model) { std::cerr << "Invalid preference; see --help\n"; return 2; }
        if (set_native_input_preferences(patch, error)) return 0;
    } else { std::cerr << "Invalid command; see --help\n"; return 2; }
    std::cerr << error << '\n'; return 1;
}
