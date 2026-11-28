#include "wayland_frontend.hpp"
#include "user_dictionary.hpp"

#include <charconv>
#include <cstdlib>
#include <fcntl.h>
#include <iostream>

int main(int argc, char **argv) {
    spinel::ime::WaylandOptions options;
    std::string dictionary, personal;
    for (int i = 1; i < argc; ++i) {
        const std::string_view option(argv[i]);
        if (option == "--help") {
            std::cout << "Usage: spinel-ime --dictionary FILE.spindict [--user-dictionary FILE]\n"
                         "                  [--english] [--dark] [--no-learning] [--no-shift-switch] [--page-size 3..9]\n"
                         "                  [--ready-fd FD] (writes R after Wayland registration)\n";
            return 0;
        }
        if (option == "--english") { options.chinese = false; continue; }
        if (option == "--dark") { options.light = false; continue; }
        if (option == "--no-learning") { options.learning = false; continue; }
        if (option == "--no-shift-switch") { options.shift_switch = false; continue; }
        if (i + 1 == argc) { std::cerr << "Missing option value\n"; return 2; }
        const std::string_view value(argv[++i]);
        if (option == "--dictionary") dictionary = value;
        else if (option == "--user-dictionary") personal = value;
        else if (option == "--page-size" || option == "--exit-after-ms" || option == "--ready-fd") {
            unsigned number = 0;
            const auto parsed = std::from_chars(value.data(), value.data() + value.size(), number);
            if (parsed.ec != std::errc{} || parsed.ptr != value.data() + value.size() ||
                (option == "--page-size" && (number < 3 || number > 9)) ||
                (option == "--ready-fd" && number < 3) || number > 3600000) {
                std::cerr << "Invalid numeric option\n"; return 2;
            }
            if (option == "--page-size") options.page_size = number;
            else if (option == "--ready-fd") options.ready_fd = static_cast<int>(number);
            else options.exit_after_ms = number;
        } else { std::cerr << "Unknown option " << option << '\n'; return 2; }
    }
    if (dictionary.empty()) { std::cerr << "A compiled dictionary is required\n"; return 2; }
    if (options.ready_fd >= 0) {
        const auto flags = fcntl(options.ready_fd, F_GETFL);
        if (flags < 0 || (flags & O_ACCMODE) == O_RDONLY) {
            std::cerr << "Readiness descriptor must be an inherited writable descriptor\n"; return 2;
        }
    }
    try {
        spinel::ime::Dictionary system;
        const auto loaded = system.load_binary(dictionary);
        if (!loaded.ok) { std::cerr << "Cannot load dictionary: " << loaded.error << '\n'; return 1; }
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
