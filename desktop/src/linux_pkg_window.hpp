#pragma once

#include <gtk/gtk.h>

#include <filesystem>

void show_linux_pkg_install_window(GtkApplication *app, const std::filesystem::path &pkg_path);
void show_linux_pkgs_window(GtkApplication *app);
