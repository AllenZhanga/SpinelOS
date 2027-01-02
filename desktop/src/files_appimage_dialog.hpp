#pragma once

#include <gtk/gtk.h>

#include <filesystem>
#include <functional>

namespace spinel::files {

void notify_shell_desktop_apps_changed();

void show_appimage_open_dialog(GtkWindow *parent,
                               GtkLabel *status_label,
                               const std::filesystem::path &appimage_path,
                               std::function<void()> on_changed = {});

void run_appimage_once(GtkLabel *status_label, const std::filesystem::path &appimage_path);

}  // namespace spinel::files
