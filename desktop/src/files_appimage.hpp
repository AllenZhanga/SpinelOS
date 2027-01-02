#pragma once

#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace spinel::files {

struct ManagedAppImage {
    std::string id;
    std::string name;
    std::filesystem::path appimage_path;
    std::filesystem::path desktop_path;
    std::filesystem::path icon_path;
};

struct AppImageInstallResult {
    bool ok = false;
    std::string error;
    ManagedAppImage app;
};

bool is_appimage_file(const std::filesystem::path &path);
std::filesystem::path managed_appimages_dir();
bool is_in_managed_appimages_dir(const std::filesystem::path &path);
std::string derive_appimage_id(const std::filesystem::path &path);
std::string derive_appimage_display_name(const std::filesystem::path &path);

std::string build_appimage_desktop_entry(const std::string &name,
                                         const std::filesystem::path &appimage_path,
                                         const std::string &icon,
                                         const std::string &categories = "Utility;Application;",
                                         const std::string &wm_class = "");

std::optional<ManagedAppImage> parse_appimage_desktop_file(const std::filesystem::path &desktop_path);
std::vector<ManagedAppImage> list_managed_appimages(const std::filesystem::path &apps_dir = {});
std::optional<ManagedAppImage> find_managed_appimage_by_binary(const std::filesystem::path &appimage_path,
                                                               const std::filesystem::path &apps_dir = {});

AppImageInstallResult install_appimage_managed(const std::filesystem::path &source_path,
                                               const std::string &custom_name = "",
                                               bool move_source = false);

bool uninstall_managed_appimage(const ManagedAppImage &app, std::string &error_out);

}  // namespace spinel::files
