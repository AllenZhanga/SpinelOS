#pragma once

#include <gtk/gtk.h>

#include <filesystem>
#include <functional>
#include <string>

namespace spinel::files {

using NetworkMountCallback = std::function<void(const std::filesystem::path &mount_path)>;

void mount_network_uri_async(GtkWindow *parent,
                             GtkLabel *status_label,
                             const std::string &uri,
                             const std::string &username,
                             const std::string &password,
                             bool remember_password,
                             NetworkMountCallback on_mounted);

void unmount_network_uri_async(GtkWindow *parent,
                               GtkLabel *status_label,
                               const std::string &uri,
                               std::function<void()> on_done);

void show_connect_server_dialog(GtkWindow *parent,
                                GtkLabel *status_label,
                                const std::string &initial_uri,
                                NetworkMountCallback on_mounted,
                                std::function<void()> on_bookmarks_changed);

}  // namespace spinel::files
