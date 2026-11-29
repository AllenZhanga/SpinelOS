#pragma once
#include <gtk/gtk.h>
#include <filesystem>

bool open_store_for_missing_wine(GtkWindow *parent, const GError *error);
void launch_files_windows_target(GtkWindow *parent, GtkLabel *status, const std::filesystem::path &path);
