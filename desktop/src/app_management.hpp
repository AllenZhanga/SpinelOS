#pragma once
#include <filesystem>
#include <map>
#include <string>

struct ContainerAppPackage {
    std::string distro, package;
    bool operator==(const ContainerAppPackage &) const = default;
};
// Only registered, unambiguous exports are eligible for program removal.
std::map<std::string, ContainerAppPackage> registered_container_apps(const std::filesystem::path &directory);
