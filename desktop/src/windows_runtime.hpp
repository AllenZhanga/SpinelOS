#pragma once

#include <gio/gio.h>
#include <filesystem>
#include <string>
#include <vector>

struct WindowsRuntimeProfile {
    std::string id, name, engine, version;
    std::filesystem::path target, prefix;
    bool ready = false;
};

// Synchronous bounded query for worker threads and CLI paths. GTK callers use
// the window task adapters in windows_runtime_window.hpp.
bool windows_runtime_command(const std::vector<std::string> &args, std::string &output,
                             GError **error, GCancellable *cancel = nullptr, unsigned timeout_ms = 5000);

inline WindowsRuntimeProfile windows_runtime_read_profile(GKeyFile *file, const char *group) {
    auto text = [&](const char *key) {
        g_autofree char *value = g_key_file_get_string(file, group, key, nullptr);
        return std::string(value ? value : "");
    };
    return {text("id"), text("name"), text("engine"), text("version"), text("target"), text("prefix"),
            static_cast<bool>(g_key_file_get_boolean(file, group, "ready", nullptr))};
}

inline bool windows_runtime_profile(const std::filesystem::path &target, WindowsRuntimeProfile &profile,
                                    GError **error = nullptr, GCancellable *cancel = nullptr) {
    std::string output;
    if (!windows_runtime_command({"status", "--target", target.string()}, output, error, cancel)) return false;
    g_autoptr(GKeyFile) file = g_key_file_new();
    if (!g_key_file_load_from_data(file, output.data(), output.size(), G_KEY_FILE_NONE, error)) return false;
    profile = windows_runtime_read_profile(file, "Runtime");
    return true;
}

inline std::vector<WindowsRuntimeProfile> windows_runtime_profiles(GCancellable *cancel = nullptr, GError **error = nullptr) {
    std::error_code ec;
    if (!std::filesystem::exists(std::filesystem::path(g_get_user_config_dir()) / "spinelos/windows-apps", ec)) return {};
    std::string output;
    if (!windows_runtime_command({"list"}, output, error, cancel)) return {};
    g_autoptr(GKeyFile) file = g_key_file_new();
    if (!g_key_file_load_from_data(file, output.data(), output.size(), G_KEY_FILE_NONE, error)) return {};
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
