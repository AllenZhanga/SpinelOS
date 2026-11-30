#include "app_management.hpp"
#include <cctype>
#include <fstream>
#include <set>
#include <sstream>

namespace {
bool token(const std::string &value, bool package) {
    if (value.empty() || value.size() > 160 || !std::isalnum(static_cast<unsigned char>(value.front()))) return false;
    for (unsigned char ch : value)
        if (!std::isalnum(ch) && ch != '.' && ch != '_' && ch != '-' && !(package && ch == '+')) return false;
    return true;
}
}
std::map<std::string, ContainerAppPackage> registered_container_apps(const std::filesystem::path &directory) {
    namespace fs = std::filesystem;
    std::map<std::string, ContainerAppPackage> result;
    std::set<std::string> ambiguous;
    std::error_code ec;
    for (const auto &file : fs::directory_iterator(directory, fs::directory_options::skip_permission_denied, ec)) {
        if (file.path().extension() != ".meta" || file.is_symlink(ec) || !file.is_regular_file(ec) || file.file_size(ec) > 65536) continue;
        std::ifstream input(file.path());
        std::map<std::string, std::string> fields;
        bool duplicate = false;
        for (std::string line; std::getline(input, line);) {
            const auto eq = line.find('=');
            if (eq != std::string::npos && !fields.emplace(line.substr(0, eq), line.substr(eq + 1)).second) duplicate = true;
        }
        const auto &distro = fields["distro"], &package = fields["pkg"];
        if (duplicate || (distro != "ubuntu" && distro != "fedora") || !token(package, true) ||
            file.path().filename() != distro + "--" + package + ".meta") continue;
        std::istringstream desktops(fields["desktops"]);
        std::set<std::string> seen;
        for (std::string desktop; std::getline(desktops, desktop, ',');) {
            if (!token(desktop, false) || !seen.insert(desktop).second) continue;
            const std::string id = "spinel-" + distro + "-" + desktop;
            const ContainerAppPackage target{distro, package};
            auto [at, inserted] = result.emplace(id, target);
            if (!inserted && at->second != target) ambiguous.insert(id);
        }
    }
    for (const auto &id : ambiguous) result.erase(id);
    return result;
}
