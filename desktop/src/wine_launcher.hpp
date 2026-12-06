#pragma once

#include <gio/gio.h>

#include <filesystem>
#include <string>
#include <string_view>
#include <vector>
#include <utility>

struct WineShortcut {
    std::string id;
    std::string name;
    std::string icon;
    std::string folder;
    std::filesystem::path link;
    std::filesystem::path working_dir;
    std::string wm_class;
};

struct WineInstalledApp {
    std::string key;
    std::string name;
    std::filesystem::path target;
    std::filesystem::path prefix;
    std::string display_icon;
};

bool is_windows_executable(const std::filesystem::path &path);
bool wine_is_available();
std::vector<std::pair<std::string, std::string>> wine_proxy_environment(
    const std::vector<std::pair<std::string, std::string>> &proxy_env);
void sync_wine_proxy_settings();
GSubprocess *launch_windows_executable(const std::filesystem::path &path, GError **error, GCancellable *cancel = nullptr);
std::filesystem::path spinel_wine_prefix();
std::vector<WineShortcut> list_wine_shortcuts(GCancellable *cancel = nullptr, GError **error = nullptr);
GSubprocess *launch_wine_shortcut(const WineShortcut &shortcut, GError **error, GCancellable *cancel = nullptr);
bool list_wine_installed_apps(std::vector<WineInstalledApp> &apps, GError **error, GCancellable *cancel = nullptr);
std::vector<WineInstalledApp> parse_wine_uninstall_registry(std::string_view text, std::string_view root);
const WineShortcut *find_wine_app_shortcut(const WineInstalledApp &app, const std::vector<WineShortcut> &shortcuts);
GSubprocess *uninstall_wine_app(const std::string &key, GError **error,
                              const std::filesystem::path &target = {}, GCancellable *cancel = nullptr);
