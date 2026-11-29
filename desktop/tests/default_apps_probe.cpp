#include "default_apps.hpp"
#include <iostream>
int main(int argc, char **argv) {
    if (argc < 2) return 2;
    const std::string operation = argv[1];
    if (operation == "set" && argc == 4) {
        std::string error;
        const bool ok = spinel::defaults::set(argv[2], argv[3], error);
        if (!ok) std::cerr << error << '\n';
        return ok ? 0 : 1;
    }
    if (operation == "get" && argc == 3) {
        for (const auto &type : spinel::defaults::types()) if (type.id == argv[2]) {
            const auto state = spinel::defaults::query(type);
            std::cout << state.current_id << '\n' << state.mixed << '\n';
            for (const auto &app : state.apps) std::cout << app.id << '\n';
            return 0;
        }
        return 2;
    }
    g_autoptr(GError) error = nullptr;
    const bool ok = operation == "browser" && argc == 2 ? spinel::defaults::launch_browser(nullptr, &error)
        : operation == "open" && argc == 3 ? spinel::defaults::launch_uri(argv[2], nullptr, &error) : false;
    if (!ok && error) std::cerr << error->message << '\n';
    return ok ? 0 : 1;
}
