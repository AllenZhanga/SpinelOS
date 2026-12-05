#pragma once
#include <filesystem>
#include <map>
#include <string>
#include <vector>

struct ContainerAppPackage {
    std::string distro, package;
    bool operator==(const ContainerAppPackage &) const = default;
};
// Only registered, unambiguous exports are eligible for program removal.
std::map<std::string, ContainerAppPackage> registered_container_apps(const std::filesystem::path &directory);
// Resolve exact registered exports in XDG precedence order, never by app name.
std::vector<std::filesystem::path> container_desktop_paths(const std::string &distro,
    const std::string &desktops, const std::vector<std::filesystem::path> &application_dirs);
