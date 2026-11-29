#include "file_associations.hpp"
#include "wine_launcher.hpp"

#include <algorithm>
#include <filesystem>

namespace fs = std::filesystem;

LinuxPackageKind detect_linux_package_kind(const fs::path &path) {
    std::error_code ec;
    if (path.empty() || !fs::is_regular_file(path, ec)) return LinuxPackageKind::None;
    const std::string ext = path.extension().string();
    if (g_ascii_strcasecmp(ext.c_str(), ".deb") == 0) return LinuxPackageKind::Deb;
    if (g_ascii_strcasecmp(ext.c_str(), ".rpm") == 0) return LinuxPackageKind::Rpm;
    return LinuxPackageKind::None;
}

bool is_linux_package_file(const fs::path &path) {
    return detect_linux_package_kind(path) != LinuxPackageKind::None;
}

bool FileOpenType::can_set_default() const {
    return !g_content_type_is_unknown(content_type.c_str()) || !unknown_extension.empty();
}

bool FileOpenType::set_default(GAppInfo *app, GError **error) const {
    if (!unknown_extension.empty()) {
        return g_app_info_set_as_default_for_extension(app, unknown_extension.c_str(), error);
    }
    if (g_content_type_is_unknown(content_type.c_str())) {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED, "此文件没有可保存的类型或扩展名。");
        return false;
    }
    return g_app_info_set_as_default_for_type(app, content_type.c_str(), error);
}

std::optional<FileOpenType> query_file_open_type(GFile *file, GError **error) {
    g_autoptr(GFileInfo) info = g_file_query_info(file,
        G_FILE_ATTRIBUTE_STANDARD_TYPE "," G_FILE_ATTRIBUTE_STANDARD_CONTENT_TYPE,
        G_FILE_QUERY_INFO_NONE, nullptr, error);
    if (!info) return std::nullopt;
    if (g_file_info_get_file_type(info) != G_FILE_TYPE_REGULAR) {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED, "请选择一个普通文件。");
        return std::nullopt;
    }

    const char *detected_type = g_file_info_get_content_type(info);
    FileOpenType type{detected_type ? detected_type : "application/octet-stream", {}, false, false};
    g_autofree char *path = g_file_get_path(file);
    if (path && is_windows_executable(path)) {
        // Text-only batch scripts can otherwise be mistaken for plain text and
        // lose the managed Windows launcher in the Open With dialog.
        const auto extension = fs::path(path).extension().string();
        type.content_type = "application/vnd.microsoft.portable-executable";
        if (g_ascii_strcasecmp(extension.c_str(), ".bat") == 0 ||
            g_ascii_strcasecmp(extension.c_str(), ".cmd") == 0) type.content_type = "application/x-bat";
        else if (g_ascii_strcasecmp(extension.c_str(), ".msi") == 0) type.content_type = "application/x-msi";
        else if (g_ascii_strcasecmp(extension.c_str(), ".lnk") == 0) type.content_type = "application/x-ms-shortcut";
        type.windows_exe = true;
    } else if (path) {
        const auto pkg_kind = detect_linux_package_kind(path);
        if (pkg_kind == LinuxPackageKind::Deb) {
            type.content_type = "application/vnd.debian.binary-package";
            type.linux_pkg = true;
        } else if (pkg_kind == LinuxPackageKind::Rpm) {
            type.content_type = "application/x-rpm";
            type.linux_pkg = true;
        }
    }
    if (path && g_content_type_is_unknown(type.content_type.c_str())) {
        const auto extension = fs::path(path).extension().string();
        // GIO also uses the extension to construct the name of a shared-mime-info XML file.
        if (extension.size() > 1 && extension.size() <= 65 &&
            std::all_of(extension.begin() + 1, extension.end(), [](char ch) {
                return g_ascii_isalnum(ch) || ch == '-' || ch == '_';
            })) {
            g_autofree char *lower = g_ascii_strdown(extension.c_str() + 1, -1);
            type.unknown_extension = lower;
        }
    }
    return type;
}
