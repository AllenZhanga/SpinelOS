#pragma once

#include "common.hpp"
#include <gio/gio.h>
#include <filesystem>
#include <string>
#include <vector>

struct WindowsRuntimeProfile {
    std::string id, name, engine, version;
    std::filesystem::path target, prefix;
    bool ready = false;
};

inline bool windows_runtime_command(const std::vector<std::string> &args, std::string &output,
                                    GError **error) {
    std::vector<std::string> command{"spinel-windows"};
    command.insert(command.end(), args.begin(), args.end());
    int status = 1;
    if (!run_argv_capture(command, output, status) || status != 0) {
        g_set_error(error, G_IO_ERROR, G_IO_ERROR_FAILED, "%s",
                    output.empty() ? "缺少 Windows 兼容环境管理组件。" : output.c_str());
        return false;
    }
    return true;
}

inline WindowsRuntimeProfile windows_runtime_read_profile(GKeyFile *file, const char *group) {
    auto text = [&](const char *key) {
        g_autofree char *value = g_key_file_get_string(file, group, key, nullptr);
        return std::string(value ? value : "");
    };
    return {text("id"), text("name"), text("engine"), text("version"), text("target"), text("prefix"),
            static_cast<bool>(g_key_file_get_boolean(file, group, "ready", nullptr))};
}

inline bool windows_runtime_profile(const std::filesystem::path &target, WindowsRuntimeProfile &profile,
                                    GError **error = nullptr) {
    std::string output;
    if (!windows_runtime_command({"status", "--target", target.string()}, output, error)) return false;
    g_autoptr(GKeyFile) file = g_key_file_new();
    if (!g_key_file_load_from_data(file, output.data(), output.size(), G_KEY_FILE_NONE, error)) return false;
    profile = windows_runtime_read_profile(file, "Runtime");
    return true;
}

inline std::vector<WindowsRuntimeProfile> windows_runtime_profiles() {
    std::error_code ec;
    if (!std::filesystem::exists(std::filesystem::path(g_get_user_config_dir()) / "spinelos/windows-apps", ec)) return {};
    std::string output;
    if (!windows_runtime_command({"list"}, output, nullptr)) return {};
    g_autoptr(GKeyFile) file = g_key_file_new();
    if (!g_key_file_load_from_data(file, output.data(), output.size(), G_KEY_FILE_NONE, nullptr)) return {};
    gsize size = 0;
    g_auto(GStrv) groups = g_key_file_get_groups(file, &size);
    std::vector<WindowsRuntimeProfile> result;
    for (gsize i = 0; i < size; ++i) result.push_back(windows_runtime_read_profile(file, groups[i]));
    return result;
}

inline bool is_spinel_windows_prefix(const std::filesystem::path &prefix) {
    const auto base = std::filesystem::path(g_get_user_data_dir()) / "spinelos";
    if (prefix == base / "wine-prefix") return true;
    const auto relative = prefix.lexically_relative(base / "windows/apps");
    const auto name = relative.string();
    return name.size() == 64 && name.find_first_not_of("0123456789abcdef") == std::string::npos;
}
