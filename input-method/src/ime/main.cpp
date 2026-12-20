#include "wayland_frontend.hpp"
#include "user_dictionary.hpp"
#include "preferences.hpp"
#include "environment.hpp"
#include "supervisor.hpp"
#include "english_lexicon.hpp"
#include "bigram_model.hpp"

#include <charconv>
#include <cstdlib>
#include <fcntl.h>
#include <iostream>
#include <vector>

int main(int argc, char **argv) {
    spinel::ime::WaylandOptions options;
    spinel::ime::SupervisorOptions supervision;
    std::string dictionary, personal, english_dictionary, bigram_dictionary;
    bool mixed_english = true;
    std::string preferences_path;
    bool page_override = false, shift_override = false, theme_override = false, fuzzy_override = false, supervised = false;
    if (argc == 2 && std::string_view(argv[1]) == "--version") { std::cout << "Spinel Input Method " SPINEL_IME_VERSION "\n"; return 0; }
    if (argc == 2 && std::string_view(argv[1]) == "--check-environment") return spinel::ime::check_environment(std::cout);
    for (int i = 1; i < argc; ++i) {
        const std::string_view option(argv[i]);
        if (option == "--help") {
            std::cout << "Usage: spinel-ime [--dictionary FILE.spindict] [--user-dictionary FILE]\n"
                         "                  [--english] [--dark] [--no-learning] [--no-shift-switch] [--fuzzy] [--page-size 3..9]\n"
                         "                  [--config FILE] [--no-control] [--xim] [--supervise] [--ready-fd FD]\n"
                         "                  [--english-dictionary WORDS.tsv] [--bigram-dictionary BIGRAMS.tsv] [--no-mixed-english]\n"
                         "                  [--log-file FILE] [--notify-failure] (require --supervise)\n"
                         "       spinel-ime --version | --check-environment\n"
                         "Requires a Linux Wayland compositor with input-method-v2 and virtual-keyboard-v1.\n"
                         "Readiness writes R after input and control registration.\n";
            return 0;
        }
        if (option == "--english") { options.chinese = false; continue; }
        if (option == "--supervise") { supervised = true; continue; }
        if (option == "--notify-failure") { supervision.notify_failure = true; continue; }
        if (option == "--recover-preedit") { options.recover_preedit = true; continue; }
        if (option == "--dark") { options.light = false; theme_override = true; continue; }
        if (option == "--no-control") { options.control_bus = false; continue; }
        if (option == "--xim") { options.xim = true; continue; }
        if (option == "--no-learning") { options.learning = false; continue; }
        if (option == "--no-mixed-english") { mixed_english = false; continue; }
        if (option == "--no-shift-switch") { options.shift_switch = false; shift_override = true; continue; }
        if (option == "--fuzzy") { options.fuzzy_pinyin = true; fuzzy_override = true; continue; }
        if (i + 1 == argc) { std::cerr << "Missing option value\n"; return 2; }
        const std::string_view value(argv[++i]);
        if (option == "--dictionary") dictionary = value;
        else if (option == "--english-dictionary") english_dictionary = value;
        else if (option == "--bigram-dictionary") bigram_dictionary = value;
        else if (option == "--log-file") supervision.log_file = value;
        else if (option == "--user-dictionary") personal = value;
        else if (option == "--config") preferences_path = value;
        else if (option == "--page-size" || option == "--exit-after-ms" || option == "--ready-fd") {
            unsigned number = 0;
            const auto parsed = std::from_chars(value.data(), value.data() + value.size(), number);
            if (parsed.ec != std::errc{} || parsed.ptr != value.data() + value.size() ||
                (option == "--page-size" && (number < 3 || number > 9)) ||
                (option == "--ready-fd" && number < 3) || number > 3600000) {
                std::cerr << "Invalid numeric option\n"; return 2;
            }
            if (option == "--page-size") { options.page_size = number; page_override = true; }
            else if (option == "--ready-fd") options.ready_fd = static_cast<int>(number);
            else options.exit_after_ms = number;
        } else { std::cerr << "Unknown option " << option << '\n'; return 2; }
    }
    if (!supervised && (!supervision.log_file.empty() || supervision.notify_failure)) {
        std::cerr << "Logging and failure notification require --supervise\n"; return 2;
    }
    if (dictionary.empty()) {
        std::vector<std::filesystem::path> candidates;
        const char *data = std::getenv("XDG_DATA_HOME"), *home = std::getenv("HOME");
        if (data && *data) candidates.emplace_back(std::filesystem::path(data) / "spinel-ime/system.spindict");
        else if (home && *home) candidates.emplace_back(std::filesystem::path(home) / ".local/share/spinel-ime/system.spindict");
        std::error_code error;
        const auto executable = std::filesystem::read_symlink("/proc/self/exe", error);
        if (!error) candidates.emplace_back(executable.parent_path().parent_path() / "share/spinel-ime/system.spindict");
        candidates.emplace_back(SPINEL_IME_DATA_DIR "/system.spindict");
        for (const auto &candidate : candidates) if (std::filesystem::is_regular_file(candidate, error)) { dictionary = candidate.string(); break; }
        if (dictionary.empty()) {
            std::cerr << "No dictionary installed. Supply --dictionary FILE.spindict or compile one with spinel-ime-query.\n"
                         "User data location: $XDG_DATA_HOME/spinel-ime/system.spindict (default ~/.local/share).\n";
            return 2;
        }
    }
    if (options.ready_fd >= 0) {
        const auto flags = fcntl(options.ready_fd, F_GETFL);
        if (flags < 0 || (flags & O_ACCMODE) == O_RDONLY) {
            std::cerr << "Readiness descriptor must be an inherited writable descriptor\n"; return 2;
        }
    }
    if (supervised) {
        std::vector<std::string> command{std::filesystem::read_symlink("/proc/self/exe").string()};
        for (int i = 1; i < argc; ++i) {
            const std::string_view option(argv[i]);
            if (option == "--supervise" || option == "--notify-failure") continue;
            if (option == "--log-file" || option == "--ready-fd") { ++i; continue; }
            command.emplace_back(argv[i]);
            // Preserve option values literally, even if a filename resembles
            // one of the supervisor-only flags removed above.
            if (option == "--dictionary" || option == "--english-dictionary" || option == "--bigram-dictionary" || option == "--user-dictionary" || option == "--config" ||
                option == "--page-size" || option == "--exit-after-ms") command.emplace_back(argv[++i]);
        }
        return spinel::ime::supervise_service(command, options.ready_fd, supervision);
    }
    try {
        if (preferences_path.empty()) {
            const char *config = std::getenv("XDG_CONFIG_HOME"), *home = std::getenv("HOME");
            if (config && *config) preferences_path = (std::filesystem::path(config) / "spinel-ime/config.conf").string();
            else if (home && *home) preferences_path = (std::filesystem::path(home) / ".config/spinel-ime/config.conf").string();
            else { std::cerr << "Cannot resolve input preferences directory\n"; return 1; }
        }
        spinel::ime::Preferences preferences;
        std::string error;
        if (!spinel::ime::load_preferences(preferences_path, preferences, error)) {
            std::cerr << "Cannot load input preferences: " << error << '\n'; return 1;
        }
        options.preferences_path = preferences_path;
        options.voice = preferences.voice;
        if (!page_override) options.page_size = preferences.page_size;
        if (!shift_override) options.shift_switch = preferences.shift_switch;
        if (!theme_override) options.light = preferences.light;
        if (!fuzzy_override) options.fuzzy_pinyin = preferences.fuzzy_pinyin;
        spinel::ime::Dictionary system;
        const auto loaded = system.load_binary(dictionary);
        if (!loaded.ok) { std::cerr << "Cannot load dictionary: " << loaded.error << '\n'; return 1; }
        options.system_dictionary_path = dictionary;
        spinel::ime::BigramModel bigrams;
        {
            std::vector<std::filesystem::path> bg_paths;
            if (!bigram_dictionary.empty()) bg_paths.emplace_back(bigram_dictionary);
            else {
                const char *data = std::getenv("XDG_DATA_HOME"), *home = std::getenv("HOME");
                if (data && *data) bg_paths.emplace_back(std::filesystem::path(data) / "spinel-ime/bigrams.tsv");
                else if (home && *home) bg_paths.emplace_back(std::filesystem::path(home) / ".local/share/spinel-ime/bigrams.tsv");
                bg_paths.emplace_back(std::filesystem::path(dictionary).parent_path() / "bigrams.tsv");
                std::error_code ec;
                const auto executable = std::filesystem::read_symlink("/proc/self/exe", ec);
                if (!ec) {
                    bg_paths.emplace_back(executable.parent_path() / "data/bigrams.tsv");
                    bg_paths.emplace_back(executable.parent_path().parent_path() / "share/spinel-ime/bigrams.tsv");
                }
                bg_paths.emplace_back(SPINEL_IME_DATA_DIR "/bigrams.tsv");
            }
            for (const auto &path : bg_paths) {
                std::error_code ec;
                if (bigram_dictionary.empty() && !std::filesystem::exists(path, ec)) continue;
                const auto bg_loaded = bigrams.load_file(path);
                if (bg_loaded.ok) { options.bigrams = &bigrams; break; }
                std::cerr << "Bigram model unavailable from " << path << ": " << bg_loaded.error << '\n';
            }
        }
        spinel::ime::EnglishLexicon english;
        if (mixed_english) {
            std::vector<std::filesystem::path> paths;
            if (!english_dictionary.empty()) paths.emplace_back(english_dictionary);
            else {
                const char *data = std::getenv("XDG_DATA_HOME"), *home = std::getenv("HOME");
                if (data && *data) paths.emplace_back(std::filesystem::path(data) / "spinel-ime/english.tsv");
                else if (home && *home) paths.emplace_back(std::filesystem::path(home) / ".local/share/spinel-ime/english.tsv");
                paths.emplace_back(std::filesystem::path(dictionary).parent_path() / "english.tsv");
                std::error_code error;
                const auto executable = std::filesystem::read_symlink("/proc/self/exe", error);
                if (!error) {
                    paths.emplace_back(executable.parent_path() / "data/english.tsv");
                    paths.emplace_back(executable.parent_path().parent_path() / "share/spinel-ime/english.tsv");
                }
                paths.emplace_back(SPINEL_IME_DATA_DIR "/english.tsv");
            }
            for (const auto &path : paths) {
                std::error_code error;
                if (english_dictionary.empty() && !std::filesystem::exists(path, error)) continue;
                const auto loaded = english.load_file(path);
                if (loaded.ok) { options.english_lexicon = &english; break; }
                std::cerr << "English candidates unavailable from " << path << ": " << loaded.error << '\n';
            }
        }
        spinel::ime::UserDictionary user;
        if (options.learning) {
            if (personal.empty()) {
                const char *data = std::getenv("XDG_DATA_HOME"), *home = std::getenv("HOME");
                if (data && *data) personal = (std::filesystem::path(data) / "spinel-ime/personal.log").string();
                else if (home && *home) personal = (std::filesystem::path(home) / ".local/share/spinel-ime/personal.log").string();
                else { std::cerr << "Cannot resolve personal dictionary directory\n"; return 1; }
            }
            const auto opened = user.open(personal);
            if (!opened.ok) { std::cerr << "Cannot load personal dictionary: " << opened.error << '\n'; return 1; }
            if (opened.recovered_tail) std::cerr << "Recovered personal dictionary suffix; original bytes were retained\n";
        }
        return spinel::ime::run_wayland(system, options.learning ? &user : nullptr, options);
    } catch (const std::exception &error) { std::cerr << "Input service failed: " << error.what() << '\n'; return 1; }
}
