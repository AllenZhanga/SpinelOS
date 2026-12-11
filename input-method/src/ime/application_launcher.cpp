#include "application_launcher.hpp"
#include "control.hpp"

#include <glib.h>
#include <cerrno>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <string_view>
#include <unistd.h>
#include <vector>

namespace spinel::ime {

int launch_application(int argc, char **argv) {
    if (argc < 5) { std::cerr << "Usage: spinel-ime-ctl launch gtk-wayland|electron-wayland|electron-x11 [--gtk-cache FILE] -- PROGRAM [ARGS...]\n"; return 2; }
    const std::string_view mode = argv[2];
    if (mode != "gtk-wayland" && mode != "electron-wayland" && mode != "electron-x11") {
        std::cerr << "Unknown application input mode\n"; return 2;
    }
    std::filesystem::path cache;
    int index = 3;
    if (index < argc && std::string_view(argv[index]) == "--gtk-cache") {
        if (mode != "electron-x11" || index + 1 >= argc) { std::cerr << "GTK cache is only used by electron-x11\n"; return 2; }
        cache = argv[index + 1]; index += 2;
    }
    if (index >= argc || std::string_view(argv[index++]) != "--" || index >= argc) {
        std::cerr << "Supply -- followed by the application command\n"; return 2;
    }
    std::vector<std::string> values;
    for (; index < argc; ++index) {
        const std::string_view value = argv[index];
        if (value.starts_with("--ozone-platform") || value.starts_with("--gtk-version")) {
            std::cerr << "The launcher supplies the Ozone and GTK platform switches\n"; return 2;
        }
        values.emplace_back(value);
    }
    const auto state = query_native_input();
    if (!state.running) { std::cerr << "Start the Spinel input service in this session before launching an application\n"; return 1; }
    if (mode == "electron-x11") {
        if (!state.xim) { std::cerr << "The input service must be started with --xim for this application mode\n"; return 1; }
        if (cache.empty()) {
            const char *data = g_getenv("XDG_DATA_HOME"), *home = g_getenv("HOME");
            if (data && *data) cache = std::filesystem::path(data) / "spinel-ime/gtk3-immodules.cache";
            else if (home && *home) cache = std::filesystem::path(home) / ".local/share/spinel-ime/gtk3-immodules.cache";
        }
        std::error_code error;
        if (cache.empty() || !std::filesystem::is_regular_file(cache, error)) {
            std::cerr << "Prepare a GTK3 module cache in the application's runtime and supply --gtk-cache FILE\n"; return 1;
        }
        g_setenv("GDK_BACKEND", "x11", TRUE);
        g_setenv("GTK_IM_MODULE", "spinel", TRUE);
        g_setenv("GTK_IM_MODULE_FILE", cache.c_str(), TRUE);
        g_setenv("XMODIFIERS", "@im=spinel", TRUE);
        g_setenv("SPINEL_IME_GTK3_DIRECT_KEYS", "1", TRUE);
        values.insert(values.end(), {"--ozone-platform=x11", "--gtk-version=3"});
    } else {
        if (mode == "gtk-wayland") {
            g_setenv("GDK_BACKEND", "wayland", TRUE);
            g_setenv("GTK_IM_MODULE", "wayland", TRUE);
        } else {
            // Chromium uses Ozone/text-input, not GTK's IM module. Its helper
            // processes may use a different GDK backend (e.g. meeting windows).
            g_unsetenv("GDK_BACKEND");
            g_unsetenv("GTK_IM_MODULE");
        }
        g_unsetenv("GTK_IM_MODULE_FILE");
        g_unsetenv("SPINEL_IME_GTK3_DIRECT_KEYS");
        g_unsetenv("XMODIFIERS");
        if (mode == "electron-wayland") values.insert(values.end(), {
            "--ozone-platform=wayland", "--enable-wayland-ime", "--wayland-text-input-version=3"});
    }
    std::vector<char *> arguments;
    for (auto &value : values) arguments.push_back(value.data());
    arguments.push_back(nullptr);
    execvp(arguments[0], arguments.data());
    std::cerr << "Cannot launch application: " << std::strerror(errno) << '\n';
    return 1;
}

}  // namespace spinel::ime
