#pragma once

#include <gtk/gtk.h>
#include <filesystem>

namespace spinel::files {

std::filesystem::path user_desktop_entry_path(const std::filesystem::path &exe_path);
void remove_from_app_center(GtkLabel *status_label, const std::filesystem::path &target);
void show_add_to_app_center_dialog(GtkWindow *parent,
                                   GtkLabel *status_label,
                                   const std::filesystem::path &target);

}  // namespace spinel::files
