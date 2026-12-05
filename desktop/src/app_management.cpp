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

std::vector<std::filesystem::path> container_desktop_paths(const std::string &distro,
    const std::string &desktops, const std::vector<std::filesystem::path> &application_dirs) {
    namespace fs = std::filesystem;
    std::vector<fs::path> result;
    if (distro != "ubuntu" && distro != "fedora") return result;
    std::istringstream input(desktops);
    std::set<std::string> seen;
    for (std::string stem; std::getline(input, stem, ',');) {
        if (!token(stem, false) || !seen.insert(stem).second) continue;
        for (const auto &directory : application_dirs) {
            const auto path = directory / ("spinel-" + distro + "-" + stem + ".desktop");
            std::error_code ec;
            const auto status = fs::symlink_status(path, ec);
            if (status.type() == fs::file_type::not_found) continue;
            if (!ec && fs::is_regular_file(status)) result.push_back(path);
            break;  // A higher-priority override must not fall through.
        }
    }
    return result;
}
