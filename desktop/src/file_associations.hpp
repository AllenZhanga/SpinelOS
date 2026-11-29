#pragma once

#include <gio/gio.h>

#include <filesystem>
#include <optional>
#include <string>

inline constexpr char wine_open_desktop_id[] = "org.spinelos.WineOpen.desktop";
inline constexpr char pkg_install_desktop_id[] = "org.spinelos.PkgInstall.desktop";

enum class LinuxPackageKind { None, Deb, Rpm };

LinuxPackageKind detect_linux_package_kind(const std::filesystem::path &path);
bool is_linux_package_file(const std::filesystem::path &path);

struct FileOpenType {
    std::string content_type;
    std::string unknown_extension;
    bool windows_exe = false;
    bool linux_pkg = false;

    bool can_set_default() const;
    bool set_default(GAppInfo *app, GError **error) const;
};

std::optional<FileOpenType> query_file_open_type(GFile *file, GError **error);
